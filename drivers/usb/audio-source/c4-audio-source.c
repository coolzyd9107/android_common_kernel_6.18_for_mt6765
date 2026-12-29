// SPDX-License-Identifier: GPL-2.0-only
/* C4 AOAv2 device-side source. No board AFE, codec, USB role or power changes. */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/usb/composite.h>
#include <linux/workqueue.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include "stream.h"
#include "descriptors.h"

struct c4_pcm {
	struct snd_card *card;
	struct snd_pcm_substream *active;
	struct c4_cursor cursor;
	spinlock_t lock;
	wait_queue_head_t wait;
	atomic_t periods;
	bool closing, streaming;
	struct work_struct retire;
};

struct c4_source {
	struct usb_function fn;
	struct c4_desc fs, hs;
	struct usb_ep *ep;
	struct usb_request *req[C4_REQ_COUNT];
	struct c4_pcm *pcm;
	struct device *android;
	struct device_attribute pcm_attr;
	struct attribute *attrs[2];
	struct attribute_group group;
	spinlock_t tx;
	wait_queue_head_t wait;
	atomic_t outstanding;
	bool enabled, paused;
	unsigned int ac, as;
};

static struct workqueue_struct *retire_wq;
/* Bound stale, user-held PCM instances across disconnect/reconfigure loops. */
static atomic_t card_count = ATOMIC_INIT(0);

static inline struct c4_source *source(struct usb_function *f)
{
	return container_of(f, struct c4_source, fn);
}

static const struct snd_pcm_hardware profile = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER |
		SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_44100,
	.rate_min = C4_AUDIO_RATE, .rate_max = C4_AUDIO_RATE,
	.channels_min = 2, .channels_max = 2,
	.buffer_bytes_max = C4_BUFFER_MAX,
	.period_bytes_min = C4_MIN_PERIOD, .period_bytes_max = 8192,
	.periods_min = 2, .periods_max = 1024,
};

static int pcm_open(struct snd_pcm_substream *ss)
{
	struct c4_pcm *p = snd_pcm_substream_chip(ss);

	if (READ_ONCE(p->closing))
		return -ENODEV;
	ss->runtime->hw = profile;
	return snd_pcm_hw_constraint_integer(ss->runtime, SNDRV_PCM_HW_PARAM_PERIODS);
}

static int pcm_quiesce(struct snd_pcm_substream *ss)
{
	struct c4_pcm *p = snd_pcm_substream_chip(ss);
	unsigned long flags;

	spin_lock_irqsave(&p->lock, flags);
	p->active = NULL;
	spin_unlock_irqrestore(&p->lock, flags);
	wait_event(p->wait, !atomic_read(&p->periods));
	/* Drain a concurrent final wakeup before releasing the substream. */
	spin_lock_irqsave(&p->lock, flags);
	spin_unlock_irqrestore(&p->lock, flags);
	return 0;
}

static int pcm_prepare(struct snd_pcm_substream *ss)
{
	struct c4_pcm *p = snd_pcm_substream_chip(ss);
	unsigned long flags;

	spin_lock_irqsave(&p->lock, flags);
	p->cursor.pos = 0;
	p->cursor.logical = 0;
	p->cursor.period_pos = 0;
	spin_unlock_irqrestore(&p->lock, flags);
	return READ_ONCE(p->closing) ? -ENODEV : 0;
}

static int pcm_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct c4_pcm *p = snd_pcm_substream_chip(ss);
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&p->lock, flags);
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		if (p->closing)
			ret = -ENODEV;
		else if (!p->streaming)
			ret = -EPIPE;
		else
			p->active = ss;
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		p->active = NULL;
		break;
	default:
		ret = -EINVAL;
	}
	spin_unlock_irqrestore(&p->lock, flags);
	return ret;
}

static snd_pcm_uframes_t pcm_pointer(struct snd_pcm_substream *ss)
{
	struct c4_pcm *p = snd_pcm_substream_chip(ss);
	unsigned long flags;
	snd_pcm_uframes_t pos;

	spin_lock_irqsave(&p->lock, flags);
	pos = p->closing || (p->active && !p->streaming) ?
		SNDRV_PCM_POS_XRUN : p->cursor.pos;
	spin_unlock_irqrestore(&p->lock, flags);
	return pos;
}

static const struct snd_pcm_ops pcm_ops = {
	.open = pcm_open, .close = pcm_quiesce,
	.ioctl = snd_pcm_lib_ioctl, .prepare = pcm_prepare,
	.trigger = pcm_trigger, .pointer = pcm_pointer, .sync_stop = pcm_quiesce,
};

/* snd_card_free() can wait for userspace. Never block configfs disconnect
 * on a sound fd. The detached PCM owns all its state and no USB references.
 */
static void retire(struct work_struct *work)
{
	struct c4_pcm *p = container_of(work, struct c4_pcm, retire);

	snd_card_free(p->card);
	atomic_dec(&card_count);
}

static void pcm_detach(struct c4_source *s)
{
	struct c4_pcm *p = s->pcm;
	unsigned long flags;

	if (!p)
		return;
	spin_lock_irqsave(&p->lock, flags);
	WRITE_ONCE(p->closing, true);
	p->active = NULL;
	p->streaming = false;
	spin_unlock_irqrestore(&p->lock, flags);
	s->pcm = NULL;
	queue_work(retire_wq, &p->retire);
}

static int pcm_create(struct c4_source *s, struct device *parent)
{
	struct snd_card *card;
	struct snd_pcm *pcm;
	struct c4_pcm *p;
	int ret;

	if (atomic_inc_return(&card_count) > 2) {
		atomic_dec(&card_count);
		return -EBUSY;
	}
	ret = snd_card_new(parent, -1, NULL, THIS_MODULE, sizeof(*p), &card);
	if (ret) {
		atomic_dec(&card_count);
		return ret;
	}
	p = card->private_data;
	p->card = card;
	spin_lock_init(&p->lock);
	INIT_WORK(&p->retire, retire);
	init_waitqueue_head(&p->wait);
	atomic_set(&p->periods, 0);
	strscpy(card->driver, "audio_source");
	strscpy(card->shortname, "USB audio source");
	strscpy(card->longname, "C4 USB audio source");
	ret = snd_pcm_new(card, "USB audio source", 0, 1, 0, &pcm);
	if (ret)
		goto fail;
	pcm->private_data = p;
	strscpy(pcm->name, "USB gadget audio");
	snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &pcm_ops);
	ret = snd_pcm_set_managed_buffer_all(pcm, SNDRV_DMA_TYPE_CONTINUOUS,
					     NULL, 0, C4_BUFFER_MAX);
	if (ret)
		goto fail;
	ret = snd_card_register(card);
	if (ret)
		goto fail;
	s->pcm = p;
	return 0;
fail:
	snd_card_free(card);
	atomic_dec(&card_count);
	return ret;
}

static ssize_t pcm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct c4_source *s = container_of(attr, struct c4_source, pcm_attr);

	return sysfs_emit(buf, "%d 0\n", s->pcm->card->number);
}

/* p->lock covers only our own state and bounded DMA buffer copies.
 * ALSA period callbacks run without this lock. sync_stop drains them.
 */
static void period_done(struct c4_pcm *p)
{
	unsigned long flags;

	spin_lock_irqsave(&p->lock, flags);
	if (atomic_dec_and_test(&p->periods))
		wake_up_all(&p->wait);
	spin_unlock_irqrestore(&p->lock, flags);
}

static void tx_done_locked(struct c4_source *s)
{
	if (atomic_dec_and_test(&s->outstanding))
		wake_up_all(&s->wait);
}

static int submit(struct c4_source *s, struct usb_request *req)
{
	struct snd_pcm_substream *notify = NULL;
	struct c4_pcm *p = s->pcm;
	struct snd_pcm_runtime *r;
	unsigned long flags;
	unsigned int frames;
	int ret;

	spin_lock_irqsave(&s->tx, flags);
	if (!s->enabled) {
		spin_unlock_irqrestore(&s->tx, flags);
		return -ESHUTDOWN;
	}
	spin_lock(&p->lock);
	frames = c4_next(&p->cursor);
	req->length = frames * C4_FRAME_BYTES;
	memset(req->buf, 0, req->length);
	if (!s->paused && p->streaming && p->active) {
		r = p->active->runtime;
		if (r && r->buffer_size <= C4_BUFFER_MAX / C4_FRAME_BYTES &&
		    r->period_size <= r->buffer_size &&
		    r->dma_bytes >= r->buffer_size * C4_FRAME_BYTES &&
		    c4_transfer(&p->cursor, req->buf, frames, r->dma_area,
				r->buffer_size, r->period_size, smp_load_acquire(&r->control->appl_ptr),
				r->boundary) > 0) {
			notify = p->active;
			atomic_inc(&p->periods);
		}
	}
	spin_unlock(&p->lock);
	atomic_inc(&s->outstanding);
	ret = usb_ep_queue(s->ep, req, GFP_ATOMIC);
	if (ret)
		tx_done_locked(s);
	spin_unlock_irqrestore(&s->tx, flags);
	if (notify) {
		snd_pcm_period_elapsed(notify);
		period_done(p);
	}
	return ret;
}

/* An endpoint queue failure cannot leave ALSA running on a dead pipe.
 * Do not disable the endpoint from a completion. A new streaming alternate
 * setting is required to restart. Normal disable has already cleared enabled.
 */
static void source_fault(struct c4_source *s)
{
	struct c4_pcm *p = s->pcm;
	struct snd_pcm_substream *notify = NULL;
	unsigned long flags;

	spin_lock_irqsave(&s->tx, flags);
	if (s->enabled) {
		spin_lock(&p->lock);
		if (p->streaming) {
			p->streaming = false;
			notify = p->active;
			if (notify)
				atomic_inc(&p->periods);
		}
		spin_unlock(&p->lock);
	}
	spin_unlock_irqrestore(&s->tx, flags);
	if (notify) {
		snd_pcm_stop_xrun(notify);
		period_done(p);
	}
}

static void complete_in(struct usb_ep *ep, struct usb_request *req)
{
	struct c4_source *s = req->context;
	unsigned long flags;

	if (req->status == -ESHUTDOWN || req->status == -ECONNRESET ||
	    req->status == -ENODEV || submit(s, req))
		source_fault(s);
	spin_lock_irqsave(&s->tx, flags);
	tx_done_locked(s);
	spin_unlock_irqrestore(&s->tx, flags);
}

static void stop(struct c4_source *s)
{
	struct c4_pcm *p = s->pcm;
	struct snd_pcm_substream *notify;
	unsigned long flags;

	spin_lock_irqsave(&s->tx, flags);
	if (!s->enabled) {
		spin_unlock_irqrestore(&s->tx, flags);
		return;
	}
	WRITE_ONCE(s->enabled, false);
	spin_lock(&p->lock);
	p->streaming = false;
	notify = p->active;
	if (notify)
		atomic_inc(&p->periods);
	spin_unlock(&p->lock);
	spin_unlock_irqrestore(&s->tx, flags);
	usb_ep_disable(s->ep);
	if (notify) {
		snd_pcm_stop_xrun(notify);
		period_done(p);
	}
}

static int start(struct c4_source *s)
{
	struct c4_pcm *p = s->pcm;
	unsigned long flags;
	unsigned int i;
	int ret;

	if (atomic_read(&s->outstanding))
		return -EBUSY;
	ret = config_ep_by_speed(s->fn.config->cdev->gadget, &s->fn, s->ep);
	if (ret)
		return ret;
	ret = usb_ep_enable(s->ep);
	if (ret)
		return ret;
	spin_lock_irqsave(&s->tx, flags);
	WRITE_ONCE(s->enabled, true);
	s->paused = false;
	spin_lock(&p->lock);
	p->cursor.residue = 0;
	p->streaming = true;
	spin_unlock(&p->lock);
	spin_unlock_irqrestore(&s->tx, flags);
	for (i = 0; i < C4_REQ_COUNT; i++) {
		ret = submit(s, s->req[i]);
		if (ret) {
			stop(s);
			return ret;
		}
	}
	return 0;
}

static int set_alt(struct usb_function *f, unsigned int intf, unsigned int alt)
{
	struct c4_source *s = source(f);
	int action = c4_interface_alt(s->ac, s->as, intf, alt);

	if (action <= 0)
		return action;
	stop(s);
	return action == 2 ? start(s) : 0;
}

static int get_alt(struct usb_function *f, unsigned int intf)
{
	struct c4_source *s = source(f);

	if (intf == s->ac)
		return 0;
	return intf == s->as ? (int)READ_ONCE(s->enabled) : -EINVAL;
}

static void disable(struct usb_function *f)
{
	stop(source(f));
}

static void pause_source(struct c4_source *s, bool pause)
{
	unsigned long flags;

	spin_lock_irqsave(&s->tx, flags);
	s->paused = pause;
	spin_unlock_irqrestore(&s->tx, flags);
}

static void suspend_source(struct usb_function *f)
{
	pause_source(source(f), true);
}

static void resume_source(struct usb_function *f)
{
	pause_source(source(f), false);
}

static void free_requests(struct c4_source *s)
{
	unsigned int i;

	for (i = 0; i < C4_REQ_COUNT; i++) {
		if (!s->req[i])
			continue;
		kfree(s->req[i]->buf);
		usb_ep_free_request(s->ep, s->req[i]);
		s->req[i] = NULL;
	}
	s->ep = NULL;
}

static int assign(struct c4_source *s)
{
#define LIST(d) { (void *)(d).ac, (void *)(d).header, (void *)(d).input, \
	(void *)(d).output, (void *)(d).alt0, (void *)(d).alt1, (void *)(d).stream, \
	(void *)(d).format, (void *)(d).endpoint, (void *)(d).cs_ep, NULL }
	struct usb_descriptor_header *fs[] = LIST(s->fs);
	struct usb_descriptor_header *hs[] = LIST(s->hs);
#undef LIST
	return usb_assign_descriptors(&s->fn, fs, hs, NULL, NULL);
}

static int bind(struct usb_configuration *c, struct usb_function *f)
{
	struct c4_source *s = source(f);
	struct usb_composite_dev *cd = c->cdev;
	struct usb_endpoint_descriptor *ep;
	unsigned int i;
	int ret;

	if (!of_device_is_compatible(of_root, "keenplus,c4") ||
	    !c4_product(le16_to_cpu(cd->desc.idVendor), le16_to_cpu(cd->desc.idProduct)) ||
	    cd->android_opts.device_id != 0 || !cd->android_opts.dev ||
	    cd->gadget->max_speed > USB_SPEED_HIGH)
		return -ENODEV;
	ret = usb_interface_id(c, f);
	if (ret < 0)
		return ret;
	s->ac = ret;
	ret = usb_interface_id(c, f);
	if (ret < 0)
		return ret;
	s->as = ret;
	c4_layout(&s->fs, s->ac, s->as, USB_DIR_IN, false);
	ep = (void *)s->fs.endpoint;
	s->ep = usb_ep_autoconfig(cd->gadget, ep);
	if (!s->ep)
		return -ENODEV;
	c4_layout(&s->hs, s->ac, s->as, ep->bEndpointAddress, true);
	ret = assign(s);
	if (ret)
		goto fail;
	for (i = 0; i < C4_REQ_COUNT; i++) {
		struct usb_request *r = usb_ep_alloc_request(s->ep, GFP_KERNEL);

		if (!r) {
			ret = -ENOMEM;
			goto fail;
		}
		s->req[i] = r;
		r->buf = kzalloc(C4_REQ_BYTES, GFP_KERNEL);
		if (!r->buf) {
			ret = -ENOMEM;
			goto fail;
		}
		r->complete = complete_in;
		r->context = s;
	}
	ret = pcm_create(s, &cd->gadget->dev);
	if (ret)
		goto fail;
	s->android = cd->android_opts.dev;
	sysfs_attr_init(&s->pcm_attr.attr);
	s->pcm_attr.attr.name = "pcm";
	s->pcm_attr.attr.mode = 0444;
	s->pcm_attr.show = pcm_show;
	s->attrs[0] = &s->pcm_attr.attr;
	s->group.name = "f_audio_source";
	s->group.attrs = s->attrs;
	ret = sysfs_create_group(&s->android->kobj, &s->group);
	if (!ret)
		return 0;
	s->android = NULL;
	pcm_detach(s);
fail:
	free_requests(s);
	usb_free_all_descriptors(f);
	return ret;
}

static void unbind(struct usb_configuration *c, struct usb_function *f)
{
	struct c4_source *s = source(f);
	unsigned long flags;

	sysfs_remove_group(&s->android->kobj, &s->group);
	s->android = NULL;
	stop(s);
	wait_event(s->wait, !atomic_read(&s->outstanding));
	/* A final request callback can still be waking this waitqueue. */
	spin_lock_irqsave(&s->tx, flags);
	spin_unlock_irqrestore(&s->tx, flags);
	pcm_detach(s);
	free_requests(s);
	usb_free_all_descriptors(f);
}

static void free_func(struct usb_function *f)
{
	kfree(source(f));
}

static struct usb_function *alloc_func(struct usb_function_instance *fi)
{
	struct c4_source *s = kzalloc(sizeof(*s), GFP_KERNEL);

	if (!s)
		return ERR_PTR(-ENOMEM);
	spin_lock_init(&s->tx);
	init_waitqueue_head(&s->wait);
	atomic_set(&s->outstanding, 0);
	s->fn.name = "audio_source";
	s->fn.bind = bind;
	s->fn.unbind = unbind;
	s->fn.set_alt = set_alt;
	s->fn.get_alt = get_alt;
	s->fn.disable = disable;
	s->fn.suspend = suspend_source;
	s->fn.resume = resume_source;
	s->fn.free_func = free_func;
	return &s->fn;
}

static int set_name(struct usb_function_instance *fi, const char *name)
{
	return strcmp(name, "gs3") ? -EINVAL : 0;
}

static void free_inst(struct usb_function_instance *fi)
{
	kfree(fi);
}

static void item_release(struct config_item *item)
{
	usb_put_function_instance(container_of(to_config_group(item),
				     struct usb_function_instance, group));
}

static struct configfs_item_operations item_ops = { .release = item_release };
static const struct config_item_type type = {
	.ct_item_ops = &item_ops,
	.ct_owner = THIS_MODULE,
};

static struct usb_function_instance *alloc_inst(void)
{
	struct usb_function_instance *fi;

	if (!of_device_is_compatible(of_root, "keenplus,c4"))
		return ERR_PTR(-ENODEV);
	fi = kzalloc(sizeof(*fi), GFP_KERNEL);
	if (!fi)
		return ERR_PTR(-ENOMEM);
	fi->free_func_inst = free_inst;
	fi->set_inst_name = set_name;
	config_group_init_type_name(&fi->group, "", &type);
	return fi;
}

DECLARE_USB_FUNCTION(audio_source, alloc_inst, alloc_func);

static int __init c4_init(void)
{
	int ret;

	retire_wq = alloc_workqueue("c4-usb-audio-retire", WQ_UNBOUND, 0);
	if (!retire_wq)
		return -ENOMEM;
	ret = usb_function_register(&audio_sourceusb_func);
	if (ret)
		destroy_workqueue(retire_wq);
	return ret;
}
static void __exit c4_exit(void)
{
	usb_function_unregister(&audio_sourceusb_func);
	destroy_workqueue(retire_wq);
}
module_init(c4_init);
module_exit(c4_exit);
MODULE_DESCRIPTION("C4 AOAv2 USB UAC1 source for audio_source.gs3");
MODULE_LICENSE("GPL");
