// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 legacy ION graphics & multimedia M4U DMA buffer bridge, 6.18 GKI.
 * Preserves R73 ordinary graphics DMA-BUF contract and extends it with MTK
 * ION_CMD_MULTIMEDIA (ION_MM_CONFIG_BUFFER / debug/sf info) and
 * ION_SYS_GET_PHYS / camera heap mask (0x1000) backed by real MT6765 M4U IOVAs.
 */
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/highmem.h>
#include <linux/iosys-map.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "c4-vcodec-m4u.h"

MODULE_IMPORT_NS("DMA_BUF");

#define C4_MAX_BYTES (64u << 20)
#define C4_MAX_TOTAL (384u << 20)
#define C4_MAX_HANDLES 4096
static atomic_long_t total_bytes = ATOMIC_LONG_INIT(0);

struct c4_buffer {
	struct page **pages;
	unsigned int count;
	struct mutex lock;
	struct list_head maps;
	void *vaddr;
	u32 iova;
	bool m4u_mapped;
	u8 mm_debug[64];
	u8 mm_sf[64];
};

struct c4_mapping {
	struct list_head node;
	struct sg_table sg;
	struct device *dev;
	enum dma_data_direction dir;
};

static struct sg_table *c4_map(struct dma_buf_attachment *att,
			       enum dma_data_direction dir)
{
	struct c4_buffer *b = att->dmabuf->priv;
	struct c4_mapping *m;
	int ret;

	if (dir == DMA_NONE)
		return ERR_PTR(-EINVAL);
	m = kzalloc(sizeof(*m), GFP_KERNEL_ACCOUNT);
	if (!m)
		return ERR_PTR(-ENOMEM);
	m->dev = att->dev;
	m->dir = dir;
	ret = sg_alloc_table_from_pages(&m->sg, b->pages, b->count, 0,
					att->dmabuf->size, GFP_KERNEL_ACCOUNT);
	if (ret)
		goto free_m;
	mutex_lock(&b->lock);
	ret = dma_map_sgtable(m->dev, &m->sg, dir, 0);
	if (!ret)
		list_add(&m->node, &b->maps);
	mutex_unlock(&b->lock);
	if (!ret)
		return &m->sg;
	sg_free_table(&m->sg);
free_m:
	kfree(m);
	return ERR_PTR(ret);
}

static void c4_unmap(struct dma_buf_attachment *att, struct sg_table *sg,
		     enum dma_data_direction dir)
{
	struct c4_buffer *b = att->dmabuf->priv;
	struct c4_mapping *m = container_of(sg, struct c4_mapping, sg);

	mutex_lock(&b->lock);
	list_del(&m->node);
	dma_unmap_sgtable(m->dev, sg, m->dir, 0);
	mutex_unlock(&b->lock);
	sg_free_table(sg);
	kfree(m);
}

static int c4_begin(struct dma_buf *db, enum dma_data_direction dir)
{
	struct c4_buffer *b = db->priv;
	struct c4_mapping *m;

	mutex_lock(&b->lock);
	if (b->vaddr)
		invalidate_kernel_vmap_range(b->vaddr, db->size);
	list_for_each_entry(m, &b->maps, node)
		dma_sync_sgtable_for_cpu(m->dev, &m->sg, m->dir);
	if (b->m4u_mapped)
		c4_m4u_sync_pages(b->pages, b->count,
				  dir == DMA_NONE ? DMA_BIDIRECTIONAL : dir, true);
	mutex_unlock(&b->lock);
	return 0;
}

static int c4_end(struct dma_buf *db, enum dma_data_direction dir)
{
	struct c4_buffer *b = db->priv;
	struct c4_mapping *m;

	mutex_lock(&b->lock);
	if (b->vaddr)
		flush_kernel_vmap_range(b->vaddr, db->size);
	list_for_each_entry(m, &b->maps, node)
		dma_sync_sgtable_for_device(m->dev, &m->sg, m->dir);
	if (b->m4u_mapped)
		c4_m4u_sync_pages(b->pages, b->count,
				  dir == DMA_NONE ? DMA_BIDIRECTIONAL : dir, false);
	mutex_unlock(&b->lock);
	return 0;
}

static int c4_mmap(struct dma_buf *db, struct vm_area_struct *vma)
{
	struct c4_buffer *b = db->priv;

	if (!(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;
	if (vma->vm_pgoff >= b->count ||
	    vma_pages(vma) > b->count - vma->vm_pgoff)
		return -EINVAL;
	return vm_map_pages(vma, b->pages, b->count);
}

static int c4_vmap(struct dma_buf *db, struct iosys_map *map)
{
	struct c4_buffer *b = db->priv;
	int ret = 0;

	mutex_lock(&b->lock);
	if (b->vaddr) {
		ret = -EBUSY;
	} else {
		b->vaddr = vmap(b->pages, b->count, VM_MAP, PAGE_KERNEL);
		if (b->vaddr)
			iosys_map_set_vaddr(map, b->vaddr);
		else
			ret = -ENOMEM;
	}
	mutex_unlock(&b->lock);
	return ret;
}

static void c4_vunmap(struct dma_buf *db, struct iosys_map *map)
{
	struct c4_buffer *b = db->priv;

	mutex_lock(&b->lock);
	vunmap(b->vaddr);
	b->vaddr = NULL;
	mutex_unlock(&b->lock);
	iosys_map_clear(map);
}

static void c4_free(struct c4_buffer *b)
{
	unsigned int i;

	if (b->m4u_mapped && b->iova) {
		c4_m4u_unmap_pages(b->iova, b->count);
		b->m4u_mapped = false;
		b->iova = 0;
	}
	for (i = 0; i < b->count; i++)
		__free_page(b->pages[i]);
	kvfree(b->pages);
	kfree(b);
}

static void c4_release(struct dma_buf *db)
{
	c4_free(db->priv);
	atomic_long_sub(db->size, &total_bytes);
}

static const struct dma_buf_ops c4_ops = {
	.map_dma_buf = c4_map, .unmap_dma_buf = c4_unmap,
	.begin_cpu_access = c4_begin, .end_cpu_access = c4_end,
	.mmap = c4_mmap, .vmap = c4_vmap, .vunmap = c4_vunmap,
	.release = c4_release,
};

static int c4_ensure_m4u(struct dma_buf *db, u32 *iova_out)
{
	struct c4_buffer *b;
	int ret = 0;

	if (!db || db->ops != &c4_ops) {
		pr_warn_ratelimited("c4_ion: non-c4 dma_buf in c4_ensure_m4u\n");
		return -EINVAL;
	}
	b = db->priv;
	mutex_lock(&b->lock);
	if (!b->m4u_mapped) {
		u32 iova = 0;

		ret = c4_m4u_map_pages(b->pages, b->count, &iova);
		if (!ret) {
			b->iova = iova;
			b->m4u_mapped = true;
			/* Push zeroed initial pages out to RAM for HW DMA */
			c4_m4u_sync_pages(b->pages, b->count, DMA_TO_DEVICE, false);
		}
	}
	if (!ret && iova_out)
		*iova_out = b->iova;
	mutex_unlock(&b->lock);
	return ret;
}

int c4_ion_dmabuf_to_iova(struct dma_buf *db, u32 *iova_out)
{
	if (!db || !iova_out)
		return -EINVAL;
	if (db->ops != &c4_ops)
		return -ENODEV;
	return c4_ensure_m4u(db, iova_out);
}
EXPORT_SYMBOL_GPL(c4_ion_dmabuf_to_iova);

static struct dma_buf *c4_new(size_t len, size_t align, u32 mask, u32 flags)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp);
	struct c4_buffer *b;
	struct dma_buf *db = ERR_PTR(-ENOMEM);
	unsigned int count;

	if (!len || len > C4_MAX_BYTES ||
	    (align && !is_power_of_2(align)))
		return ERR_PTR(-EINVAL);
	if (mask == U32_MAX && (flags == 1 || flags == 3 || flags == 0))
		mask = 0x400;
	if ((mask == 0x400 || mask == 0x1000) && (flags == (BIT(16) | 3) || flags == (BIT(16) | 1))) {
		pr_info_once("C4 ION C2 zeroed ordinary MM buffers enabled\n");
		flags &= ~BIT(16);
	}
	/* Allow MM (0x400), FB/multimedia (0x800), Camera/Vcodec (0x1000), Sys (1/2) */
	if ((mask != 0x400 && mask != 0x800 && mask != 0x1000 && mask != 1 && mask != 2) ||
	    (flags != 0 && flags != 3 && flags != 1 && flags != 2))
		return ERR_PTR(-EOPNOTSUPP);

	len = PAGE_ALIGN(len);
	if (atomic_long_add_return(len, &total_bytes) > C4_MAX_TOTAL)
		goto uncharge;
	count = len / PAGE_SIZE;
	b = kzalloc(sizeof(*b), GFP_KERNEL_ACCOUNT);
	if (!b)
		goto uncharge;
	mutex_init(&b->lock);
	INIT_LIST_HEAD(&b->maps);
	b->pages = kvcalloc(count, sizeof(*b->pages), GFP_KERNEL_ACCOUNT);
	if (!b->pages)
		goto free_b;
	while (b->count < count) {
		struct page *pg = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO |
					       __GFP_DMA32 | __GFP_NORETRY);

		if (!pg)
			goto free_b;
		b->pages[b->count++] = pg;
		cond_resched();
	}
	exp.ops = &c4_ops;
	exp.size = len;
	exp.flags = O_RDWR;
	exp.priv = b;
	db = dma_buf_export(&exp);
	if (!IS_ERR(db))
		return db;
free_b:
	c4_free(b);
uncharge:
	atomic_long_sub(len, &total_bytes);
	return db;
}

struct c4_alloc { u64 len, align; u32 mask, flags; s32 handle; u32 pad; };
struct c4_alloc32 { u32 len, align, mask, flags; s32 handle; };
struct c4_fd { s32 handle, fd; };
struct c4_custom { u32 cmd, pad; u64 arg; };
struct c4_custom32 { u32 cmd, arg; };

struct c4_client {
	struct mutex lock;
	struct idr handles;
	char name[48];
};

static int client_open(struct inode *inode, struct file *file)
{
	struct c4_client *c = kzalloc(sizeof(*c), GFP_KERNEL_ACCOUNT);

	if (!c)
		return -ENOMEM;
	mutex_init(&c->lock);
	idr_init(&c->handles);
	file->private_data = c;
	return 0;
}

static int client_close(struct inode *inode, struct file *file)
{
	struct c4_client *c = file->private_data;
	struct dma_buf *db;
	int id;

	idr_for_each_entry(&c->handles, db, id)
		dma_buf_put(db);
	idr_destroy(&c->handles);
	kfree(c);
	return 0;
}

static struct dma_buf *client_get(struct c4_client *c, int id)
{
	struct dma_buf *db;

	mutex_lock(&c->lock);
	db = idr_find(&c->handles, id);
	if (db)
		get_dma_buf(db);
	mutex_unlock(&c->lock);
	return db;
}

static int client_drop(struct c4_client *c, int id)
{
	struct dma_buf *db;

	mutex_lock(&c->lock);
	db = idr_find(&c->handles, id);
	if (db)
		idr_remove(&c->handles, id);
	mutex_unlock(&c->lock);
	if (!db)
		return -EINVAL;
	dma_buf_put(db);
	return 0;
}

static int client_add(struct c4_client *c, struct dma_buf *db, s32 __user *dst)
{
	int id;

	if (IS_ERR(db))
		return PTR_ERR(db);
	mutex_lock(&c->lock);
	id = idr_alloc(&c->handles, NULL, 1, 1 + C4_MAX_HANDLES, GFP_KERNEL_ACCOUNT);
	mutex_unlock(&c->lock);
	if (id < 0) {
		dma_buf_put(db);
		return id;
	}
	if (put_user(id, dst)) {
		mutex_lock(&c->lock);
		idr_remove(&c->handles, id);
		mutex_unlock(&c->lock);
		dma_buf_put(db);
		return -EFAULT;
	}
	mutex_lock(&c->lock);
	if (IS_ERR(idr_replace(&c->handles, db, id))) {
		mutex_unlock(&c->lock);
		dma_buf_put(db);
		return -EINVAL;
	}
	mutex_unlock(&c->lock);
	return 0;
}

static int c4_share(struct c4_client *c, struct c4_fd __user *arg)
{
	struct dma_buf *db;
	int id, fd;

	if (get_user(id, &arg->handle))
		return -EFAULT;
	db = client_get(c, id);
	if (!db)
		return -EINVAL;
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		goto drop;
	if (put_user(fd, &arg->fd)) {
		put_unused_fd(fd);
		fd = -EFAULT;
		goto drop;
	}
	fd_install(fd, db->file);
	return 0;
drop:
	dma_buf_put(db);
	return fd;
}

static int c4_sync(struct dma_buf *db, u32 sync_type)
{
	int ret;

	if (IS_ERR(db))
		return PTR_ERR(db);
	if (!db)
		return -EINVAL;
	/*
	 * sync_type: 0=CLEAN_BY_RANGE, 1=INVALID_BY_RANGE, 2=FLUSH_BY_RANGE,
	 * 4=CLEAN_ALL, 5=INVALID_ALL, 6=FLUSH_ALL, 7=DMA_MAP_AREA, 8=DMA_UNMAP_AREA
	 */
	if (sync_type == 1 || sync_type == 5 || sync_type == 8) {
		ret = dma_buf_begin_cpu_access(db, DMA_FROM_DEVICE);
	} else if (sync_type == 0 || sync_type == 4 || sync_type == 7) {
		ret = dma_buf_end_cpu_access(db, DMA_TO_DEVICE);
	} else {
		ret = dma_buf_end_cpu_access(db, DMA_BIDIRECTIONAL);
		if (!ret)
			ret = dma_buf_begin_cpu_access(db, DMA_BIDIRECTIONAL);
	}
	dma_buf_put(db);
	return ret;
}

static int c4_custom_sys(struct c4_client *c, void __user *data, bool is_compat)
{
	u32 sub;
	void __user *value = (u8 __user *)data + 8;

	if (get_user(sub, (u32 __user *)data))
		return -EFAULT;

	switch (sub) {
	case 0: { /* ION_SYS_CACHE_SYNC */
		s32 id;
		u32 sync_type = 2;
		size_t st_ofs = is_compat ? 12 : 24;

		if (get_user(id, (s32 __user *)value))
			return -EFAULT;
		(void)get_user(sync_type, (u32 __user *)((u8 __user *)value + st_ofs));
		return c4_sync(client_get(c, id), sync_type);
	}
	case 1: { /* ION_SYS_GET_PHYS */
		struct dma_buf *db;
		s32 id;
		u32 iova = 0;
		int ret;

		if (get_user(id, (s32 __user *)value))
			return -EFAULT;
		db = client_get(c, id);
		if (!db)
			return -EINVAL;
		ret = c4_ensure_m4u(db, &iova);
		if (!ret) {
			if (put_user(iova, (u32 __user *)((u8 __user *)value + 4)))
				ret = -EFAULT;
			else if (is_compat) {
				u32 len32 = (u32)db->size;
				if (put_user(len32, (u32 __user *)((u8 __user *)value + 8)))
					ret = -EFAULT;
			} else {
				u64 len64 = (u64)db->size;
				if (put_user(len64, (u64 __user *)((u8 __user *)value + 8)))
					ret = -EFAULT;
			}
		}
		dma_buf_put(db);
		return ret;
	}
	case 4: { /* ION_SYS_SET_CLIENT_NAME */
		char name[sizeof(c->name)] = {};

		if (strncpy_from_user(name, value, sizeof(name) - 1) < 0)
			return -EFAULT;
		mutex_lock(&c->lock);
		memcpy(c->name, name, sizeof(c->name));
		mutex_unlock(&c->lock);
		return 0;
	}
	case 2: /* ION_SYS_GET_CLIENT */
	case 3: /* ION_SYS_SET_HANDLE_BACKTRACE */
	case 5: /* ION_SYS_DMA_OP */
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int c4_custom_mm(struct c4_client *c, void __user *data, bool is_compat)
{
	u32 sub;
	void __user *value = (u8 __user *)data + 8;
	struct dma_buf *db;
	struct c4_buffer *b;
	s32 id;
	int ret = 0;

	if (get_user(sub, (u32 __user *)data))
		return -EFAULT;

	/* Pool management sub-commands do not pass an existing buffer handle */
	if (sub == 6 || sub == 7) /* ION_MM_ACQ_CACHE_POOL / QRY_CACHE_POOL */
		return 0;

	if (get_user(id, (s32 __user *)value))
		return -EFAULT;

	db = client_get(c, id);
	if (!db)
		return -EINVAL;

	switch (sub) {
	case 0: /* ION_MM_CONFIG_BUFFER */
	case 5: /* ION_MM_CONFIG_BUFFER_EXT */
		ret = c4_ensure_m4u(db, NULL);
		break;
	case 1: /* ION_MM_SET_DEBUG_INFO */
		if (db->ops == &c4_ops) {
			b = db->priv;
			mutex_lock(&b->lock);
			if (copy_from_user(b->mm_debug, (u8 __user *)value + 4,
					   sizeof(b->mm_debug)))
				ret = -EFAULT;
			mutex_unlock(&b->lock);
		}
		break;
	case 2: /* ION_MM_GET_DEBUG_INFO */
		if (db->ops == &c4_ops) {
			b = db->priv;
			mutex_lock(&b->lock);
			if (copy_to_user((u8 __user *)value + 4, b->mm_debug,
					 sizeof(b->mm_debug)))
				ret = -EFAULT;
			mutex_unlock(&b->lock);
		}
		break;
	case 3: /* ION_MM_SET_SF_BUF_INFO */
		if (db->ops == &c4_ops) {
			b = db->priv;
			mutex_lock(&b->lock);
			if (copy_from_user(b->mm_sf, (u8 __user *)value + 4,
					   sizeof(b->mm_sf)))
				ret = -EFAULT;
			mutex_unlock(&b->lock);
		}
		break;
	case 4: /* ION_MM_GET_SF_BUF_INFO */
		if (db->ops == &c4_ops) {
			b = db->priv;
			mutex_lock(&b->lock);
			if (copy_to_user((u8 __user *)value + 4, b->mm_sf,
					 sizeof(b->mm_sf)))
				ret = -EFAULT;
			mutex_unlock(&b->lock);
		}
		break;
	case 8: /* ION_MM_GET_IOVA */
	case 9: /* ION_MM_GET_IOVA_EXT */ {
		u32 iova = 0;

		ret = c4_ensure_m4u(db, &iova);
		if (!ret) {
			u64 pa64 = (u64)iova;
			u64 len64 = (u64)db->size;
			size_t pa_ofs = is_compat ? 0x18 : 0x20;

			if (put_user(pa64, (u64 __user *)((u8 __user *)value + pa_ofs)) ||
			    put_user(len64, (u64 __user *)((u8 __user *)value + pa_ofs + 8)))
				ret = -EFAULT;
		}
		break;
	}
	default:
		ret = -EOPNOTSUPP;
		break;
	}

	dma_buf_put(db);
	return ret;
}

static int c4_custom(struct c4_client *c, u32 cmd, void __user *data, bool is_compat)
{
	if (cmd == 0)
		return c4_custom_sys(c, data, is_compat);
	if (cmd == 1)
		return c4_custom_mm(c, data, is_compat);
	return -EOPNOTSUPP;
}

static long c4_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct c4_client *c = file->private_data;
	void __user *p = (void __user *)arg;
	struct c4_fd __user *f = p;
	struct c4_fd pair;
	s32 id;

	switch (cmd) {
	case _IOWR('I', 0, struct c4_alloc): {
		struct c4_alloc a;

		if (copy_from_user(&a, p, sizeof(a)))
			return -EFAULT;
		return client_add(c, c4_new(a.len, a.align, a.mask, a.flags),
				  &((struct c4_alloc __user *)p)->handle);
	}
	case _IOWR('I', 1, s32):
		if (get_user(id, (s32 __user *)p))
			return -EFAULT;
		return client_drop(c, id);
	case _IOWR('I', 2, struct c4_fd):
	case _IOWR('I', 4, struct c4_fd):
		return c4_share(c, f);
	case _IOWR('I', 5, struct c4_fd):
		if (copy_from_user(&pair, p, sizeof(pair)))
			return -EFAULT;
		return client_add(c, dma_buf_get(pair.fd), &f->handle);
	case _IOWR('I', 6, struct c4_custom): {
		struct c4_custom cd;

		if (copy_from_user(&cd, p, sizeof(cd)))
			return -EFAULT;
		return c4_custom(c, cd.cmd, u64_to_user_ptr(cd.arg), false);
	}
	case _IOWR('I', 7, struct c4_fd):
		if (copy_from_user(&pair, p, sizeof(pair)))
			return -EFAULT;
		return c4_sync(dma_buf_get(pair.fd), 2);
	default:
		return -ENOTTY;
	}
}

#ifdef CONFIG_COMPAT
static long c4_compat(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct c4_client *c = file->private_data;
	void __user *p = compat_ptr(arg);

	switch (cmd) {
	case _IOWR('I', 0, struct c4_alloc32): {
		struct c4_alloc32 a;

		if (copy_from_user(&a, p, sizeof(a)))
			return -EFAULT;
		return client_add(c, c4_new(a.len, a.align, a.mask, a.flags),
				  &((struct c4_alloc32 __user *)p)->handle);
	}
	case _IOWR('I', 6, struct c4_custom32): {
		struct c4_custom32 cd;

		if (copy_from_user(&cd, p, sizeof(cd)))
			return -EFAULT;
		return c4_custom(c, cd.cmd, compat_ptr(cd.arg), true);
	}
	case _IOWR('I', 0, struct c4_alloc):
	case _IOWR('I', 6, struct c4_custom):
		return -ENOTTY;
	default:
		return c4_ioctl(file, cmd, (unsigned long)p);
	}
}
#endif

static const struct file_operations c4_fops = {
	.owner = THIS_MODULE,
	.open = client_open, .release = client_close,
	.unlocked_ioctl = c4_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = c4_compat,
#endif
};

static struct miscdevice c4_misc = {
	.minor = MISC_DYNAMIC_MINOR, .name = "ion", .fops = &c4_fops,
};
module_misc_device(c4_misc);
MODULE_DESCRIPTION("C4 legacy ION ordinary graphics & M4U multimedia DMA buffers");
MODULE_LICENSE("GPL");
