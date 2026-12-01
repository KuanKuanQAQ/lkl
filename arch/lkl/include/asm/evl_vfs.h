/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_EVL_VFS_H
#define _ASM_LKL_EVL_VFS_H

#include <linux/types.h>

#define LKL_EVL_MAX_MINORS	1024

typedef void (*lkl_evl_release_cb_t)(u64 domain_cookie);

int lkl_evl_vfs_init(lkl_evl_release_cb_t release_cb);
int lkl_evl_node_register(const char *relpath, unsigned int mode,
			  u64 node_token, int *minor_out);
int lkl_evl_node_unregister(const char *relpath, int minor);
int lkl_evl_node_exists(const char *relpath);

void *lkl_evl_files_alloc(void);
void lkl_evl_files_put(void *lkl_files);

int lkl_evl_fd_open(void *lkl_files, const char *path, int flags, int mode,
		    u64 *node_token_out, unsigned int *fl_out);
int lkl_evl_fd_bind_cookie(void *lkl_files, unsigned int fd, u64 cookie);
int lkl_evl_fd_anon(void *lkl_files, const char *name, int flags, u64 cookie,
		    unsigned int *fl_out);
int lkl_evl_fd_close(void *lkl_files, unsigned int fd);
int lkl_evl_fd_dup(void *lkl_files, unsigned int oldfd, int newfd, int flags,
		   u64 *cookie_out, unsigned int *fl_out);
long lkl_evl_fd_fcntl(void *lkl_files, unsigned int fd, unsigned int cmd,
		      unsigned long arg, u64 *dup_cookie_out,
		      unsigned int *fl_out);

#endif /* _ASM_LKL_EVL_VFS_H */
