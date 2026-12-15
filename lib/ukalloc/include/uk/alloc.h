/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Simon Kuenzer <simon.kuenzer@neclab.eu>
 *          Florian Schmidt <florian.schmidt@neclab.eu>
 *
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 * Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __UK_ALLOC_H__
#define __UK_ALLOC_H__

#include <uk/arch/types.h>
#include <uk/arch/limits.h>
#include <uk/config.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <errno.h>

#ifdef __cplusplus
extern "C" {
#endif

struct uk_alloc;

typedef void* (*uk_alloc_malloc_func_t)
		(struct uk_alloc *a, __sz size);
typedef void* (*uk_alloc_calloc_func_t)
		(struct uk_alloc *a, __sz nmemb, __sz size);
typedef int   (*uk_alloc_posix_memalign_func_t)
		(struct uk_alloc *a, void **memptr, __sz align, __sz size);
typedef void* (*uk_alloc_memalign_func_t)
		(struct uk_alloc *a, __sz align, __sz size);
typedef void* (*uk_alloc_realloc_func_t)
		(struct uk_alloc *a, void *ptr, __sz size);
typedef void  (*uk_alloc_free_func_t)
		(struct uk_alloc *a, void *ptr);
typedef void* (*uk_alloc_palloc_func_t)
		(struct uk_alloc *a, unsigned long num_pages);
typedef void  (*uk_alloc_pfree_func_t)
		(struct uk_alloc *a, void *ptr, unsigned long num_pages);
typedef int   (*uk_alloc_addmem_func_t)
		(struct uk_alloc *a, void *base, __sz size);
typedef __ssz (*uk_alloc_getsize_func_t)
		(struct uk_alloc *a);
typedef long  (*uk_alloc_getpsize_func_t)
		(struct uk_alloc *a);
typedef int   (*uk_alloc_grow_func_t)
		(struct uk_alloc *a, __sz min_len, void *ctx);

#if CONFIG_LIBUKALLOC_IFSTATS
struct uk_alloc_stats {
	__sz last_alloc_size; /* size of the last allocation */
	__sz max_alloc_size; /* biggest satisfied allocation size */
	__sz min_alloc_size; /* smallest satisfied allocation size */

	__u64 tot_nb_allocs; /* total number of satisfied allocations */
	__u64 tot_nb_frees;  /* total number of satisfied free operations */
	__s64 cur_nb_allocs; /* current number of active allocations */
	__s64 max_nb_allocs; /* maximum number of active allocations */

	__ssz cur_mem_use; /* current used memory by allocations */
	__ssz max_mem_use; /* maximum amount of memory used by allocations */

	__u64 nb_enomem; /* number of times failing allocation requests */
};
#endif /* CONFIG_LIBUKALLOC_IFSTATS */

struct uk_alloc {
	/* memory allocation */
	uk_alloc_malloc_func_t malloc;
	uk_alloc_calloc_func_t calloc;
	uk_alloc_realloc_func_t realloc;
	uk_alloc_posix_memalign_func_t posix_memalign;
	uk_alloc_memalign_func_t memalign;
	uk_alloc_free_func_t free;

#if CONFIG_LIBUKALLOC_IFMALLOC
	uk_alloc_free_func_t free_backend;
	uk_alloc_malloc_func_t malloc_backend;
#endif

	/* page allocation interface */
	uk_alloc_palloc_func_t palloc;
	uk_alloc_pfree_func_t pfree;
	/* optional interfaces, but recommended */
	uk_alloc_getsize_func_t maxalloc; /* biggest alloc req. (bytes) */
	uk_alloc_getsize_func_t availmem; /* total memory available (bytes) */
	uk_alloc_getpsize_func_t pmaxalloc; /* biggest alloc req. (pages) */
	uk_alloc_getpsize_func_t pavailmem; /* total pages available */
	/* optional interface */
	uk_alloc_addmem_func_t addmem;

#if CONFIG_LIBUKALLOC_IFSTATS
	struct uk_alloc_stats _stats;
#endif

	/* optional: provides more memory when an allocation fails, see
	 * uk_alloc_set_grow()
	 */
	uk_alloc_grow_func_t grow;
	void *grow_ctx;

	/* internal */
	unsigned int _nest; /* nesting depth of allocation calls */
	struct uk_alloc *next;
	__u8 priv[];
};

extern struct uk_alloc *_uk_alloc_head;

/* Iterate over all registered allocators */
#define uk_alloc_foreach(iter)			\
	for (iter = _uk_alloc_head;		\
	     iter != __NULL;			\
	     iter = iter->next)

#if CONFIG_LIBUKALLOC_IFSTATS_PERLIB
struct uk_alloc *uk_alloc_get_default(void);
#else /* !CONFIG_LIBUKALLOC_IFSTATS_PERLIB */
static inline struct uk_alloc *uk_alloc_get_default(void)
{
	return _uk_alloc_head;
}
#endif /* !CONFIG_LIBUKALLOC_IFSTATS_PERLIB */

/* wrapper functions */

/*
 * Calls `call` on allocator `a`, which stores its result in `ret`. If `failed`
 * is true afterwards and the allocator has a grow callback, asks the callback
 * for at least `len` bytes of additional memory and retries `call` once.
 * `failed` must only be true for failures that more memory can fix, not for
 * requests that fail by definition (e.g., size 0) or are invalid. Otherwise,
 * each such call would grow the allocator for nothing.
 *
 * Only the outermost allocation call on an allocator may grow it. Allocation
 * functions are often implemented on top of each other (e.g., malloc() on top
 * of palloc()), so without this, a single failing request would grow the
 * allocator several times. The grow callback itself also runs nested, so that
 * allocations from within it cannot recurse into it.
 *
 * Note: Like the rest of ukalloc, this is not thread-safe. It relies on the
 * same assumptions as the allocators themselves.
 */
#define _uk_alloc_call_grow(a, ret, call, failed, len)			\
	do {								\
		(a)->_nest++;						\
		(ret) = (call);						\
		(a)->_nest--;						\
		if (unlikely(failed) && (a)->grow && !(a)->_nest) {	\
			int _rc;					\
									\
			(a)->_nest++;					\
			_rc = (a)->grow((a), (len), (a)->grow_ctx);	\
			if (!_rc)					\
				(ret) = (call);				\
			(a)->_nest--;					\
		}							\
	} while (0)

static inline __sz _uk_alloc_mul_sat(__sz a, __sz b)
{
	if (b && a > __SZ_MAX / b)
		return __SZ_MAX;
	return a * b;
}

static inline __sz _uk_alloc_add_sat(__sz a, __sz b)
{
	if (a > __SZ_MAX - b)
		return __SZ_MAX;
	return a + b;
}

/**
 * Sets a callback that is called when an allocation on `a` fails. The
 * callback should add at least `min_len` bytes of memory to `a` (e.g., with
 * uk_alloc_addmem()) and return 0, or return a negative error code if it
 * cannot. On success, the allocation is retried once. The callback must not
 * allocate from `a`.
 *
 * @param a
 *   The allocator
 * @param grow
 *   The callback, or NULL to remove it
 * @param ctx
 *   Passed to the callback
 */
static inline void uk_alloc_set_grow(struct uk_alloc *a,
				     uk_alloc_grow_func_t grow, void *ctx)
{
	UK_ASSERT(a);
	a->grow     = grow;
	a->grow_ctx = ctx;
}

static inline void *uk_do_malloc(struct uk_alloc *a, __sz size)
{
	void *ret;

	UK_ASSERT(a);
	_uk_alloc_call_grow(a, ret, a->malloc(a, size), !ret && size, size);
	return ret;
}

/**
 * Allocate an object of `size` bytes.
 *
 * @param a Allocator
 * @param size Number of bytes to allocate
 *
 * @return
 *  != __NULL: Pointer to new allocation
 *  == __NULL: Failure
 */
static inline void *uk_malloc(struct uk_alloc *a, __sz size)
{
	if (unlikely(!a)) {
		errno = ENOMEM;
		return __NULL;
	}
	return uk_do_malloc(a, size);
}

static inline void *uk_do_calloc(struct uk_alloc *a,
				 __sz nmemb, __sz size)
{
	void *ret;

	UK_ASSERT(a);
	_uk_alloc_call_grow(a, ret, a->calloc(a, nmemb, size),
			    !ret && nmemb && size,
			    _uk_alloc_mul_sat(nmemb, size));
	return ret;
}

/**
 * Allocate an array of `nmemb` each of `size` bytes and zero out its memory.
 *
 * @param a Allocator
 * @param nmemb Number of items in array
 * @param size Size of each item in bytes
 *
 * @return
 *  != __NULL: Pointer to new allocation
 *  == __NULL: Failure
 */
static inline void *uk_calloc(struct uk_alloc *a,
			      __sz nmemb, __sz size)
{
	if (unlikely(!a)) {
		errno = ENOMEM;
		return __NULL;
	}
	return uk_do_calloc(a, nmemb, size);
}

#define uk_do_zalloc(a, size) uk_do_calloc((a), 1, (size))
#define uk_zalloc(a, size) uk_calloc((a), 1, (size))

static inline void *uk_do_realloc(struct uk_alloc *a,
				  void *ptr, __sz size)
{
	void *ret;

	UK_ASSERT(a);
	/* realloc() with size 0 frees `ptr` and may return NULL. Never retry
	 * it. A failed realloc() leaves `ptr` intact, so retrying is safe.
	 */
	_uk_alloc_call_grow(a, ret, a->realloc(a, ptr, size),
			    !ret && size > 0, size);
	return ret;
}

/**
 * Resize the object allocation at `ptr` to `size` while keeping its contents.
 *
 * This call may copy data over to satisfy the request.
 *
 * The value of `ptr` should no longer be used after this call completes
 * successfully.
 *
 * @param a Allocator
 * @param ptr Existing allocation
 * @param size New size of allocation in bytes
 *
 * @return
 *  != __NULL: Success, address of resized allocation
 *  == __NULL: Failure
 */
static inline void *uk_realloc(struct uk_alloc *a, void *ptr, __sz size)
{
	if (unlikely(!a)) {
		errno = ENOMEM;
		return __NULL;
	}
	return uk_do_realloc(a, ptr, size);
}

static inline int uk_do_posix_memalign(struct uk_alloc *a, void **memptr,
				       __sz align, __sz size)
{
	int ret;

	UK_ASSERT(a);
	/* Returns an error number instead of NULL. Only ENOMEM can be helped
	 * by more memory, not EINVAL (size 0 or invalid alignment).
	 */
	_uk_alloc_call_grow(a, ret, a->posix_memalign(a, memptr, align, size),
			    ret == ENOMEM, _uk_alloc_add_sat(size, align));
	return ret;
}

/**
 * Allocate an object of `size` bytes at an address multiple of `align` and
 * place its resulting address into `*memptr`.
 *
 * @param a Allocator
 * @param[out] memptr Pointer to new allocation; set to __NULL on failure
 * @param align Requested allocation alignment
 * @param size Number of bytes to allocate
 *
 * @return
 *  == 0: Success
 *  != 0: Positive(!) error code
 */
static inline int uk_posix_memalign(struct uk_alloc *a, void **memptr,
				    __sz align, __sz size)
{
	if (unlikely(!a)) {
		/* TODO: ensure memptr is left alone on err (POSIX.1-2008 TC2)*/
		*memptr = __NULL;
		return ENOMEM;
	}
	return uk_do_posix_memalign(a, memptr, align, size);
}

static inline void *uk_do_memalign(struct uk_alloc *a,
				   __sz align, __sz size)
{
	void *ret;

	UK_ASSERT(a);
	/* memalign() also fails for size 0 and invalid alignments. More
	 * memory does not help there.
	 */
	_uk_alloc_call_grow(a, ret, a->memalign(a, align, size),
			    !ret && size && !(align & (align - 1)),
			    _uk_alloc_add_sat(size, align));
	return ret;
}

/**
 * Allocate an object of `size` bytes at an address multiple of `align`.
 *
 * @param a Allocator
 * @param align Requested allocation alignment
 * @param size Number of bytes to allocate
 *
 * @return
 *  != __NULL: Pointer to new allocation
 *  == __NULL: Failure
 */
static inline void *uk_memalign(struct uk_alloc *a,
				__sz align, __sz size)
{
	if (unlikely(!a))
		return __NULL;
	return uk_do_memalign(a, align, size);
}

static inline void uk_do_free(struct uk_alloc *a, void *ptr)
{
	UK_ASSERT(a);
	a->free(a, ptr);
}

/**
 * Free the object allocation at `ptr`.
 *
 * If `ptr` is __NULL do nothing.
 * `ptr` must either be __NULL or have been obtained from an object allocation
 * function (malloc-like) of the same allocator `a`.
 *
 * @param a Allocator
 * @param ptr Pointer of object to free
 */
static inline void uk_free(struct uk_alloc *a, void *ptr)
{
	uk_do_free(a, ptr);
}

static inline void *uk_do_palloc(struct uk_alloc *a, unsigned long num_pages)
{
	void *ret;

	UK_ASSERT(a);
	_uk_alloc_call_grow(a, ret, a->palloc(a, num_pages),
			    !ret && num_pages,
			    _uk_alloc_mul_sat(num_pages, (__sz)__PAGE_SIZE));
	return ret;
}

/**
 * Allocate `num_pages` raw contiguous pages of memory.
 *
 * @param a Allocator
 * @param num_pages Number of pages to allocate
 *
 * @return
 *  != __NULL: Pointer to the beginning of the first allocated page
 *  == __NULL: Failure
 */
static inline void *uk_palloc(struct uk_alloc *a, unsigned long num_pages)
{
	if (unlikely(!a || !a->palloc))
		return __NULL;
	return uk_do_palloc(a, num_pages);
}

static inline void uk_do_pfree(struct uk_alloc *a, void *ptr,
			       unsigned long num_pages)
{
	UK_ASSERT(a);
	a->pfree(a, ptr, num_pages);
}

/**
 * Free `num_pages` previously allocated raw pages starting at `ptr`.
 *
 * `ptr` must be page-aligned; `num_pages` must be non-zero.
 *
 * The entire region described by `ptr` + `num_pages` must have been previously
 * allocated (in whole or piecemeal) by `palloc` on the same allocator `a`.
 * Pages obtained in a single `palloc` call may be freed through any combination
 * of `pfree` calls, as long as each page gets freed exactly once.
 *
 * @param a Allocator
 * @param ptr Start of region to free
 * @param num_pages Number of pages to free
 */
static inline void uk_pfree(struct uk_alloc *a, void *ptr,
			    unsigned long num_pages)
{
	uk_do_pfree(a, ptr, num_pages);
}

static inline int uk_alloc_addmem(struct uk_alloc *a, void *base,
				  __sz size)
{
	UK_ASSERT(a);
	if (a->addmem)
		return a->addmem(a, base, size);
	else
		return -ENOTSUP;
}

/* current biggest allocation request possible */
static inline __ssz uk_alloc_maxalloc(struct uk_alloc *a)
{
	UK_ASSERT(a);
	if (!a->maxalloc)
		return (__ssz) -ENOTSUP;
	return a->maxalloc(a);
}

static inline long uk_alloc_pmaxalloc(struct uk_alloc *a)
{
	UK_ASSERT(a);
	if (!a->pmaxalloc)
		return (long) -ENOTSUP;
	return a->pmaxalloc(a);
}

/* total free memory of the allocator */
static inline __ssz uk_alloc_availmem(struct uk_alloc *a)
{
	UK_ASSERT(a);
	if (!a->availmem)
		return (__ssz) -ENOTSUP;
	return a->availmem(a);
}

static inline long uk_alloc_pavailmem(struct uk_alloc *a)
{
	UK_ASSERT(a);
	if (!a->pavailmem)
		return (long) -ENOTSUP;
	return a->pavailmem(a);
}

__sz uk_alloc_availmem_total(void);

unsigned long uk_alloc_pavailmem_total(void);

#if CONFIG_LIBUKALLOC_IFSTATS
/*
 * Memory allocation statistics
 */
void uk_alloc_stats_get(struct uk_alloc *a, struct uk_alloc_stats *dst);

#if CONFIG_LIBUKALLOC_IFSTATS_GLOBAL
void uk_alloc_stats_get_global(struct uk_alloc_stats *dst);
#endif /* CONFIG_LIBUKALLOC_IFSTATS_GLOBAL */

#if CONFIG_LIBUKALLOC_IFSTATS_PERLIB
struct uk_alloc_libstats_entry {
	const char *libname;
	struct uk_alloc *a; /* default allocator wrapper for the library */
};

extern struct uk_alloc_libstats_entry _uk_alloc_libstats_start[];
extern struct uk_alloc_libstats_entry _uk_alloc_libstats_end;

#define uk_alloc_foreach_libstats(iter)					\
	for ((iter) = _uk_alloc_libstats_start;				\
	     (iter) < &_uk_alloc_libstats_end;				\
	     (iter) = (struct uk_alloc_libstats_entry *) ((__uptr)(iter) \
		      + ALIGN_UP(sizeof(struct uk_alloc_libstats_entry), 8)))

#endif /* CONFIG_LIBUKALLOC_IFSTATS_PERLIB */
#endif /* CONFIG_LIBUKALLOC_IFSTATS */

#ifdef __cplusplus
}
#endif

#endif /* __UK_ALLOC_H__ */
