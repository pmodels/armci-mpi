/*
 * Copyright (C) 2026. See COPYRIGHT in top-level directory.
 */

#ifndef HAVE_GMR_POOL_H
#define HAVE_GMR_POOL_H

#include "gmr.h"

/* Pool mode: ARMCI_Malloc and ARMCI_Free are served from one big window that
 * lives from ARMCI_Init to ARMCI_Finalize, instead of creating one window per
 * allocation.  The window is sized by ARMCI_Set_shm_limit / ARMCI_SHM_LIMIT
 * and sub-allocated by a small allocator (see gmr_pool.cc).
 *
 * It is selected with ARMCI_GMR_LOOKUP=pool and is only enabled if a shm
 * limit was set before ARMCI_Init; otherwise ARMCI uses the default
 * window-per-allocation implementation.  It is the user's responsibility to
 * choose a limit that is valid for the MPI implementation and large enough
 * for the application: allocation failure is fatal.
 *
 * This interface is plain C; it is implemented in C++ (gmr_pool.cc).
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Collective on ARMCI_GROUP_WORLD.  Creates the pool window if the "pool"
  * registry was selected; otherwise does nothing. */
void gmr_pool_init(void);

/** Collective on ARMCI_GROUP_WORLD.  Destroys the pool window (if any).
  * @return the number of allocations the calling process never freed. */
int  gmr_pool_finalize(void);

/** True if ARMCI_Malloc / ARMCI_Free use the pool. */
int  gmr_pool_active(void);

/** The pool has a second, small window for tiny allocations (counters such as
  * NXTVAL's), so that they do not queue behind long accumulates on the big
  * window.  Allocations of at most gmr_pool_small_max() bytes go there;
  * gmr_pool_small_size() is its size per process.  Both are 0 if disabled
  * (ARMCI_POOL_SMALL_MAX=0) or if the pool is not active. */
size_t gmr_pool_small_max(void);
size_t gmr_pool_small_size(void);

/** ARMCI_Malloc_group for the pool.  Collective on group. */
int  gmr_pool_malloc(void **base_ptrs, armci_size_t size, ARMCI_Group *group);

/** ARMCI_Free_group for the pool.  Collective on group. */
int  gmr_pool_free(void *ptr, ARMCI_Group *group);

/** Does ptr point into a live allocation on process proc?  Only meaningful
  * with ARMCI_CHECK_POINTERS=1, which makes the pool remember the live
  * allocations of every process; returns 1 if the pool does not do that. */
int  gmr_pool_valid(void *ptr, int proc);
/** Pool mode: do the nbytes at ptr on process proc lie inside one live allocation?  (Always true when
  * the pool is not active.)  The pool's window spans many allocations, so MPI cannot catch a transfer
  * that runs off the end of one; every remote put, get and atomic checks this instead. */
int  gmr_pool_range_ok(void *ptr, size_t nbytes, int proc);
/** Abort with a message saying what is wrong with the transfer. */
void gmr_pool_range_fail(void *ptr, size_t nbytes, int proc);

/* In pool mode the window is far larger than any allocation, so the window bounds check above cannot
 * see a transfer that runs past the end of an allocation: check the allocation itself.  (Index mode
 * needs no such check: every allocation is its own window.) */
#ifdef NO_SEATBELTS
#define gmr_check_allocation(ptr, nbytes, proc) ((void) 0)
#else
#define gmr_check_allocation(ptr, nbytes, proc) \
  do { if (unlikely(!gmr_pool_range_ok((ptr), (size_t) (nbytes), (proc)))) gmr_pool_range_fail((ptr), (size_t) (nbytes), (proc)); } while (0)
#endif
/** ARMCI_ACC_TRACE: base of the allocation containing ptr (NULL if not in the pool). */
void *gmr_pool_alloc_base(void *ptr, int proc);

#ifdef __cplusplus
}
#endif

#endif /* HAVE_GMR_POOL_H */
