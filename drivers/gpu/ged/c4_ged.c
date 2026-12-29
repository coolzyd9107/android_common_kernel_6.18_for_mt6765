// SPDX-License-Identifier: GPL-2.0-only
/*
 * C4 Gralloc Extra metadata. Layouts from GPL-2.0 bf61_ged.c,
 * checked against C4 vendor libged (32/64). No DVFS emulation.
 */
#include <linux/anon_inodes.h>
#include <linux/compat.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define GE_MAX_REGIONS 64u
#define GE_MAX_BYTES (64u << 10)
#define GE_MAX_OBJECTS 4096
#define GE_GLOBAL_LIMIT (16u << 20)

struct ge_packet {
	u32 operation, size;
	u64 input;
	s32 in_len, pad;
	u64 output;
	s32 out_len, pad2;
};

struct ge_packet32 {
	u32 operation, size, input;
	s32 in_len;
	u32 output;
	s32 out_len;
};

struct ge_io { s32 fd, region, offset_words, count_words; };
struct ge_result { s32 fd, err; };
struct ge_info { u64 id; s32 err, pad; };

struct ge_data {
	struct mutex lock;
	u64 id;
	u32 regions;
	u32 start[GE_MAX_REGIONS + 1];
	u8 bytes[];
};

static atomic64_t ge_seq = ATOMIC64_INIT(0);
static atomic_t ge_count = ATOMIC_INIT(0);
static atomic_long_t ge_bytes = ATOMIC_LONG_INIT(0);
static struct proc_dir_entry *ge_entry;

static void ge_dispose(struct ge_data *ge)
{
	atomic_long_sub(ge->start[ge->regions], &ge_bytes);
	atomic_dec(&ge_count);
	kvfree(ge);
}

static int ge_release(struct inode *inode, struct file *file)
{
	ge_dispose(file->private_data);
	return 0;
}

static const struct file_operations ge_fops = {
	.owner = THIS_MODULE,
	.release = ge_release,
};

static long ge_create(void __user *input, int ilen, void __user *output, int olen)
{
	u32 regions, lengths[GE_MAX_REGIONS], i, size = 0;
	struct ge_data *ge;
	struct ge_result result = {};
	struct file *file;
	int fd;

	if (ilen < 4 || olen != sizeof(result))
		return -EINVAL;
	if (get_user(regions, (u32 __user *)input))
		return -EFAULT;
	if (regions > GE_MAX_REGIONS || ilen != (regions + 1) * sizeof(u32))
		return -EINVAL;
	if (copy_from_user(lengths, (u32 __user *)input + 1, regions * sizeof(u32)))
		return -EFAULT;
	for (i = 0; i < regions; i++) {
		if (lengths[i] > GE_MAX_BYTES - size)
			return -E2BIG;
		size += lengths[i];
	}
	if (atomic_inc_return(&ge_count) > GE_MAX_OBJECTS) {
		atomic_dec(&ge_count);
		return -ENOSPC;
	}
	if (atomic_long_add_return(size, &ge_bytes) > GE_GLOBAL_LIMIT)
		goto uncharge;
	ge = kvzalloc(struct_size(ge, bytes, size), GFP_KERNEL_ACCOUNT);
	if (!ge)
		goto uncharge;
	mutex_init(&ge->lock);
	ge->id = atomic64_inc_return(&ge_seq);
	ge->regions = regions;
	for (i = 0; i < regions; i++)
		ge->start[i + 1] = ge->start[i] + lengths[i];

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		ge_dispose(ge);
		return fd;
	}
	file = anon_inode_getfile("ged_ge", &ge_fops, ge, O_RDWR);
	if (IS_ERR(file)) {
		put_unused_fd(fd);
		ge_dispose(ge);
		return PTR_ERR(file);
	}
	result.fd = fd;
	if (copy_to_user(output, &result, sizeof(result))) {
		put_unused_fd(fd);
		fput(file);
		return -EFAULT;
	}
	fd_install(fd, file);
	return 0;
uncharge:
	atomic_long_sub(size, &ge_bytes);
	atomic_dec(&ge_count);
	return -ENOMEM;
}

static struct file *ge_get_file(int fd)
{
	struct file *file = fget(fd);

	if (file && file->f_op != &ge_fops) {
		fput(file);
		return NULL;
	}
	return file;
}

static long ge_query(void __user *input, int ilen, void __user *output, int olen)
{
	int fd;
	struct ge_info result = {};
	struct ge_data *ge;
	struct file *file;

	if (ilen != sizeof(fd) || (olen != 12 && olen != sizeof(result)))
		return -EINVAL;
	if (get_user(fd, (int __user *)input))
		return -EFAULT;
	file = ge_get_file(fd);
	if (!file)
		return -EBADF;
	ge = file->private_data;
	result.id = ge->id;
	fput(file);
	return copy_to_user(output, &result, olen) ? -EFAULT : 0;
}

static long ge_transfer(bool store, void __user *input, int ilen,
			void __user *output, int olen)
{
	struct ge_io io;
	struct file *file;
	struct ge_data *ge;
	u32 base, words, bytes;
	u8 *tmp = NULL;
	int ret = -EINVAL;

	if (ilen < (int)sizeof(io) || olen < (int)sizeof(s32))
		return -EINVAL;
	if (copy_from_user(&io, input, sizeof(io)))
		return -EFAULT;
	if (io.region < 0 || io.offset_words < 0 || io.count_words < 0)
		return -EINVAL;
	file = ge_get_file(io.fd);
	if (!file)
		return -EBADF;
	ge = file->private_data;
	if (io.region >= ge->regions)
		goto out;
	base = ge->start[io.region];
	words = (ge->start[io.region + 1] - base) / sizeof(u32);
	if (io.offset_words > words || io.count_words > words - io.offset_words)
		goto out;
	base += io.offset_words * sizeof(u32);
	bytes = io.count_words * sizeof(u32);
	if (ilen != sizeof(io) + (store ? bytes : 0) ||
	    olen != sizeof(s32) + (store ? 0 : bytes))
		goto out;

	if (bytes) {
		tmp = kvmalloc(bytes, GFP_KERNEL_ACCOUNT);
		if (!tmp) {
			ret = -ENOMEM;
			goto out;
		}
		if (store && copy_from_user(tmp, (u8 __user *)input + sizeof(io), bytes)) {
			ret = -EFAULT;
			goto out;
		}
		mutex_lock(&ge->lock);
		if (store)
			memcpy(ge->bytes + base, tmp, bytes);
		else
			memcpy(tmp, ge->bytes + base, bytes);
		mutex_unlock(&ge->lock);
		if (!store && copy_to_user((s32 __user *)output + 1, tmp, bytes)) {
			ret = -EFAULT;
			goto out;
		}
	}
	ret = put_user(0, (s32 __user *)output);
out:
	kvfree(tmp);
	fput(file);
	return ret;
}

static long ge_dispatch(unsigned int cmd, void __user *in, int ilen,
			void __user *out, int olen)
{
	if (_IOC_TYPE(cmd) != 'g' || _IOC_DIR(cmd) != (_IOC_READ | _IOC_WRITE))
		return -ENOTTY;
	switch (_IOC_NR(cmd)) {
	case 100:
		return ge_create(in, ilen, out, olen);
	case 101:
	case 102:
		return ge_transfer(_IOC_NR(cmd) == 102, in, ilen, out, olen);
	case 105:
		return ge_query(in, ilen, out, olen);
	default:
		return -ENOTTY;
	}
}

static long ge_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ge_packet p;

	if (_IOC_SIZE(cmd) != sizeof(p))
		return -ENOTTY;
	if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
		return -EFAULT;
	if (p.operation != cmd || p.size != sizeof(p))
		return -EINVAL;
	return ge_dispatch(cmd, u64_to_user_ptr(p.input), p.in_len,
			   u64_to_user_ptr(p.output), p.out_len);
}

#ifdef CONFIG_COMPAT
static long ge_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ge_packet32 p;

	if (_IOC_SIZE(cmd) != sizeof(p))
		return -ENOTTY;
	if (copy_from_user(&p, compat_ptr(arg), sizeof(p)))
		return -EFAULT;
	if (p.operation != cmd || p.size != sizeof(p))
		return -EINVAL;
	return ge_dispatch(cmd, compat_ptr(p.input), p.in_len,
			   compat_ptr(p.output), p.out_len);
}
#endif

static const struct proc_ops ge_ops = {
	.proc_ioctl = ge_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = ge_compat_ioctl,
#endif
};

static int __init ge_init(void)
{
	/* libged opens O_RDONLY. Limit to root and Android graphics GID. */
	ge_entry = proc_create("ged", 0440, NULL, &ge_ops);
	if (!ge_entry)
		return -EBUSY;
	proc_set_user(ge_entry, GLOBAL_ROOT_UID, KGIDT_INIT(1003));
	return 0;
}

static void __exit ge_exit(void)
{
	proc_remove(ge_entry);
}
module_init(ge_init);
module_exit(ge_exit);
MODULE_DESCRIPTION("C4 MediaTek Gralloc Extra metadata operations");
MODULE_LICENSE("GPL");
