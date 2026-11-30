// SPDX-License-Identifier: GPL-2.0
#include <linux/string.h>
#include <linux/kstrtox.h>      /* simple_strtol */
#include <linux/stringhash.h>   /* hashlen_string */
#include <linux/rbtree.h>
#include <linux/find.h>
#include <linux/math.h>         /* int_sqrt */
#include <linux/time64.h>
#include <linux/slab.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/completion.h>
#include <asm/syscalls.h>

int lkl_evl_strcmp(const char *a, const char *b)
{
        return strcmp(a, b);
}

void lkl_evl_rb_insert_color(struct rb_node *node, struct rb_root *root)
{
        rb_insert_color(node, root);
}

unsigned long lkl_evl_find_first_bit(const unsigned long *addr,
                                     unsigned long size)
{
        return find_first_bit(addr, size);
}

struct timespec64 lkl_evl_ns_to_timespec64(s64 nsec)
{
        return ns_to_timespec64(nsec);
}

int lkl_evl_strncmp(const char *a, const char *b, size_t count)
{
        return strncmp(a, b, count);
}

char *lkl_evl_strncpy(char *dest, const char *src, size_t count)
{
        return strncpy(dest, src, count);
}

char *lkl_evl_strsep(char **s, const char *ct)
{
        return strsep(s, ct);
}

long lkl_evl_simple_strtol(const char *cp, char **endp, unsigned int base)
{
        return simple_strtol(cp, endp, base);
}

u64 lkl_evl_hashlen_string(const void *salt, const char *name)
{
        return hashlen_string(salt, name);
}

void lkl_evl_rb_erase(struct rb_node *node, struct rb_root *root)
{
        rb_erase(node, root);
}

struct rb_node *lkl_evl_rb_next(const struct rb_node *node)
{
        return rb_next(node);
}

void lkl_evl_rb_replace_node(struct rb_node *victim, struct rb_node *new,
                             struct rb_root *root)
{
        rb_replace_node(victim, new, root);
}

unsigned long lkl_evl_find_first_zero_bit(const unsigned long *addr,
                                          unsigned long size)
{
        return find_first_zero_bit(addr, size);
}

unsigned long lkl_evl_int_sqrt(unsigned long x)
{
        return int_sqrt(x);
}

struct evl_selftest_ctx {
	unsigned long ram_start;
	unsigned long ram_end;
};

static noinline int selftest_stack_depth(int depth, u8 seed)
{
	volatile u8 buf[1024];
	int i;

	for (i = 0; i < (int)sizeof(buf); i++)
		buf[i] = (u8)(seed + i + depth);

	if (depth > 1) {
		int ret = selftest_stack_depth(depth - 1, (u8)(seed + 1));
		if (ret)
			return ret;
	}

	for (i = 0; i < (int)sizeof(buf); i++) {
		if (buf[i] != (u8)(seed + i + depth))
			return -EFAULT;
	}

	return 0;
}

static int selftest_kthread_fn(void *arg)
{
	struct completion *done = arg;

	complete(done);
	while (!kthread_should_stop())
		msleep(2);

	return 0;
}

static long do_evl_selftest(void *arg)
{
	struct evl_selftest_ctx *ctx = arg;
	void *p, *va;
	struct page *pg;
	struct task_struct *kt;
	DECLARE_COMPLETION_ONSTACK(kt_done);
	int ret;

	/* 1. Exercise >16KB of stack depth (proves 64KB EVL stack is active) */
	ret = selftest_stack_depth(16, 0x5a);
	if (ret)
		return ret;

	/* 2. kmalloc must fall strictly inside EVL_MEM_LKL_RAM */
	p = kmalloc(256, GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	if ((unsigned long)p < ctx->ram_start ||
	    (unsigned long)p + 256 > ctx->ram_end) {
		kfree(p);
		return -ERANGE;
	}
	memset(p, 0xa5, 256);
	kfree(p);

	/* 3. Multi-order alloc_pages + virt_to_page/page_to_virt round-trip */
	pg = alloc_pages(GFP_KERNEL, 3);
	if (!pg)
		return -ENOMEM;
	va = page_to_virt(pg);
	if ((unsigned long)va < ctx->ram_start ||
	    (unsigned long)va + (8UL * PAGE_SIZE) > ctx->ram_end ||
	    virt_to_page(va) != pg ||
	    page_to_virt(virt_to_page(va)) != va) {
		__free_pages(pg, 3);
		return -ERANGE;
	}
	memset(va, 0x3c, 8UL * PAGE_SIZE);
	__free_pages(pg, 3);

	/* 4. LKL timer & clockevent path via msleep(20) */
	msleep(20);

	/* 5. LKL kthread create -> run -> stop -> join recycle */
	kt = kthread_run(selftest_kthread_fn, &kt_done, "lkl-selftest");
	if (IS_ERR(kt))
		return PTR_ERR(kt);
	wait_for_completion(&kt_done);
	kthread_stop(kt);

	return 0;
}

int lkl_evl_selftest(unsigned long ram_start, unsigned long ram_end)
{
	struct evl_selftest_ctx ctx = {
		.ram_start = ram_start,
		.ram_end = ram_end,
	};

	return (int)lkl_call_in_host_ctx(do_evl_selftest, &ctx);
}
