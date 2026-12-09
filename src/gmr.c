/*
 * Copyright (C) 2010. See COPYRIGHT in top-level directory.
 */

#include <armci.h>
#include <armcix.h>
#include <armci_internals.h>
#include <debug.h>
#include <gmr.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef ARMCII_GMR_LOOKUP_LIST
/** Linked list of shared memory regions.
  */
gmr_t *gmr_list = NULL;
#else
/** Array of shared memory regions, in creation order. */
gmr_t **gmr_all = NULL;
int     gmr_count = 0;
static int gmr_capacity = 0;
#endif

#ifdef HAVE_PTHREADS
static pthread_mutex_t gmr_list_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

/* Address -> window lookup index; see gmr_lookup() below. */
#ifdef ARMCII_GMR_LOOKUP_LIST
#  define gmr_index_invalidate() ((void) 0)
#  define gmr_index_free()       ((void) 0)
#else
static void gmr_index_invalidate(void);
static void gmr_index_free(void);
#endif

#ifdef USE_RMA_REQUESTS

#if defined(OPEN_MPI) && defined(OMPI_MAJOR_VERSION) && (OMPI_MAJOR_VERSION >= 5)
/* Open MPI's UCX OSC component implements each request-based RMA operation
 * with a nonblocking UCX worker flush.  UCX aborts when the 255th unfinished
 * flush overflows its eight-bit endpoint reference count.  Bound operations
 * process-wide because the affected worker is shared by handles and windows. */
#define ARMCII_OMPI_REQUEST_RMA_LIMIT 128
static unsigned int ompi_request_rma_issued = 0;
#endif

static void gmr_request_rma_begin(void)
{
#if defined(OPEN_MPI) && defined(OMPI_MAJOR_VERSION) && (OMPI_MAJOR_VERSION >= 5)
#ifdef HAVE_PTHREADS
  if (ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE) {
    int ptrc = pthread_mutex_lock(&gmr_list_mutex);
    ARMCII_Assert(ptrc == 0);
  }
#endif

  if (ompi_request_rma_issued >= ARMCII_OMPI_REQUEST_RMA_LIMIT) {
    gmr_t *mreg;
    GMR_FOREACH(mreg) {
      MPI_Win_flush_local_all(mreg->window);
    }
    ompi_request_rma_issued = 0;
  }
#endif
}

static void gmr_request_rma_end(void)
{
#if defined(OPEN_MPI) && defined(OMPI_MAJOR_VERSION) && (OMPI_MAJOR_VERSION >= 5)
  ++ompi_request_rma_issued;

#ifdef HAVE_PTHREADS
  if (ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE) {
    int ptrc = pthread_mutex_unlock(&gmr_list_mutex);
    ARMCII_Assert(ptrc == 0);
  }
#endif
#endif
}

#endif

/** Create a distributed shared memory region. Collective on ARMCI group.
  *
  * @param[in]  local_size Size of the local slice of the memory region.
  * @param[out] base_ptrs  Array of base pointers for each process in group.
  * @param[in]  group      Group on which to perform allocation.
  * @return                Pointer to the memory region object.
  */
gmr_t *gmr_create(gmr_size_t local_size, void **base_ptrs, ARMCI_Group *group) {
  int           i;
  int           alloc_me, alloc_nproc;
  int           world_me, world_nproc;
  MPI_Group     world_group, alloc_group;
  gmr_t        *mreg;
  gmr_slice_t  *alloc_slices, gmr_slice;

  ARMCII_Assert(local_size >= 0);
  ARMCII_Assert(group != NULL);

  MPI_Comm_rank(group->comm, &alloc_me);
  MPI_Comm_size(group->comm, &alloc_nproc);

  /* determine if the GMR construction is pointless and exit early */
  /* use max_local_size later for info hints.                      */
  gmr_size_t max_local_size;
  {
    /* if gmr_size_t changes from long, this needs to change... */
    MPI_Allreduce(&local_size, &max_local_size, 1, GMR_MPI_SIZE_T, MPI_MAX, group->comm);

    if (max_local_size==0) {
      for (i = 0; i < alloc_nproc; i++) {
        base_ptrs[i] = NULL;
      }
      return NULL;
    }
  }

  MPI_Comm_rank(ARMCI_GROUP_WORLD.comm, &world_me);
  MPI_Comm_size(ARMCI_GROUP_WORLD.comm, &world_nproc);

  mreg = malloc(sizeof(gmr_t));
  ARMCII_Assert(mreg != NULL);

  mreg->slices = malloc(sizeof(gmr_slice_t)*world_nproc);
  ARMCII_Assert(mreg->slices != NULL);
  alloc_slices = malloc(sizeof(gmr_slice_t)*alloc_nproc);
  ARMCII_Assert(alloc_slices != NULL);

  mreg->group          = *group; /* NOTE: I think it is invalid in GA/ARMCI to
                                    free a group before its allocations.  If
                                    this is not the case, then assignment here
                                    is incorrect and this should really
                                    duplicated the group (communicator). */

  mreg->nslices        = world_nproc;
#ifdef ARMCII_GMR_LOOKUP_LIST
  mreg->prev           = NULL;
  mreg->next           = NULL;
#endif
  mreg->unified        = false;

  /* Allocate my slice of the GMR */
  alloc_slices[alloc_me].size = local_size;

  MPI_Info win_info = MPI_INFO_NULL;
  MPI_Info_create(&win_info);

  /* may be used by both MPI_Alloc_mem and MPI_Win_allocate */
  if (ARMCII_GLOBAL_STATE.use_alloc_shm) {
      MPI_Info_set(win_info, "alloc_shm", "true");
  } else {
      MPI_Info_set(win_info, "alloc_shm", "false");
  }

  /* MPICH info options:
   * which_accumulate_ops (OFI only)
   * optimized_mr (OFI only)
   * perf_preference (unused)
   **/

  /* tell MPICH that the disp_unit is always the same (and always 1) */
  MPI_Info_set(win_info, "same_disp_unit", "true");

  ARMCII_Set_accumulate_granularity(win_info, (MPI_Aint) local_size);

  /* tell MPICH that we do not need a contiguous shared memory domain */
  MPI_Info_set(win_info, "alloc_shared_noncontig", "false");

  /* tell MPICH when we are not going to use datatypes */
  if ((ARMCII_GLOBAL_STATE.iov_method == ARMCII_IOV_CONSRV ||
       ARMCII_GLOBAL_STATE.iov_method == ARMCII_IOV_BATCHED) &&
      (ARMCII_GLOBAL_STATE.strided_method == ARMCII_STRIDED_IOV)) {
      MPI_Info_set(win_info, "accumulate_noncontig_dtype", "false");
  }

  /* tell MPICH that nobody is going to send more than the size of the window */
  {
      if (max_local_size > 2147483647) max_local_size = -1;
      char max_local_size_string[16] = {0};
      snprintf(max_local_size_string,sizeof(max_local_size_string)-1,"%ld",max_local_size);
      MPI_Info_set(win_info, "accumulate_max_bytes", max_local_size_string);
  }

  /* tell MPICH to not use shm accumulate, which might work around some bugs
   * in that code path with less of a penalty than disabling shm altogether. */
  if (ARMCII_GLOBAL_STATE.disable_shm_accumulate) {
      MPI_Info_set(win_info, "disable_shm_accumulate", "true");
  }

  /* tell MPI that only one type of access will happen concurrently during accumulate.
     this violates the ARMCI "spec" but is empirically true in applications, e.g. NWChem.
     for example, NXTVAL/GA_Read_inc/ARMCI_Rmw is *always* a fetch-and-add of 1 within
     an epoch.  all other accesses are collective and set the counter to zero.
     all GA_Acc operations are MPI_SUM and no apps rely on location consistency.
     note that location consistency can also be achieved with ARMCI_NO_FLUSH_LOCAL=1. */
  if (ARMCII_GLOBAL_STATE.use_same_op) {
      MPI_Info_set(win_info, "accumulate_ops", "same_op");
  }

  if (strlen(ARMCII_GLOBAL_STATE.rma_ordering) > 0) {
      MPI_Info_set(win_info, "accumulate_ordering", ARMCII_GLOBAL_STATE.rma_ordering);
  }

  /* give hint to CASPER to avoid extra work for lock permission */
  MPI_Info_set(win_info, "epochs_used", "lockall");

  if (ARMCII_GLOBAL_STATE.use_win_allocate == 0) {

      if (local_size == 0) {
        alloc_slices[alloc_me].base = NULL;
      } else {
        MPI_Alloc_mem(local_size, win_info, &(alloc_slices[alloc_me].base));
        ARMCII_Assert(alloc_slices[alloc_me].base != NULL);
      }
      MPI_Win_create(alloc_slices[alloc_me].base, (MPI_Aint) local_size, 1, win_info, group->comm, &mreg->window);
  }
  else if (ARMCII_GLOBAL_STATE.use_win_allocate == 1) {

      MPI_Win_allocate( (MPI_Aint) local_size, 1, win_info, group->comm, &(alloc_slices[alloc_me].base), &mreg->window);

      if (local_size == 0) {
        /* TODO: Is this necessary?  Is it a good idea anymore? */
        alloc_slices[alloc_me].base = NULL;
      } else {
        ARMCII_Assert(alloc_slices[alloc_me].base != NULL);
      }
  }
#ifdef HAVE_MEMKIND_H
  else if (ARMCII_GLOBAL_STATE.use_win_allocate == ARMCII_MEMKIND_WINDOW_TYPE) {

      if (local_size == 0) {
        alloc_slices[alloc_me].base = NULL;
      } else {
        ARMCII_Assert(ARMCII_GLOBAL_STATE.memkind_handle != NULL);
        alloc_slices[alloc_me].base = memkind_malloc(ARMCII_GLOBAL_STATE.memkind_handle, local_size);
        if (alloc_slices[alloc_me].base == NULL) {
            ARMCII_Error("MEMKIND failed to allocate memory! (errno=%d)\n", errno);
        }
      }
      MPI_Win_create(alloc_slices[alloc_me].base, (MPI_Aint) local_size, 1, win_info, group->comm, &mreg->window);
  }
#endif
  else {
      ARMCII_Error("invalid window type!\n");
  }

  MPI_Info_free(&win_info);

  /* Debugging: Zero out shared memory if enabled */
  if (ARMCII_GLOBAL_STATE.debug_alloc && local_size > 0) {
    ARMCII_Bzero(alloc_slices[alloc_me].base, local_size);
  }

  /* All-to-all on <base, size> to build up slices vector */
  gmr_slice = alloc_slices[alloc_me];
  MPI_Allgather(  &gmr_slice, sizeof(gmr_slice_t), MPI_BYTE,
                 alloc_slices, sizeof(gmr_slice_t), MPI_BYTE, group->comm);

  /* Populate the base pointers array */
  for (i = 0; i < alloc_nproc; i++)
    base_ptrs[i] = alloc_slices[i].base;

  /* We have to do lookup on global ranks, so shovel the contents of
     alloc_slices into the mreg->slices array which is indexed by global rank. */
  memset(mreg->slices, 0, sizeof(gmr_slice_t)*world_nproc);

  MPI_Comm_group(ARMCI_GROUP_WORLD.comm, &world_group);
  MPI_Comm_group(group->comm, &alloc_group);

  for (i = 0; i < alloc_nproc; i++) {
    int world_rank;
    MPI_Group_translate_ranks(alloc_group, 1, &i, world_group, &world_rank);
    mreg->slices[world_rank] = alloc_slices[i];
  }

  free(alloc_slices);
  MPI_Group_free(&world_group);
  MPI_Group_free(&alloc_group);

  MPI_Win_lock_all((ARMCII_GLOBAL_STATE.rma_nocheck) ? MPI_MODE_NOCHECK : 0,
                   mreg->window);

  {
    const int unified = ARMCII_Is_win_unified(mreg->window);
    const int print = ARMCII_GLOBAL_STATE.verbose;
    if (unified == 1) {
        mreg->unified = true;
        if (print > 1) printf("MPI_WIN_MODEL = MPI_WIN_UNIFIED\n");
    } else if (unified == 0) {
        mreg->unified = false;
        if (print > 1) printf("MPI_WIN_MODEL = MPI_WIN_SEPARATE\n");
    } else {
        mreg->unified = false;
        if (print > 1) printf("MPI_WIN_MODEL not available\n");
    }
#if 1
    /* we will likely disable this later once separate model fixes are validated */
    if (!(mreg->unified) && (ARMCII_GLOBAL_STATE.shr_buf_method == ARMCII_SHR_BUF_NOGUARD) ) {
      if (world_me==0) {
        printf("Please re-run with ARMCI_SHR_BUF_METHOD=COPY\n");
      }
      /* ARMCI_Error("MPI_WIN_SEPARATE with NOGUARD", 1); */
    }
#endif
  }

#ifdef HAVE_PTHREADS
  if (ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE) {
    int ptrc = pthread_mutex_lock(&gmr_list_mutex);
    ARMCII_Assert(ptrc == 0);
  }
#endif

  /* Optional (ARMCI_CHECK_OVERLAP=1): within each target process, the slices
   * of different windows must be disjoint, which gmr_lookup's binary search
   * relies on.  Slices on different processes are in different address spaces
   * and are never compared.  MPI never hands out overlapping memory for live
   * windows, so this should never fire. */
#ifndef ARMCII_GMR_LOOKUP_LIST
  if (ARMCII_GLOBAL_STATE.check_overlap) {
    gmr_t *m;
    GMR_FOREACH(m) {
      const int n = (m->nslices < mreg->nslices) ? m->nslices : mreg->nslices;
      for (int p = 0; p < n; p++) {
        const uintptr_t a = (uintptr_t) m->slices[p].base,    ae = a + (uintptr_t) m->slices[p].size;
        const uintptr_t b = (uintptr_t) mreg->slices[p].base, be = b + (uintptr_t) mreg->slices[p].size;
        if (m->slices[p].size > 0 && mreg->slices[p].size > 0 && a < be && b < ae)
          ARMCII_Error("gmr_create: new window [%p,%p) overlaps an existing window [%p,%p) on process %d\n",
                       (void *) b, (void *) be, (void *) a, (void *) ae, p);
      }
    }
  }
#endif

  /* Append the new region onto the region list */
#ifndef ARMCII_GMR_LOOKUP_LIST
  if (gmr_count == gmr_capacity) {
    const int newcap = (gmr_capacity == 0) ? 64 : 2 * gmr_capacity;
    gmr_t **tmp = realloc(gmr_all, sizeof(gmr_t *) * (size_t) newcap);
    if (tmp == NULL) ARMCII_Error("gmr_create: out of memory growing the window array\n");
    gmr_all = tmp;
    gmr_capacity = newcap;
  }
  gmr_all[gmr_count++] = mreg;
#else
  if (gmr_list == NULL) {
    gmr_list = mreg;

  } else {
    gmr_t *parent = gmr_list;

    while (parent->next != NULL)
      parent = parent->next;

    parent->next = mreg;
    mreg->prev   = parent;
  }
#endif

  /* The set of windows changed: invalidate the address lookup index. */
  gmr_index_invalidate();

#ifdef HAVE_PTHREADS
  if (ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE) {
    int ptrc = pthread_mutex_unlock(&gmr_list_mutex);
    ARMCII_Assert(ptrc == 0);
  }
#endif

  return mreg;
}


/** Destroy/free a shared memory region.
  *
  * @param[in] ptr   Pointer within range of the segment (e.g. base pointer).
  * @param[in] group Group on which to perform the free.
  */
void gmr_destroy(gmr_t *mreg, ARMCI_Group *group) {
  int   search_proc_in, search_proc_out, search_proc_out_grp;
  void *search_base = NULL;
  int   alloc_me, alloc_nproc;
  int   world_me, world_nproc;

  MPI_Comm_rank(group->comm, &alloc_me);
  MPI_Comm_size(group->comm, &alloc_nproc);
  MPI_Comm_rank(ARMCI_GROUP_WORLD.comm, &world_me);
  MPI_Comm_size(ARMCI_GROUP_WORLD.comm, &world_nproc);

  /* All-to-all exchange of a <base address, proc> pair.  This is so that we
   * can support passing NULL into ARMCI_Free() which is permitted when a
   * process allocates 0 bytes.  Unfortunately, in this case we still need to
   * identify the mem region and free it.
   */

  if (mreg == NULL)
    search_proc_in = -1;
  else {
    search_proc_in = world_me;
    search_base    = mreg->slices[world_me].base;
  }

  /* Collectively decide on who will provide the base address */
  MPI_Allreduce(&search_proc_in, &search_proc_out, 1, MPI_INT, MPI_MAX, group->comm);

  /* Everyone passed NULL.  Nothing to free. */
  if (search_proc_out < 0)
    return;

  /* Translate world rank to group rank */
  search_proc_out_grp = ARMCII_Translate_absolute_to_group(group, search_proc_out);

  /* Broadcast the base address */
  MPI_Bcast(&search_base, sizeof(void*), MPI_BYTE, search_proc_out_grp, group->comm);

  /* If we were passed NULL, look up the mem region using the <base, proc> pair */
  if (mreg == NULL)
    mreg = gmr_lookup(search_base, search_proc_out);

  /* If it's still not found, the user may have passed the wrong group */
  ARMCII_Assert_msg(mreg != NULL, "Could not locate the desired allocation");

#ifdef HAVE_PTHREADS
  if (ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE) {
    int ptrc = pthread_mutex_lock(&gmr_list_mutex);
    ARMCII_Assert(ptrc == 0);
  }
#endif

  /* Remove from the list of mem regions */
#ifndef ARMCII_GMR_LOOKUP_LIST
  {
    int i = 0;
    while (i < gmr_count && gmr_all[i] != mreg) i++;
    ARMCII_Assert(i < gmr_count);
    /* Keep creation order. */
    for (; i + 1 < gmr_count; i++) gmr_all[i] = gmr_all[i+1];
    gmr_count--;
  }
#else
  if (mreg->prev == NULL) {
    ARMCII_Assert(gmr_list == mreg);
    gmr_list = mreg->next;

    if (mreg->next != NULL)
      mreg->next->prev = NULL;

  } else {
    mreg->prev->next = mreg->next;
    if (mreg->next != NULL)
      mreg->next->prev = mreg->prev;
  }
#endif

  /* The set of windows changed: invalidate the address lookup index. */
  gmr_index_invalidate();

#ifdef HAVE_PTHREADS
  if (ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE) {
    int ptrc = pthread_mutex_unlock(&gmr_list_mutex);
    ARMCII_Assert(ptrc == 0);
  }
#endif

  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");
  MPI_Win_unlock_all(mreg->window);

  /* Destroy the window and free all buffers */
  MPI_Win_free(&mreg->window);

  if (ARMCII_GLOBAL_STATE.use_win_allocate == 0) {
    if (mreg->slices[world_me].base != NULL) {
      MPI_Free_mem(mreg->slices[world_me].base);
    }
  }
#ifdef HAVE_MEMKIND_H
  else if (ARMCII_GLOBAL_STATE.use_win_allocate == ARMCII_MEMKIND_WINDOW_TYPE) {
    if (mreg->slices[world_me].base != NULL) {
      ARMCII_Assert(ARMCII_GLOBAL_STATE.memkind_handle != NULL);
      memkind_free(ARMCII_GLOBAL_STATE.memkind_handle, mreg->slices[world_me].base);
    }
  }
#endif

  free(mreg->slices);
  free(mreg);
}


/** Destroy all memory regions (called by finalize).
  *
  * @return Number of mem regions destroyed.
  */
int gmr_destroy_all(void) {
  int count = 0;

#ifdef ARMCII_GMR_LOOKUP_LIST
  while (gmr_list != NULL) {
    gmr_destroy(gmr_list, &gmr_list->group);
    count++;
  }
#else
  while (gmr_count > 0) {
    gmr_destroy(gmr_all[0], &gmr_all[0]->group);
    count++;
  }
  free(gmr_all);
  gmr_all = NULL;
  gmr_capacity = 0;
#endif

  gmr_index_free();

  return count;
}

/*****************************************************************************
 * Address -> window lookup
 *
 * gmr_lookup(ptr, proc) finds the window whose slice on process `proc`
 * contains the address `ptr`.  It is on the critical path of every ARMCI
 * operation (and is called for private source/destination buffers too, which
 * usually miss), so it must be cheap even when the caches are cold.
 *
 * The windows of a given process are allocated by MPI_Win_allocate,
 * MPI_Alloc_mem or memkind, which never return overlapping live memory, so
 * the non-empty slices on one process form a set of disjoint intervals.  The
 * intervals differ per target process (each process has its own address
 * space), so there is one index per target process, built lazily the first
 * time that process is looked up and rebuilt after any window is created or
 * destroyed.  Creation and destruction are collective and expensive, so
 * invalidating there costs nothing measurable.
 *
 * Each per-process index is a set of dense, contiguous arrays sorted by base
 * address:
 *
 *   lo[i], hi[i]  half-open interval [lo, hi) of the i-th window
 *   mreg[i]       the window
 *
 * plus the envelope [env_lo, env_hi) of all of them.  A lookup is
 *   1. an O(1) envelope check, which rejects most private buffers;
 *   2. a binary search for the last interval with lo <= ptr, and a check that
 *      ptr < hi for that single candidate.
 *
 * This is only valid for disjoint intervals.  Disjointness is not checked
 * while looking up; set ARMCI_CHECK_OVERLAP=1 to have gmr_create check it.
 * The index aborts if it cannot allocate memory.
 *
 * Exactly one lookup method is compiled in.  The default is the sorted index.
 * Define ARMCII_GMR_LOOKUP_LIST to get the original linked-list walk instead
 * (no index code, no generation counter, no overlap guard).
 *
 * TODO (not implemented): a tiny "recency" cache in front of the binary
 * search.  Applications touch the few most recently allocated windows most
 * often, so remembering the last handful of hits, e.g. as an array of
 * { proc, lo, hi, gmr_t * } that fits in one or two cache lines, would make a
 * hot hit one cache line instead of a binary search.  It must NOT be a shared
 * mutable array under MPI_THREAD_MULTIPLE (entries are larger than one atomic
 * word, so readers could see a torn entry and return the wrong window).  Make
 * it thread-local and tag it with gmr_generation so that every entry is
 * discarded after any window is created or destroyed.
 *****************************************************************************/

#ifdef HAVE_PTHREADS
static int gmr_lookup_locking(void)
{
  return ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE;
}
#endif

#ifdef ARMCII_GMR_LOOKUP_LIST

/** Lookup a shared memory region using an address and process id
  * (original implementation: walk the window list, first match wins).
  *
  * @param[in] ptr  Pointer within range of the segment (e.g. base pointer).
  * @param[in] proc Process on which the data lives.
  * @return         Pointer to the mem region object.
  */
gmr_t *gmr_lookup(void *ptr, int proc)
{
  gmr_t *mreg;

  /* Another thread may be creating or destroying a window (which edits the
   * list and frees the window), so hold the list lock while walking it.  The
   * list mutex is never held when gmr_lookup is called. */
#ifdef HAVE_PTHREADS
  if (gmr_lookup_locking()) pthread_mutex_lock(&gmr_list_mutex);
#endif

  mreg = gmr_list;

  while (mreg != NULL) {
    ARMCII_Assert(proc < mreg->nslices);

    if (proc < mreg->nslices) {
      const uint8_t   *base = mreg->slices[proc].base;
      const gmr_size_t size = mreg->slices[proc].size;

      if ((uint8_t*) ptr >= base && (uint8_t*) ptr < base + size)
        break;
    }

    mreg = mreg->next;
  }

#ifdef HAVE_PTHREADS
  if (gmr_lookup_locking()) pthread_mutex_unlock(&gmr_list_mutex);
#endif

  return mreg;
}

#else /* sorted per-process index */

typedef struct {
  uintptr_t lo;
  uintptr_t hi;
  gmr_t    *mreg;
} gmr_interval_t;

typedef struct {
  unsigned long gen;      /* gmr_generation this index was built for (0 = never) */
  int           n;        /* number of non-empty windows on this process       */
  uintptr_t     env_lo;   /* envelope of all intervals: [env_lo, env_hi)       */
  uintptr_t     env_hi;
  uintptr_t    *lo;
  uintptr_t    *hi;
  gmr_t       **mreg;
} gmr_index_t;

/* One index per target process, indexed by world rank; allocated lazily. */
static gmr_index_t **gmr_index_table = NULL;
static int           gmr_index_table_size = 0;

/* Incremented whenever the set of windows changes (always starts above 0). */
static unsigned long gmr_generation = 1;

#if defined(__GNUC__) || defined(__clang__)
#  define GMR_GEN_LOAD()   __atomic_load_n(&gmr_generation, __ATOMIC_ACQUIRE)
#  define GMR_GEN_BUMP()   ((void) __atomic_add_fetch(&gmr_generation, 1, __ATOMIC_RELEASE))
#else
#  define GMR_GEN_LOAD()   (gmr_generation)
#  define GMR_GEN_BUMP()   (++gmr_generation)
#endif

#ifdef HAVE_PTHREADS
/* Protects gmr_index_table and everything it points to.  It is separate from
 * gmr_list_mutex, which can be held across MPI calls in the request-based RMA
 * path.  Lock order: gmr_index_mutex, then gmr_list_mutex. */
static pthread_mutex_t gmr_index_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif

static void gmr_index_invalidate(void)
{
  GMR_GEN_BUMP();
}

static void gmr_index_release(gmr_index_t *idx)
{
  if (idx != NULL) {
    free(idx->lo);
    free(idx->hi);
    free(idx->mreg);
    free(idx);
  }
}

/* Free every per-process index (finalize).  A later lookup rebuilds lazily. */
static void gmr_index_free(void)
{
#ifdef HAVE_PTHREADS
  if (gmr_lookup_locking()) pthread_mutex_lock(&gmr_index_mutex);
#endif
  for (int i = 0; i < gmr_index_table_size; i++) {
    gmr_index_release(gmr_index_table[i]);
  }
  free(gmr_index_table);
  gmr_index_table = NULL;
  gmr_index_table_size = 0;
#ifdef HAVE_PTHREADS
  if (gmr_lookup_locking()) pthread_mutex_unlock(&gmr_index_mutex);
#endif
}

static int gmr_interval_cmp(const void *a, const void *b)
{
  const uintptr_t x = ((const gmr_interval_t *) a)->lo;
  const uintptr_t y = ((const gmr_interval_t *) b)->lo;
  return (x > y) - (x < y);
}


/** (Re)build the index of process `proc`.  Caller holds gmr_index_mutex if
  * threads require it.  Aborts if memory runs out.
  */
static void gmr_index_build(gmr_index_t *idx, int proc)
{
  gmr_interval_t *tmp = NULL;
  int count = 0;

#ifdef HAVE_PTHREADS
  if (gmr_lookup_locking()) pthread_mutex_lock(&gmr_list_mutex);
#endif

  idx->gen = GMR_GEN_LOAD();

  free(idx->lo);   idx->lo   = NULL;
  free(idx->hi);   idx->hi   = NULL;
  free(idx->mreg); idx->mreg = NULL;
  idx->n       = 0;
  idx->env_lo  = 0;
  idx->env_hi  = 0;

  gmr_t *m;
  GMR_FOREACH(m) {
    if (proc < m->nslices && m->slices[proc].size > 0) count++;
  }

  if (count > 0) {
    tmp = malloc(sizeof(gmr_interval_t) * (size_t) count);
    if (tmp == NULL) {
      ARMCII_Error("gmr_lookup: out of memory building the window index\n");
    } else {
      int k = 0;
      GMR_FOREACH(m) {
        if (k >= count) break;
        if (proc < m->nslices && m->slices[proc].size > 0) {
          const uintptr_t lo = (uintptr_t) m->slices[proc].base;
          const uintptr_t hi = lo + (uintptr_t) m->slices[proc].size;
          if (hi < lo) ARMCII_Error("gmr_lookup: window address range wraps around\n");
          tmp[k].lo   = lo;
          tmp[k].hi   = hi;
          tmp[k].mreg = m;
          k++;
        }
      }
    }
  }

#ifdef HAVE_PTHREADS
  if (gmr_lookup_locking()) pthread_mutex_unlock(&gmr_list_mutex);
#endif

  if (tmp != NULL) {
    qsort(tmp, (size_t) count, sizeof(gmr_interval_t), gmr_interval_cmp);

    {
      idx->lo   = malloc(sizeof(uintptr_t) * (size_t) count);
      idx->hi   = malloc(sizeof(uintptr_t) * (size_t) count);
      idx->mreg = malloc(sizeof(gmr_t *)   * (size_t) count);
      if (idx->lo == NULL || idx->hi == NULL || idx->mreg == NULL) {
        ARMCII_Error("gmr_lookup: out of memory building the window index\n");
      } else {
        for (int i = 0; i < count; i++) {
          idx->lo[i]   = tmp[i].lo;
          idx->hi[i]   = tmp[i].hi;
          idx->mreg[i] = tmp[i].mreg;
        }
        idx->n      = count;
        idx->env_lo = tmp[0].lo;
        idx->env_hi = tmp[count-1].hi;
      }
    }
  }

  free(tmp);
}

/** Index-based lookup.  Caller holds gmr_index_mutex if threads require it. */
static gmr_t *gmr_lookup_indexed(void *ptr, int proc)
{
  const int nproc = ARMCI_GROUP_WORLD.size;

  ARMCII_Assert(proc < nproc);

  /* Same result as the list walk for an out-of-range process: nothing. */
  if (proc < 0 || proc >= nproc) return NULL;

  if (gmr_index_table_size != nproc) {
    for (int i = 0; i < gmr_index_table_size; i++) gmr_index_release(gmr_index_table[i]);
    free(gmr_index_table);
    gmr_index_table = calloc((size_t) nproc, sizeof(gmr_index_t *));
    if (gmr_index_table == NULL) {
      gmr_index_table_size = 0;
      ARMCII_Error("gmr_lookup: out of memory allocating the window index\n");
    }
    gmr_index_table_size = nproc;
  }

  gmr_index_t *idx = gmr_index_table[proc];
  if (idx == NULL) {
    idx = calloc(1, sizeof(gmr_index_t));
    if (idx == NULL) ARMCII_Error("gmr_lookup: out of memory allocating the window index\n");
    gmr_index_table[proc] = idx;
  }

  if (idx->gen != GMR_GEN_LOAD()) {
    gmr_index_build(idx, proc);
  }

  const uintptr_t p = (uintptr_t) ptr;

  /* 1. Envelope: most private (non-window) buffers are rejected here. */
  if (idx->n == 0 || p < idx->env_lo || p >= idx->env_hi) return NULL;

  /* (A recency cache would be checked here; see the TODO above.) */

  /* 2. Binary search for the number of windows with lo <= p. */
  int first = 0, last = idx->n;
  while (first < last) {
    const int mid = first + (last - first) / 2;
    if (idx->lo[mid] <= p) first = mid + 1;
    else                   last  = mid;
  }
  if (first == 0) return NULL;

  /* The windows are disjoint, so the only candidate is the last one that
   * starts at or before p. */
  return (p < idx->hi[first-1]) ? idx->mreg[first-1] : NULL;
}

/** Lookup a shared memory region using an address and process id.
  *
  * @param[in] ptr  Pointer within range of the segment (e.g. base pointer).
  * @param[in] proc Process on which the data lives.
  * @return         Pointer to the mem region object.
  */
gmr_t *gmr_lookup(void *ptr, int proc) {
  gmr_t *mreg;

#ifdef HAVE_PTHREADS
  const int locking = gmr_lookup_locking();
  if (locking) pthread_mutex_lock(&gmr_index_mutex);
#endif

  mreg = gmr_lookup_indexed(ptr, proc);

#ifdef HAVE_PTHREADS
  if (locking) pthread_mutex_unlock(&gmr_index_mutex);
#endif

  return mreg;
}

#endif /* ARMCII_GMR_LOOKUP_LIST */

/** One-sided put operation.  Source buffer must be private.
  *
  * @param[in] mreg   Memory region
  * @param[in] src    Source address (local)
  * @param[in] dst    Destination address (remote)
  * @param[in] size   Number of bytes to transfer
  * @param[in] proc   Absolute process id of target process
  * @return           0 on success, non-zero on failure
  */
int gmr_put(gmr_t *mreg, void *src, void *dst, int size, int proc, armci_hdl_t * handle)
{
  ARMCII_Assert_msg(src != NULL, "Invalid local address");
  return gmr_put_typed(mreg, src, size, MPI_BYTE, dst, size, MPI_BYTE, proc, handle);
}


/** One-sided put operation with type arguments.  Source buffer must be private.
  *
  * @param[in] mreg      Memory region
  * @param[in] src       Address of source data
  * @param[in] src_count Number of elements of the given type at the source
  * @param[in] src_type  MPI datatype of the source elements
  * @param[in] dst       Address of destination buffer
  * @param[in] dst_count Number of elements of the given type at the destination
  * @param[in] src_type  MPI datatype of the destination elements
  * @param[in] size      Number of bytes to transfer
  * @param[in] proc      Absolute process id of target process
  * @return              0 on success, non-zero on failure
  */
int gmr_put_typed(gmr_t *mreg, void *src, int src_count, MPI_Datatype src_type,
                  void *dst, int dst_count, MPI_Datatype dst_type,
                  int proc, armci_hdl_t * handle)
{
  int        grp_proc;
  gmr_size_t disp;
  MPI_Aint lb, extent;

  grp_proc = ARMCII_Translate_absolute_to_group(&mreg->group, proc);
  ARMCII_Assert(grp_proc >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  // Calculate displacement from beginning of the window
  if (dst == MPI_BOTTOM) {
    disp = 0;
  } else {
    disp = (gmr_size_t) ((uint8_t*)dst - (uint8_t*)mreg->slices[proc].base);
  }

  // Perform checks
  MPI_Type_get_true_extent(dst_type, &lb, &extent);
  ARMCII_Assert_msg(disp >= 0 && disp < mreg->slices[proc].size, "Invalid remote address");
  ARMCII_Assert_msg(disp + dst_count*extent <= mreg->slices[proc].size, "Transfer is out of range");

#ifdef USE_RMA_REQUESTS

  if (handle!=NULL) {

    MPI_Request req = MPI_REQUEST_NULL;

    gmr_request_rma_begin();
 
    if (ARMCII_GLOBAL_STATE.rma_atomicity) {
        MPI_Raccumulate(src, src_count, src_type, grp_proc,
                        (MPI_Aint) disp, dst_count, dst_type,
                        MPI_REPLACE, mreg->window, &req);
    } else {
        MPI_Rput(src, src_count, src_type, grp_proc,
                 (MPI_Aint) disp, dst_count, dst_type,
                 mreg->window, &req);
    }

    gmr_request_rma_end();
 
    gmr_handle_add_request(handle, req);

    return 0;

  }

#endif

  if (ARMCII_GLOBAL_STATE.rma_atomicity) {
      MPI_Accumulate(src, src_count, src_type, grp_proc,
                     (MPI_Aint) disp, dst_count, dst_type,
                     MPI_REPLACE, mreg->window);
  } else {
      MPI_Put(src, src_count, src_type, grp_proc,
              (MPI_Aint) disp, dst_count, dst_type, mreg->window);
  }

#ifndef USE_RMA_REQUESTS

  if (handle!=NULL) {
      /* Regular (not aggregate) handles merely store the target for future flushing. */
      handle->target = grp_proc;
  }

#endif

  return 0;
}


/** One-sided get operation.  Destination buffer must be private.
  *
  * @param[in] mreg   Memory region
  * @param[in] src    Source address (remote)
  * @param[in] dst    Destination address (local)
  * @param[in] size   Number of bytes to transfer
  * @param[in] proc   Absolute process id of target process
  * @return           0 on success, non-zero on failure
  */
int gmr_get(gmr_t *mreg, void *src, void *dst, int size, int proc, armci_hdl_t * handle)
{
  ARMCII_Assert_msg(dst != NULL, "Invalid local address");
  return gmr_get_typed(mreg, src, size, MPI_BYTE, dst, size, MPI_BYTE, proc, handle);
}


/** One-sided get operation with type arguments.  Destination buffer must be private.
  *
  * @param[in] mreg      Memory region
  * @param[in] src       Address of source data
  * @param[in] src_count Number of elements of the given type at the source
  * @param[in] src_type  MPI datatype of the source elements
  * @param[in] dst       Address of destination buffer
  * @param[in] dst_count Number of elements of the given type at the destination
  * @param[in] src_type  MPI datatype of the destination elements
  * @param[in] size      Number of bytes to transfer
  * @param[in] proc      Absolute process id of target process
  * @return              0 on success, non-zero on failure
  */
int gmr_get_typed(gmr_t *mreg, void *src, int src_count, MPI_Datatype src_type,
                  void *dst, int dst_count, MPI_Datatype dst_type,
                  int proc, armci_hdl_t * handle)
{
  int        grp_proc;
  gmr_size_t disp;
  MPI_Aint lb, extent;

  grp_proc = ARMCII_Translate_absolute_to_group(&mreg->group, proc);
  ARMCII_Assert(grp_proc >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  // Calculate displacement from beginning of the window
  if (src == MPI_BOTTOM) {
    disp = 0;
  } else {
    disp = (gmr_size_t) ((uint8_t*)src - (uint8_t*)mreg->slices[proc].base);
  }

  // Perform checks
  MPI_Type_get_true_extent(src_type, &lb, &extent);
  ARMCII_Assert_msg(disp >= 0 && disp < mreg->slices[proc].size, "Invalid remote address");
  ARMCII_Assert_msg(disp + src_count*extent <= mreg->slices[proc].size, "Transfer is out of range");

#ifdef USE_RMA_REQUESTS

  if (handle!=NULL) {

    MPI_Request req = MPI_REQUEST_NULL;

    gmr_request_rma_begin();
 
    if (ARMCII_GLOBAL_STATE.rma_atomicity) {
        // Using the source type instead of MPI_BYTE works around an MPICH bug that appears with
        // Intel MPI 2021.10 and Cray MPI 8.1.29
        MPI_Rget_accumulate(NULL, 0, src_type /* MPI_BYTE */,
                            dst, dst_count, dst_type, grp_proc,
                            (MPI_Aint) disp, src_count, src_type,
                            MPI_NO_OP, mreg->window, &req);
    } else {
        MPI_Rget(dst, dst_count, dst_type, grp_proc,
                 (MPI_Aint) disp, src_count, src_type,
                 mreg->window, &req);
    }

    gmr_request_rma_end();
 
    gmr_handle_add_request(handle, req);

    return 0;
  }

#endif

  if (ARMCII_GLOBAL_STATE.rma_atomicity) {
      MPI_Get_accumulate(NULL, 0, MPI_BYTE, dst, dst_count, dst_type, grp_proc,
                         (MPI_Aint) disp, src_count, src_type, MPI_NO_OP, mreg->window);
  } else {
      MPI_Get(dst, dst_count, dst_type, grp_proc,
              (MPI_Aint) disp, src_count, src_type, mreg->window);
  }

#ifndef USE_RMA_REQUESTS

  if (handle!=NULL) {
      /* Regular (not aggregate) handles merely store the target for future flushing. */
      handle->target = grp_proc;
  }

#endif

  return 0;
}


/** One-sided accumulate operation.  Source buffer must be private.
  *
  * @param[in] mreg     Memory region
  * @param[in] src      Source address (local)
  * @param[in] dst      Destination address (remote)
  * @param[in] type     MPI type of the given buffers
  * @param[in] count    Number of elements of the given type to transfer
  * @param[in] proc     Absolute process id of the target
  * @return             0 on success, non-zero on failure
  */
int gmr_accumulate(gmr_t *mreg, void *src, void *dst, int count, MPI_Datatype type,
                   int proc, armci_hdl_t * handle)
{
  ARMCII_Assert_msg(src != NULL, "Invalid local address");
  return gmr_accumulate_typed(mreg, src, count, type, dst, count, type, proc, handle);
}


/** One-sided accumulate operation with typed arguments.  Source buffer must be private.
  *
  * @param[in] mreg      Memory region
  * @param[in] src       Address of source data
  * @param[in] src_count Number of elements of the given type at the source
  * @param[in] src_type  MPI datatype of the source elements
  * @param[in] dst       Address of destination buffer
  * @param[in] dst_count Number of elements of the given type at the destination
  * @param[in] dst_type  MPI datatype of the destination elements
  * @param[in] size      Number of bytes to transfer
  * @param[in] proc      Absolute process id of target process
  * @return              0 on success, non-zero on failure
  */
int gmr_accumulate_typed(gmr_t *mreg, void *src, int src_count, MPI_Datatype src_type,
                         void *dst, int dst_count, MPI_Datatype dst_type,
                         int proc, armci_hdl_t * handle)
{
  int        grp_proc;
  gmr_size_t disp;
  MPI_Aint lb, extent;

  grp_proc = ARMCII_Translate_absolute_to_group(&mreg->group, proc);
  ARMCII_Assert(grp_proc >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  // Calculate displacement from beginning of the window
  if (dst == MPI_BOTTOM) {
    disp = 0;
  } else {
    disp = (gmr_size_t) ((uint8_t*)dst - (uint8_t*)mreg->slices[proc].base);
  }

  // Perform checks
  MPI_Type_get_true_extent(dst_type, &lb, &extent);
  ARMCII_Assert_msg(disp >= 0 && disp < mreg->slices[proc].size, "Invalid remote address");
  ARMCII_Assert_msg(disp + dst_count*extent <= mreg->slices[proc].size, "Transfer is out of range");

#ifdef USE_RMA_REQUESTS

  if (handle!=NULL) {

    MPI_Request req = MPI_REQUEST_NULL;

    gmr_request_rma_begin();
 
    MPI_Raccumulate(src, src_count, src_type, grp_proc,
                    (MPI_Aint) disp, dst_count, dst_type,
                    MPI_SUM, mreg->window, &req);

    gmr_request_rma_end();
 
    gmr_handle_add_request(handle, req);

    return 0;

  }

#endif

  MPI_Accumulate(src, src_count, src_type, grp_proc, (MPI_Aint) disp, dst_count, dst_type, MPI_SUM, mreg->window);

#ifndef USE_RMA_REQUESTS

  if (handle!=NULL) {
      /* Regular (not aggregate) handles merely store the target for future flushing. */
      handle->target = grp_proc;
  }

#endif

  return 0;
}

/** One-sided get-accumulate operation.  Source and output buffer must be private.
  *
  * @param[in] mreg     Memory region
  * @param[in] src      Source address (local)
  * @param[in] out      Result address (local)
  * @param[in] dst      Destination address (remote)
  * @param[in] type     MPI type of the given buffers
  * @param[in] count    Number of elements of the given type to transfer
  * @param[in] op       MPI_Op to apply at the destination
  * @param[in] proc     Absolute process id of the target
  * @return             0 on success, non-zero on failure
  */
int gmr_get_accumulate(gmr_t *mreg, void *src, void *out, void *dst, int count,
                       MPI_Datatype type, MPI_Op op, int proc, armci_hdl_t * handle)
{
  ARMCII_Assert_msg(src != NULL && out != NULL, "Invalid local address(es)");
  return gmr_get_accumulate_typed(mreg, src, count, type, out, count, type, dst, count, type, op, proc, handle);
}

/** One-sided get-accumulate operation with typed arguments.  Source and output buffer must be private.
  *
  * @param[in] mreg      Memory region
  * @param[in] src       Address of source data
  * @param[in] src_count Number of elements of the given type at the source
  * @param[in] src_type  MPI datatype of the source elements
  * @param[in] out       Address of output buffer (same process as the source)
  * @param[in] out_count Number of elements of the given type at the ouput
  * @param[in] out_type  MPI datatype of the output elements
  * @param[in] dst       Address of destination buffer
  * @param[in] dst_count Number of elements of the given type at the destination
  * @param[in] dst_type  MPI datatype of the destination elements
  * @param[in] size      Number of bytes to transfer
  * @param[in] op        MPI_Op to apply at the destination
  * @param[in] proc      Absolute process id of target process
  * @return              0 on success, non-zero on failure
  */
int gmr_get_accumulate_typed(gmr_t *mreg, void *src, int src_count, MPI_Datatype src_type,
                             void *out, int out_count, MPI_Datatype out_type,
                             void *dst, int dst_count, MPI_Datatype dst_type,
                             MPI_Op op, int proc, armci_hdl_t * handle)
{
  int        grp_proc;
  gmr_size_t disp;
  MPI_Aint lb, extent;

  grp_proc = ARMCII_Translate_absolute_to_group(&mreg->group, proc);
  ARMCII_Assert(grp_proc >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  // Calculate displacement from beginning of the window
  if (dst == MPI_BOTTOM) {
    disp = 0;
  } else {
    disp = (gmr_size_t) ((uint8_t*)dst - (uint8_t*)mreg->slices[proc].base);
  }

  // Perform checks
  MPI_Type_get_true_extent(dst_type, &lb, &extent);
  ARMCII_Assert_msg(disp >= 0 && disp < mreg->slices[proc].size, "Invalid remote address");
  ARMCII_Assert_msg(disp + dst_count*extent <= mreg->slices[proc].size, "Transfer is out of range");

#ifdef USE_RMA_REQUESTS

  if (handle!=NULL) {

    MPI_Request req = MPI_REQUEST_NULL;

    gmr_request_rma_begin();
 
    MPI_Rget_accumulate(src, src_count, src_type, 
                        out, out_count, out_type,
                        grp_proc, (MPI_Aint) disp, dst_count, dst_type,
                        op, mreg->window, &req);

    gmr_request_rma_end();
 
    gmr_handle_add_request(handle, req);

    return 0;

  }

#endif

  MPI_Get_accumulate(src, src_count, src_type,
                     out, out_count, out_type,
                     grp_proc, (MPI_Aint) disp, dst_count, dst_type,
                     op, mreg->window);

#ifndef USE_RMA_REQUESTS

  if (handle!=NULL) {
      /* Regular (not aggregate) handles merely store the target for future flushing. */
      handle->target = grp_proc;
  }

#endif

  return 0;
}

/** One-sided fetch-and-op.  Source and output buffer must be private.
  *
  * @param[in] mreg      Memory region
  * @param[in] src       Address of source data
  * @param[in] out       Address of output buffer (same process as the source)
  * @param[in] dst       Address of destination buffer
  * @param[in] type      MPI datatype of the source, output and destination elements
  * @param[in] op        MPI_Op to apply at the destination
  * @param[in] proc      Absolute process id of target process
  * @return              0 on success, non-zero on failure
  */
int gmr_fetch_and_op(gmr_t *mreg, void *src, void *out, void *dst,
		MPI_Datatype type, MPI_Op op, int proc)
{
  int        grp_proc;
  gmr_size_t disp;

  grp_proc = ARMCII_Translate_absolute_to_group(&mreg->group, proc);
  ARMCII_Assert(grp_proc >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  /* built-in types only so no chance of seeing MPI_BOTTOM */
  disp = (gmr_size_t) ((uint8_t*)dst - (uint8_t*)mreg->slices[proc].base);

  // Perform checks
  ARMCII_Assert_msg(disp >= 0 && disp < mreg->slices[proc].size, "Invalid remote address");
  ARMCII_Assert_msg(disp <= mreg->slices[proc].size, "Transfer is out of range");

  if (ARMCII_GLOBAL_STATE.use_request_atomics) {

    MPI_Request req;
    MPI_Rget_accumulate(src, 1, type, out, 1, type, grp_proc, (MPI_Aint) disp, 1, type, op, mreg->window, &req);
    MPI_Wait(&req, MPI_STATUS_IGNORE);
    /* Need to force a flush on SWAP (op=REPLACE) to fix spin-lock test case.
     * This is an MPI semantic issue, not an implementation problem,
     * so it should remain in the code indefinitely. */
    if (op == MPI_REPLACE || ARMCII_GLOBAL_STATE.flush_request_atomics) {
      MPI_Win_flush(grp_proc, mreg->window);
    }

  } else {

    MPI_Fetch_and_op(src, out, type, grp_proc, (MPI_Aint) disp, op, mreg->window);
    if (ARMCII_GLOBAL_STATE.end_to_end_flush) {
      MPI_Win_flush(grp_proc, mreg->window);
    } else {
      MPI_Win_flush_local(grp_proc, mreg->window);
    }

  }

  return 0;
}

/** Lock a memory region at all targets so that one-sided operations can be performed.
  *
  * @param[in] mreg     Memory region
  * @return             0 on success, non-zero on failure
  */
int gmr_lockall(gmr_t *mreg) {
  int grp_me   = ARMCII_Translate_absolute_to_group(&mreg->group, ARMCI_GROUP_WORLD.rank);

  ARMCII_Assert(grp_me >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  MPI_Win_lock_all((ARMCII_GLOBAL_STATE.rma_nocheck) ? MPI_MODE_NOCHECK : 0,
                   mreg->window);

  return 0;
}

/** Unlock a memory region at all targets.
  *
  * @param[in] mreg     Memory region
  * @return             0 on success, non-zero on failure
  */
int gmr_unlockall(gmr_t *mreg) {
  int grp_me   = ARMCII_Translate_absolute_to_group(&mreg->group, ARMCI_GROUP_WORLD.rank);

  ARMCII_Assert(grp_me >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  MPI_Win_unlock_all(mreg->window);

  return 0;
}

/** Flush a memory region for local or remote completion.
  *
  * @param[in] mreg         Memory region
  * @param[in] proc         Absolute process id of the target
  * @param[in] local_only   Only flush the operation locally.
  * @return                 0 on success, non-zero on failure
  */
int gmr_flush(gmr_t *mreg, int proc, int local_only) {
  int grp_proc = ARMCII_Translate_absolute_to_group(&mreg->group, proc);
  int grp_me   = ARMCII_Translate_absolute_to_group(&mreg->group, ARMCI_GROUP_WORLD.rank);

  ARMCII_Assert(grp_proc >= 0 && grp_me >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");
  ARMCII_Assert_msg(grp_proc < mreg->group.size, "grp_proc exceeds group size!");

  if (!local_only || ARMCII_GLOBAL_STATE.end_to_end_flush) {
    MPI_Win_flush(grp_proc, mreg->window);
  } else {
    MPI_Win_flush_local(grp_proc, mreg->window);
  }

  return 0;
}

/** Flush a memory region for remote completion to all targets.
  *
  * @param[in] mreg         Memory region
  * @return                 0 on success, non-zero on failure
  */
int gmr_flushall(gmr_t *mreg, int local_only) {
  int grp_me   = ARMCII_Translate_absolute_to_group(&mreg->group, ARMCI_GROUP_WORLD.rank);

  ARMCII_Assert(grp_me >= 0);
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  if (!local_only || ARMCII_GLOBAL_STATE.end_to_end_flush) {
    MPI_Win_flush_all(mreg->window);
  } else {
    MPI_Win_flush_local_all(mreg->window);
  }

  return 0;
}

/** Sync memory region so that public and private windows are the same.
  *
  * @param[in] mreg         Memory region
  * @return                 0 on success, non-zero on failure
  */
int gmr_sync(gmr_t *mreg)
{
  ARMCII_Assert_msg(mreg->window != MPI_WIN_NULL, "A non-null mreg contains a null window.");

  if (!(mreg->unified)) {
      MPI_Win_sync(mreg->window);
  }

  return 0;
}

void gmr_progress(void)
{
    if (ARMCII_GLOBAL_STATE.explicit_nb_progress) {
        int flag;
        MPI_Iprobe(MPI_ANY_SOURCE, MPI_ANY_TAG, ARMCI_GROUP_WORLD.comm, &flag, MPI_STATUS_IGNORE);
    }
    return;
}

void gmr_handle_add_request(armci_hdl_t * handle, MPI_Request req)
{
  if (handle->batch_size < 0) {

    ARMCII_Warning("gmr_handle_add_request passed a bogus (uninitialized) handle.\n");

  } else if (handle->batch_size == 0) {

    if (handle->single_request != MPI_REQUEST_NULL) {
      ARMCII_Warning("gmr_handle_add_request: handle is corrupt (single_request_array is not MPI_REQUEST_NULL).\n");
    }
    if (handle->request_array != NULL) {
      //ARMCII_Warning("gmr_handle_add_request: handle is corrupt (request_array is not NULL).\n");
    }

    handle->batch_size     = 1;
    handle->single_request = req;

  } else if (handle->batch_size == 1) {

    if (handle->single_request == MPI_REQUEST_NULL) {
      ARMCII_Warning("gmr_handle_add_request: handle is corrupt (single_request_array is MPI_REQUEST_NULL).\n");
    }
    if (handle->request_array != NULL) {
      //ARMCII_Warning("gmr_handle_add_request: handle is corrupt (request_array is not NULL).\n");
    }

    // there is a single request in the handle, so we allocate space for two,
    // then copy from the single request to the array and append the new one.
    // we nullify the single request to make sure it is not usable.
    handle->batch_size++;
    handle->request_array    = malloc( handle->batch_size * sizeof(MPI_Request) );
    handle->request_array[0] = handle->single_request;
    handle->request_array[1] = req;
    handle->single_request   = MPI_REQUEST_NULL;

  } else if (handle->batch_size > 1) {

    if (handle->single_request != MPI_REQUEST_NULL) {
      ARMCII_Warning("gmr_handle_add_request: handle is corrupt (single_request_array is not MPI_REQUEST_NULL).\n");
    }
    if (handle->request_array == NULL) {
      ARMCII_Warning("gmr_handle_add_request: handle is corrupt (request_array is NULL).\n");
    }

    // grow the allocation and append the new one.
    handle->batch_size++;
    handle->request_array  = realloc( handle->request_array , handle->batch_size * sizeof(MPI_Request) );
    handle->request_array[handle->batch_size-1] = req;

  }
}
