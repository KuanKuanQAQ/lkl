// SPDX-License-Identifier: GPL-2.0
/*
 * Authoritative EVL /dev/evl VFS hierarchy and per-process fd table inside LKL.
 *
 * All struct files_struct, struct file, dentry, and inode allocations for
 * trusted domain fds live strictly inside LKL RAM (EVL_MEM_LKL_RAM).
 * Cross-boundary APIs pass only scalar handles/tokens/cookies so host
 * CONFIG_DOVETAIL struct layouts never collide with LKL's internal VFS structs.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/fcntl.h>
#include <linux/namei.h>
#include <linux/mount.h>
#include <linux/anon_inodes.h>
#include <linux/task_work.h>
#include <linux/bitmap.h>
#include <linux/spinlock.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <asm/syscalls.h>
#include <asm/evl_vfs.h>

#define LKL_EVL_DEV_ROOT	"/dev/evl"
#define LKL_EVL_PATH_MAX	160

struct lkl_evl_node_slot {
	bool live;
	u64 token;
};

static dev_t lkl_evl_devt;
static struct cdev lkl_evl_cdev;
static bool lkl_evl_vfs_ready;
static lkl_evl_release_cb_t lkl_evl_release_cb;
static DECLARE_BITMAP(lkl_evl_minor_map, LKL_EVL_MAX_MINORS);
static struct lkl_evl_node_slot lkl_evl_nodes[LKL_EVL_MAX_MINORS];
static DEFINE_SPINLOCK(lkl_evl_node_lock);

/* Clean permanently-empty template for per-process dup_fd(). */
static struct files_struct lkl_evl_empty_files = {
	.count		= ATOMIC_INIT(1),
	.fdt		= &lkl_evl_empty_files.fdtab,
	.fdtab		= {
		.max_fds	= NR_OPEN_DEFAULT,
		.fd		= &lkl_evl_empty_files.fd_array[0],
		.close_on_exec	= lkl_evl_empty_files.close_on_exec_init,
		.open_fds	= lkl_evl_empty_files.open_fds_init,
		.full_fds_bits	= lkl_evl_empty_files.full_fds_bits_init,
	},
	.file_lock	= __SPIN_LOCK_UNLOCKED(lkl_evl_empty_files.file_lock),
	.resize_wait	= __WAIT_QUEUE_HEAD_INITIALIZER(lkl_evl_empty_files.resize_wait),
};

static int lkl_evl_chrdev_open(struct inode *inode, struct file *filp)
{
	unsigned int minor = iminor(inode);
	bool live;

	if (minor >= LKL_EVL_MAX_MINORS)
		return -ENODEV;

	spin_lock(&lkl_evl_node_lock);
	live = lkl_evl_nodes[minor].live;
	spin_unlock(&lkl_evl_node_lock);

	if (!live)
		return -ENODEV;

	filp->private_data = NULL;
	stream_open(inode, filp);

	return 0;
}

static int lkl_evl_file_release(struct inode *inode, struct file *filp)
{
	u64 cookie = (u64)(uintptr_t)filp->private_data;

	filp->private_data = NULL;
	if (cookie && lkl_evl_release_cb)
		lkl_evl_release_cb(cookie);

	return 0;
}

static const struct file_operations lkl_evl_chrdev_fops = {
	.open		= lkl_evl_chrdev_open,
	.release	= lkl_evl_file_release,
};

static const struct file_operations lkl_evl_anon_fops = {
	.release	= lkl_evl_file_release,
};

static void lkl_evl_sync_fput(void)
{
	task_work_run();
	flush_delayed_fput();
}

static int lkl_evl_mkdir_one(const char *path, umode_t mode)
{
	struct path parent;
	struct dentry *dentry;
	int err;

	dentry = kern_path_create(AT_FDCWD, path, &parent, LOOKUP_DIRECTORY);
	if (IS_ERR(dentry)) {
		err = PTR_ERR(dentry);
		return err == -EEXIST ? 0 : err;
	}

	err = vfs_mkdir(&nop_mnt_idmap, d_inode(parent.dentry), dentry, mode);
	done_path_create(&parent, dentry);
	return err == -EEXIST ? 0 : err;
}

static bool lkl_evl_valid_relpath(const char *relpath)
{
	const char *p;

	if (!relpath || !relpath[0] || relpath[0] == '/')
		return false;

	for (p = relpath; *p; p++) {
		if (p[0] == '.' && p[1] == '.' &&
		    (p == relpath || p[-1] == '/') &&
		    (p[2] == '\0' || p[2] == '/'))
			return false;
	}

	return true;
}

static int lkl_evl_format_path(char *dst, size_t dstlen, const char *relpath)
{
	int n;

	if (!lkl_evl_valid_relpath(relpath))
		return -EINVAL;

	n = snprintf(dst, dstlen, "%s/%s", LKL_EVL_DEV_ROOT, relpath);
	if (n < 0 || (size_t)n >= dstlen)
		return -ENAMETOOLONG;

	return 0;
}

/* ------------------------------------------------ Init & Node Lifecycle */

static long do_vfs_init(void *arg)
{
	int ret;

	if (lkl_evl_vfs_ready)
		return 0;

	lkl_evl_release_cb = (lkl_evl_release_cb_t)arg;

	ret = lkl_evl_mkdir_one("/dev", 0755);
	if (ret)
		return ret;

	ret = lkl_evl_mkdir_one(LKL_EVL_DEV_ROOT, 0755);
	if (ret)
		return ret;

	ret = alloc_chrdev_region(&lkl_evl_devt, 0, LKL_EVL_MAX_MINORS, "evl");
	if (ret)
		return ret;

	cdev_init(&lkl_evl_cdev, &lkl_evl_chrdev_fops);
	ret = cdev_add(&lkl_evl_cdev, lkl_evl_devt, LKL_EVL_MAX_MINORS);
	if (ret) {
		unregister_chrdev_region(lkl_evl_devt, LKL_EVL_MAX_MINORS);
		lkl_evl_devt = 0;
		return ret;
	}

	lkl_evl_vfs_ready = true;
	return 0;
}

int lkl_evl_vfs_init(lkl_evl_release_cb_t release_cb)
{
	return (int)lkl_call_in_host_ctx(do_vfs_init, (void *)release_cb);
}

struct node_reg_ctx {
	const char *relpath;
	unsigned int mode;
	u64 token;
	int *minor_out;
};

static long do_node_register(void *arg)
{
	struct node_reg_ctx *ctx = arg;
	char fullpath[LKL_EVL_PATH_MAX];
	char dirpath[LKL_EVL_PATH_MAX];
	struct path parent;
	struct dentry *dentry;
	const char *slash;
	unsigned int minor;
	int ret;

	if (!lkl_evl_vfs_ready)
		return -ENODEV;

	ret = lkl_evl_format_path(fullpath, sizeof(fullpath), ctx->relpath);
	if (ret)
		return ret;

	slash = strchr(ctx->relpath, '/');
	if (slash) {
		size_t dlen = (size_t)(slash - ctx->relpath);

		if (dlen == 0 || strchr(slash + 1, '/'))
			return -EINVAL;
		if (snprintf(dirpath, sizeof(dirpath), "%s/%.*s",
			     LKL_EVL_DEV_ROOT, (int)dlen, ctx->relpath) >=
		    (int)sizeof(dirpath))
			return -ENAMETOOLONG;

		ret = lkl_evl_mkdir_one(dirpath, 0755);
		if (ret)
			return ret;
	}

	spin_lock(&lkl_evl_node_lock);
	minor = find_first_zero_bit(lkl_evl_minor_map, LKL_EVL_MAX_MINORS);
	if (minor >= LKL_EVL_MAX_MINORS) {
		spin_unlock(&lkl_evl_node_lock);
		return -ENOSPC;
	}
	set_bit(minor, lkl_evl_minor_map);
	lkl_evl_nodes[minor].token = ctx->token;
	lkl_evl_nodes[minor].live = true;
	spin_unlock(&lkl_evl_node_lock);

	dentry = kern_path_create(AT_FDCWD, fullpath, &parent, 0);
	if (IS_ERR(dentry)) {
		ret = PTR_ERR(dentry);
		goto fail_minor;
	}

	ret = vfs_mknod(&nop_mnt_idmap, d_inode(parent.dentry), dentry,
			S_IFCHR | (ctx->mode & 0777),
			MKDEV(MAJOR(lkl_evl_devt), minor));
	done_path_create(&parent, dentry);
	if (ret)
		goto fail_minor;

	if (ctx->minor_out)
		*ctx->minor_out = (int)minor;

	return 0;

fail_minor:
	spin_lock(&lkl_evl_node_lock);
	lkl_evl_nodes[minor].live = false;
	lkl_evl_nodes[minor].token = 0;
	clear_bit(minor, lkl_evl_minor_map);
	spin_unlock(&lkl_evl_node_lock);
	return ret;
}

int lkl_evl_node_register(const char *relpath, unsigned int mode,
			  u64 node_token, int *minor_out)
{
	struct node_reg_ctx ctx = {
		.relpath = relpath,
		.mode = mode,
		.token = node_token,
		.minor_out = minor_out,
	};

	return (int)lkl_call_in_host_ctx(do_node_register, &ctx);
}

struct node_unreg_ctx {
	const char *relpath;
	int minor;
};

static long do_node_unregister(void *arg)
{
	struct node_unreg_ctx *ctx = arg;
	char fullpath[LKL_EVL_PATH_MAX];
	struct path parent;
	struct dentry *dentry;
	int ret = 0;

	if (!lkl_evl_vfs_ready)
		return -ENODEV;

	if (ctx->minor >= 0 && ctx->minor < LKL_EVL_MAX_MINORS) {
		spin_lock(&lkl_evl_node_lock);
		lkl_evl_nodes[ctx->minor].live = false;
		lkl_evl_nodes[ctx->minor].token = 0;
		spin_unlock(&lkl_evl_node_lock);
	}

	if (ctx->relpath && ctx->relpath[0]) {
		ret = lkl_evl_format_path(fullpath, sizeof(fullpath),
					  ctx->relpath);
		if (!ret) {
			dentry = kern_path_locked(fullpath, &parent);
			if (!IS_ERR(dentry)) {
				if (d_really_is_positive(dentry))
					ret = vfs_unlink(&nop_mnt_idmap,
							 d_inode(parent.dentry),
							 dentry, NULL);
				inode_unlock(d_inode(parent.dentry));
				dput(dentry);
				path_put(&parent);
			} else {
				ret = PTR_ERR(dentry);
			}
		}
	}

	if (ctx->minor >= 0 && ctx->minor < LKL_EVL_MAX_MINORS) {
		spin_lock(&lkl_evl_node_lock);
		clear_bit(ctx->minor, lkl_evl_minor_map);
		spin_unlock(&lkl_evl_node_lock);
	}

	return ret == -ENOENT ? 0 : ret;
}

int lkl_evl_node_unregister(const char *relpath, int minor)
{
	struct node_unreg_ctx ctx = {
		.relpath = relpath,
		.minor = minor,
	};

	return (int)lkl_call_in_host_ctx(do_node_unregister, &ctx);
}

static long do_node_exists(void *arg)
{
	const char *relpath = arg;
	char fullpath[LKL_EVL_PATH_MAX];
	struct path path;
	int ret;

	if (!lkl_evl_vfs_ready)
		return 0;

	ret = lkl_evl_format_path(fullpath, sizeof(fullpath), relpath);
	if (ret)
		return 0;

	ret = kern_path(fullpath, LOOKUP_FOLLOW, &path);
	if (ret)
		return 0;

	ret = S_ISCHR(d_inode(path.dentry)->i_mode) ? 1 : 0;
	path_put(&path);
	return ret;
}

int lkl_evl_node_exists(const char *relpath)
{
	return (int)lkl_call_in_host_ctx(do_node_exists, (void *)relpath);
}

/* ------------------------------------------------ Per-Process files_struct */

static long do_files_alloc(void *arg)
{
	struct files_struct **out = arg;
	struct files_struct *fs;

	if (!lkl_evl_vfs_ready)
		return -ENODEV;

	fs = dup_fd(&lkl_evl_empty_files, NULL);
	if (IS_ERR(fs))
		return PTR_ERR(fs);

	*out = fs;
	return 0;
}

void *lkl_evl_files_alloc(void)
{
	struct files_struct *fs = NULL;
	long ret;

	ret = lkl_call_in_host_ctx(do_files_alloc, &fs);
	if (ret)
		return ERR_PTR(ret);

	return fs;
}

static long do_files_put(void *arg)
{
	struct files_struct *fs = arg;

	if (!fs)
		return 0;

	put_files_struct(fs);
	lkl_evl_sync_fput();
	return 0;
}

void lkl_evl_files_put(void *lkl_files)
{
	if (!lkl_files)
		return;

	lkl_call_in_host_ctx(do_files_put, lkl_files);
}

/* ------------------------------------------------ LKL FD Operations */

static bool lkl_evl_path_is_allowed(const char *path)
{
	size_t prefix_len = sizeof(LKL_EVL_DEV_ROOT) - 1;

	if (!path)
		return false;
	if (strncmp(path, LKL_EVL_DEV_ROOT, prefix_len) != 0)
		return false;
	if (path[prefix_len] != '/')
		return false;

	return lkl_evl_valid_relpath(path + prefix_len + 1);
}

struct fd_open_ctx {
	struct files_struct *files;
	const char *path;
	int flags;
	int mode;
	u64 *token_out;
	unsigned int *fl_out;
};

static long do_fd_open(void *arg)
{
	struct fd_open_ctx *ctx = arg;
	struct files_struct *saved_files;
	struct file *filp;
	struct inode *inode;
	unsigned int minor;
	u64 token;
	bool live;
	int open_flags, fd;

	if (!lkl_evl_vfs_ready || !ctx->files)
		return -ENODEV;

	if (!lkl_evl_path_is_allowed(ctx->path))
		return -ENOENT;

	/* Never allow creating or truncating files in LKL /dev/evl. */
	open_flags = ctx->flags & ~(O_CREAT | O_EXCL | O_TRUNC);

	saved_files = current->files;
	current->files = ctx->files;

	filp = filp_open(ctx->path, open_flags, ctx->mode);
	if (IS_ERR(filp)) {
		fd = PTR_ERR(filp);
		goto out_restore;
	}

	inode = file_inode(filp);
	if (!S_ISCHR(inode->i_mode) || inode->i_cdev != &lkl_evl_cdev) {
		fput(filp);
		lkl_evl_sync_fput();
		fd = -ENODEV;
		goto out_restore;
	}

	minor = iminor(inode);
	if (minor >= LKL_EVL_MAX_MINORS) {
		fput(filp);
		lkl_evl_sync_fput();
		fd = -ENODEV;
		goto out_restore;
	}

	spin_lock(&lkl_evl_node_lock);
	live = lkl_evl_nodes[minor].live;
	token = lkl_evl_nodes[minor].token;
	spin_unlock(&lkl_evl_node_lock);
	if (!live) {
		fput(filp);
		lkl_evl_sync_fput();
		fd = -ENODEV;
		goto out_restore;
	}

	fd = get_unused_fd_flags(open_flags & O_CLOEXEC);
	if (fd < 0) {
		fput(filp);
		lkl_evl_sync_fput();
		goto out_restore;
	}

	if (ctx->token_out)
		*ctx->token_out = token;
	if (ctx->fl_out)
		*ctx->fl_out = filp->f_flags;

	fd_install(fd, filp);

out_restore:
	current->files = saved_files;
	return fd;
}

int lkl_evl_fd_open(void *lkl_files, const char *path, int flags, int mode,
		    u64 *node_token_out, unsigned int *fl_out)
{
	struct fd_open_ctx ctx = {
		.files = lkl_files,
		.path = path,
		.flags = flags,
		.mode = mode,
		.token_out = node_token_out,
		.fl_out = fl_out,
	};

	return (int)lkl_call_in_host_ctx(do_fd_open, &ctx);
}

struct fd_bind_ctx {
	struct files_struct *files;
	unsigned int fd;
	u64 cookie;
};

static long do_fd_bind_cookie(void *arg)
{
	struct fd_bind_ctx *ctx = arg;
	struct files_struct *saved_files;
	struct file *filp;
	int ret = 0;

	if (!ctx->files)
		return -EINVAL;

	saved_files = current->files;
	current->files = ctx->files;

	filp = fget_raw(ctx->fd);
	if (!filp) {
		ret = -EBADF;
	} else {
		filp->private_data = (void *)(uintptr_t)ctx->cookie;
		fput(filp);
	}

	current->files = saved_files;
	return ret;
}

int lkl_evl_fd_bind_cookie(void *lkl_files, unsigned int fd, u64 cookie)
{
	struct fd_bind_ctx ctx = {
		.files = lkl_files,
		.fd = fd,
		.cookie = cookie,
	};

	return (int)lkl_call_in_host_ctx(do_fd_bind_cookie, &ctx);
}

struct fd_anon_ctx {
	struct files_struct *files;
	const char *name;
	int flags;
	u64 cookie;
	unsigned int *fl_out;
};

static long do_fd_anon(void *arg)
{
	struct fd_anon_ctx *ctx = arg;
	struct files_struct *saved_files;
	struct file *filp;
	int fd;

	if (!lkl_evl_vfs_ready || !ctx->files)
		return -ENODEV;

	saved_files = current->files;
	current->files = ctx->files;

	filp = anon_inode_getfile(ctx->name ? ctx->name : "[evl]",
				  &lkl_evl_anon_fops,
				  (void *)(uintptr_t)ctx->cookie,
				  ctx->flags);
	if (IS_ERR(filp)) {
		fd = PTR_ERR(filp);
		goto out_restore;
	}

	fd = get_unused_fd_flags(ctx->flags & O_CLOEXEC);
	if (fd < 0) {
		/* Clear cookie so caller owns rollback without double release. */
		filp->private_data = NULL;
		fput(filp);
		lkl_evl_sync_fput();
		goto out_restore;
	}

	if (ctx->fl_out)
		*ctx->fl_out = filp->f_flags;

	fd_install(fd, filp);

out_restore:
	current->files = saved_files;
	return fd;
}

int lkl_evl_fd_anon(void *lkl_files, const char *name, int flags, u64 cookie,
		    unsigned int *fl_out)
{
	struct fd_anon_ctx ctx = {
		.files = lkl_files,
		.name = name,
		.flags = flags,
		.cookie = cookie,
		.fl_out = fl_out,
	};

	return (int)lkl_call_in_host_ctx(do_fd_anon, &ctx);
}

struct fd_close_ctx {
	struct files_struct *files;
	unsigned int fd;
};

static long do_fd_close(void *arg)
{
	struct fd_close_ctx *ctx = arg;
	struct files_struct *saved_files;
	int ret;

	if (!ctx->files)
		return -EBADF;

	saved_files = current->files;
	current->files = ctx->files;

	ret = close_fd(ctx->fd);
	lkl_evl_sync_fput();

	current->files = saved_files;
	return ret;
}

int lkl_evl_fd_close(void *lkl_files, unsigned int fd)
{
	struct fd_close_ctx ctx = {
		.files = lkl_files,
		.fd = fd,
	};

	return (int)lkl_call_in_host_ctx(do_fd_close, &ctx);
}

struct fd_dup_ctx {
	struct files_struct *files;
	unsigned int oldfd;
	int newfd;
	int flags;
	u64 *cookie_out;
	unsigned int *fl_out;
};

static long do_fd_dup(void *arg)
{
	struct fd_dup_ctx *ctx = arg;
	struct files_struct *saved_files;
	struct file *filp;
	int ret;

	if (!ctx->files)
		return -EBADF;

	if (ctx->flags & ~O_CLOEXEC)
		return -EINVAL;

	saved_files = current->files;
	current->files = ctx->files;

	filp = fget_raw(ctx->oldfd);
	if (!filp) {
		ret = -EBADF;
		goto out_restore;
	}

	if (ctx->newfd < 0) {
		ret = get_unused_fd_flags(ctx->flags & O_CLOEXEC);
		if (ret >= 0) {
			if (ctx->cookie_out)
				*ctx->cookie_out = (u64)(uintptr_t)filp->private_data;
			if (ctx->fl_out)
				*ctx->fl_out = filp->f_flags;
			fd_install(ret, filp);
			goto out_restore;
		}
		fput(filp);
		goto out_restore;
	}

	if ((unsigned int)ctx->newfd == ctx->oldfd) {
		if (ctx->cookie_out)
			*ctx->cookie_out = (u64)(uintptr_t)filp->private_data;
		if (ctx->fl_out)
			*ctx->fl_out = filp->f_flags;
		fput(filp);
		ret = ctx->newfd;
		goto out_restore;
	}

	ret = replace_fd((unsigned int)ctx->newfd, filp, ctx->flags);
	if (ret >= 0) {
		if (ctx->cookie_out)
			*ctx->cookie_out = (u64)(uintptr_t)filp->private_data;
		if (ctx->fl_out)
			*ctx->fl_out = filp->f_flags;
	}
	fput(filp);
	lkl_evl_sync_fput();

out_restore:
	current->files = saved_files;
	return ret;
}

int lkl_evl_fd_dup(void *lkl_files, unsigned int oldfd, int newfd, int flags,
		   u64 *cookie_out, unsigned int *fl_out)
{
	struct fd_dup_ctx ctx = {
		.files = lkl_files,
		.oldfd = oldfd,
		.newfd = newfd,
		.flags = flags,
		.cookie_out = cookie_out,
		.fl_out = fl_out,
	};

	return (int)lkl_call_in_host_ctx(do_fd_dup, &ctx);
}

#define LKL_SETFL_MASK (O_APPEND | O_NONBLOCK | O_NDELAY | FASYNC | O_DIRECT | O_NOATIME)

struct fd_fcntl_ctx {
	struct files_struct *files;
	unsigned int fd;
	unsigned int cmd;
	unsigned long arg;
	u64 *dup_cookie_out;
	unsigned int *fl_out;
};

static long do_fd_fcntl(void *arg)
{
	struct fd_fcntl_ctx *ctx = arg;
	struct files_struct *saved_files;
	struct file *filp;
	long ret;

	if (!ctx->files)
		return -EBADF;

	saved_files = current->files;
	current->files = ctx->files;

	filp = fget_raw(ctx->fd);
	if (!filp) {
		ret = -EBADF;
		goto out_restore;
	}

	switch (ctx->cmd) {
	case F_DUPFD:
		ret = f_dupfd(ctx->arg, filp, 0);
		if (ret >= 0 && ctx->dup_cookie_out)
			*ctx->dup_cookie_out = (u64)(uintptr_t)filp->private_data;
		if (ret >= 0 && ctx->fl_out)
			*ctx->fl_out = filp->f_flags;
		break;
	case F_DUPFD_CLOEXEC:
		ret = f_dupfd(ctx->arg, filp, O_CLOEXEC);
		if (ret >= 0 && ctx->dup_cookie_out)
			*ctx->dup_cookie_out = (u64)(uintptr_t)filp->private_data;
		if (ret >= 0 && ctx->fl_out)
			*ctx->fl_out = filp->f_flags;
		break;
	case F_GETFD:
		ret = get_close_on_exec(ctx->fd) ? FD_CLOEXEC : 0;
		break;
	case F_SETFD:
		set_close_on_exec(ctx->fd, ctx->arg & FD_CLOEXEC);
		ret = 0;
		break;
	case F_GETFL:
		ret = filp->f_flags;
		if (ctx->fl_out)
			*ctx->fl_out = filp->f_flags;
		break;
	case F_SETFL: {
		unsigned int flags = (unsigned int)ctx->arg;

		if (flags & O_NDELAY)
			flags |= O_NONBLOCK;
		spin_lock(&filp->f_lock);
		filp->f_flags = (flags & LKL_SETFL_MASK) |
				(filp->f_flags & ~LKL_SETFL_MASK);
		if (ctx->fl_out)
			*ctx->fl_out = filp->f_flags;
		spin_unlock(&filp->f_lock);
		ret = 0;
		break;
	}
	default:
		ret = -EINVAL;
		break;
	}

	fput(filp);

out_restore:
	current->files = saved_files;
	return ret;
}

long lkl_evl_fd_fcntl(void *lkl_files, unsigned int fd, unsigned int cmd,
		      unsigned long arg, u64 *dup_cookie_out,
		      unsigned int *fl_out)
{
	struct fd_fcntl_ctx ctx = {
		.files = lkl_files,
		.fd = fd,
		.cmd = cmd,
		.arg = arg,
		.dup_cookie_out = dup_cookie_out,
		.fl_out = fl_out,
	};

	return lkl_call_in_host_ctx(do_fd_fcntl, &ctx);
}
