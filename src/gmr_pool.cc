/*
 * Copyright (C) 2026. See COPYRIGHT in top-level directory.
 */

/** Pool mode: one window for the lifetime of ARMCI, sub-allocated.
  *
  * Normally every ARMCI_Malloc creates a window (MPI_Win_allocate), and every
  * ARMCI_Free destroys it.  In pool mode (ARMCI_GMR_LOOKUP=pool, and only if
  * a shm limit was set before ARMCI_Init) ARMCI_Init creates a single window
  * of ARMCI_SHM_LIMIT bytes on every process, with the ordinary gmr_create(),
  * and ARMCI_Malloc / ARMCI_Free carve allocations out of it.  Consequences:
  *
  *   - gmr_lookup() is a range check against two windows
  *     (see PoolRegistry in gmr_registry.cc);
  *   - there are two windows to flush and one epoch each for the whole run;
  *   - ARMCI_Malloc is one MPI_Allgather of the {base, size} slices and
  *     ARMCI_Free is a flush and a barrier; neither creates or destroys an
  *     MPI window.
  *
  * Why two windows: Open MPI's osc/ucx takes a lock, per window and per target,
  * around accumulates and fetch-and-op.  With every global array in one window
  * the NXTVAL counter (a one-element array, hit by every process for every
  * task) queues behind long accumulates into unrelated arrays; measured, that
  * made a counter operation about 12x slower and an SCF run about 2x slower.
  * So allocations of at most ARMCI_POOL_SMALL_MAX bytes (default 256) are
  * served from a second window of ARMCI_POOL_SMALL_SIZE bytes per process
  * (default 1 MiB), which only holds tiny arrays; if it fills up they go to
  * the big window.  ARMCI_POOL_SMALL_MAX=0 gives a single window.
  *
  * Allocation is local: every process manages its own slab, so sizes and
  * offsets may differ between processes, exactly as ARMCI_Malloc allows.
  * ARMCI_Malloc_group on a subgroup works the same way, because the
  * window spans ARMCI_GROUP_WORLD and the allgather only spans the subgroup.
  *
  * SlabPool is the allocator: best fit over a free list that is kept
  * coalesced.  ARMCI_Malloc is called at most thousands of times, so a
  * std::map is plenty.  Blocks are carved from the start of a free block, so
  * the stack-like allocation pattern of many applications (allocate A, B, C;
  * free C, B, A) returns the slab to a single free block.
  *
  * If the slab is exhausted ARMCI aborts with a message.  Choosing a valid
  * limit is the user's responsibility; so is MPI_Win_allocate accepting it.
  *
  * With ARMCI_CHECK_POINTERS=1 (off by default) every process also remembers
  * the live allocations of all the processes in the group, which lets
  * gmr_lookup() reject a pointer that is inside the slab but not inside a
  * live allocation (use after free, or beyond an allocation's end).  This
  * costs one more MPI_Allgather per ARMCI_Free and O(live allocations)
  * memory per process.
  */

#include <mpi.h>
#include <algorithm>
#include <map>
#include <new>
#include <vector>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include <armciconf.h>
#include <armci_internals.h>
#include <debug.h>
#include "gmr_registry.h"
#include "gmr_pool.h"
}

#ifdef HAVE_PTHREADS
#  include <pthread.h>
#endif

namespace {

/* ------------------------------------------------------------------------- */

/** Best-fit allocator over [base, base+size) with a coalescing free list.
  * It never touches the memory it manages (all bookkeeping is in std::map),
  * so the slab can be anything, including memory that is remotely accessible. */
class SlabPool {
public:
  static const size_t kAlign = 64;

  SlabPool(void *base, size_t size) : cap(0), slab_lo(0), slab_hi(0) {
    uintptr_t lo = ((uintptr_t) base + (kAlign - 1)) & ~(uintptr_t) (kAlign - 1);
    uintptr_t hi = (uintptr_t) base + size;
    if (hi > lo) {
      const size_t len = (size_t) (hi - lo) & ~(size_t) (kAlign - 1);
      if (len > 0) { insert_free(lo, len); cap = len; slab_lo = lo; slab_hi = lo + len; }
    }
  }

  /** Is p inside the slab (not necessarily a live allocation)? */
  bool owns(const void *p) const { return (uintptr_t) p >= slab_lo && (uintptr_t) p < slab_hi; }

  /** NULL if n == 0 or if no free block is large enough. */
  void *allocate(size_t n) {
    if (n == 0 || n > cap) return NULL;
    /* Round up to the alignment, and always leave at least one byte of padding
     * after the allocation (hence n + 1): the first byte past the end is then
     * never the start of the next allocation, so ARMCI_CHECK_POINTERS can reject
     * it.  It costs at most kAlign bytes per allocation. */
    n = (n + 1 + (kAlign - 1)) & ~(size_t) (kAlign - 1);

    SizeMap::iterator it = by_size.lower_bound(n);      /* smallest block >= n */
    if (it == by_size.end()) return NULL;

    const uintptr_t start = it->second;
    const size_t    len   = it->first;
    by_size.erase(it);
    by_addr.erase(start);
    if (len > n) insert_free(start + n, len - n);
    used[start] = n;
    return (void *) start;
  }

  /** False if p is not the start of a live allocation. */
  bool deallocate(void *p) {
    AddrMap::iterator u = used.find((uintptr_t) p);
    if (u == used.end()) return false;

    uintptr_t start = u->first;
    size_t    len   = u->second;
    used.erase(u);

    /* Merge with the free block that starts right after this one... */
    AddrMap::iterator next = by_addr.lower_bound(start);
    if (next != by_addr.end() && start + len == next->first) {
      len += next->second;
      erase_free(next);
    }
    /* ...and with the one that ends right before it. */
    AddrMap::iterator prev = by_addr.lower_bound(start);
    if (prev != by_addr.begin()) {
      --prev;
      if (prev->first + prev->second == start) {
        start = prev->first;
        len  += prev->second;
        erase_free(prev);
      }
    }
    insert_free(start, len);
    return true;
  }

  size_t live()         const { return used.size(); }
  size_t capacity()     const { return cap; }
  size_t largest_free() const { return by_size.empty() ? 0 : by_size.rbegin()->first; }

private:
  typedef std::map<uintptr_t, size_t>       AddrMap;   /* start -> length */
  typedef std::multimap<size_t, uintptr_t>  SizeMap;   /* length -> start */

  AddrMap by_addr;     /* free blocks */
  SizeMap by_size;     /* the same free blocks, by size, for best fit */
  AddrMap used;        /* live allocations */
  size_t  cap;
  uintptr_t slab_lo, slab_hi;

  void insert_free(uintptr_t start, size_t len) {
    by_addr[start] = len;
    by_size.insert(std::make_pair(len, start));
  }

  void erase_free(AddrMap::iterator it) {
    const uintptr_t start = it->first;
    const size_t    len   = it->second;
    std::pair<SizeMap::iterator, SizeMap::iterator> r = by_size.equal_range(len);
    for (SizeMap::iterator s = r.first; s != r.second; ++s) {
      if (s->second == start) { by_size.erase(s); break; }
    }
    by_addr.erase(it);
  }
};

/* ------------------------------------------------------------------------- */

/** The live allocations of every process, sorted by address.  The pool's window is much bigger than
  * any allocation, so MPI's own bounds check cannot tell that a transfer runs off the end of an
  * allocation (index mode, where every allocation is a window, gets that for free); this table can. */
class LiveTable {
public:
  void add(int proc, uintptr_t base, size_t size) {
    if ((size_t) proc >= per_proc.size()) per_proc.resize((size_t) proc + 1);
    Vec &v = per_proc[(size_t) proc];
    Vec::iterator it = std::lower_bound(v.begin(), v.end(), base, ByBase());
    if (it != v.end() && it->base == base) it->size = size;
    else                                   v.insert(it, Alloc(base, size));
  }

  void remove(int proc, uintptr_t base) {
    if ((size_t) proc >= per_proc.size()) return;
    Vec &v = per_proc[(size_t) proc];
    Vec::iterator it = std::lower_bound(v.begin(), v.end(), base, ByBase());
    if (it != v.end() && it->base == base) v.erase(it);
  }

  /** The live allocation containing p: false if there is none. */
  bool find(int proc, uintptr_t p, uintptr_t *base, size_t *size) const {
    if (proc < 0 || (size_t) proc >= per_proc.size()) return false;
    const Vec &v = per_proc[(size_t) proc];
    Vec::const_iterator it = std::upper_bound(v.begin(), v.end(), p, ByBaseUp());   /* first base > p */
    if (it == v.begin()) return false;
    --it;
    if (p - it->base >= it->size) return false;
    *base = it->base;
    *size = it->size;
    return true;
  }

  /** Base of the live allocation containing p, or 0. */
  uintptr_t base_of(int proc, uintptr_t p) const {
    uintptr_t b; size_t n;
    return find(proc, p, &b, &n) ? b : 0;
  }

  bool contains(int proc, uintptr_t p) const { return base_of(proc, p) != 0; }

  /** Do the n bytes at p lie inside one live allocation? */
  bool range_ok(int proc, uintptr_t p, size_t n) const {
    if (n == 0) return true;                       /* nothing is transferred */
    uintptr_t b; size_t sz;
    if (!find(proc, p, &b, &sz)) return false;
    return n <= sz - (size_t) (p - b);
  }

private:
  struct Alloc {
    Alloc(uintptr_t b, size_t s) : base(b), size(s) {}
    uintptr_t base;
    size_t    size;
  };
  struct ByBase   { bool operator()(const Alloc &a, uintptr_t b) const { return a.base < b; } };
  struct ByBaseUp { bool operator()(uintptr_t b, const Alloc &a) const { return b < a.base; } };
  typedef std::vector<Alloc> Vec;
  std::vector<Vec> per_proc;
};

/* ------------------------------------------------------------------------- */

/** One window and the slab that is carved out of it. */
class Arena {
public:
  Arena(gmr_t *m, void *base, size_t size) : mreg(m), slab(base, size) {
#ifdef HAVE_PTHREADS
    pthread_mutex_init(&mtx, NULL);
#endif
  }

  ~Arena() {
#ifdef HAVE_PTHREADS
    pthread_mutex_destroy(&mtx);
#endif
  }

  gmr_t    *mreg;      /* a gmr_t over ARMCI_GROUP_WORLD */
  SlabPool  slab;

  /* Locks are taken only when threads can really call in concurrently. */
  void lock() {
#ifdef HAVE_PTHREADS
    if (ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE) pthread_mutex_lock(&mtx);
#endif
  }
  void unlock() {
#ifdef HAVE_PTHREADS
    if (ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE) pthread_mutex_unlock(&mtx);
#endif
  }

private:
#ifdef HAVE_PTHREADS
  pthread_mutex_t mtx;
#endif
};

/** The pool: a big arena for everything, and a small one for tiny allocations
  * (see the comment at the top of the file for why). */
class Pool {
public:
  Pool() : big(NULL), small(NULL), small_max(0), small_size(0) {}

  Arena    *big;
  Arena    *small;       /* NULL if disabled */
  size_t    small_max;   /* allocations of at most this many bytes go to small */
  size_t    small_size;  /* bytes of the small window per process */
  LiveTable live;        /* used only with ARMCI_CHECK_POINTERS; guarded by big->lock() */

  Arena *owner(const void *p) {
    if (big->slab.owns(p)) return big;
    if (small != NULL && small->slab.owns(p)) return small;
    return NULL;
  }
};

Pool *pool = NULL;

/** World ranks of the members of group, in group order. */
static std::vector<int> world_ranks(ARMCI_Group *group)
{
  std::vector<int> w((size_t) group->size);
  std::vector<int> g((size_t) group->size);
  for (int i = 0; i < group->size; i++) g[(size_t) i] = i;

  MPI_Group world_group, alloc_group;
  MPI_Comm_group(ARMCI_GROUP_WORLD.comm, &world_group);
  MPI_Comm_group(group->comm, &alloc_group);
  MPI_Group_translate_ranks(alloc_group, group->size, &g[0], world_group, &w[0]);
  MPI_Group_free(&world_group);
  MPI_Group_free(&alloc_group);
  return w;
}

static Arena *make_arena(size_t bytes, int single_intrinsic)
{
  void **ptrs = (void **) malloc(sizeof(void *) * (size_t) ARMCI_GROUP_WORLD.size);
  if (ptrs == NULL) ARMCII_Error("gmr pool: out of memory\n");

  /* gmr_create registers the window, so gmr_lookup() finds it. */
  gmr_t *m = gmr_create_hint((gmr_size_t) bytes, ptrs, &ARMCI_GROUP_WORLD, single_intrinsic);
  ARMCII_Assert(m != NULL);
  free(ptrs);

  const gmr_slice_t mine = m->slices[ARMCI_GROUP_WORLD.rank];
  void *mem = malloc(sizeof(Arena));
  if (mem == NULL) ARMCII_Error("gmr pool: out of memory\n");
  return new (mem) Arena(m, mine.base, (size_t) mine.size);
}

static int destroy_arena(Arena *a)
{
  const int leaked = (int) a->slab.live();
  gmr_t *m = a->mreg;
  a->~Arena();
  free(a);
  gmr_destroy(m, &m->group);
  return leaked;
}

} /* namespace */

/* ------------------------------------------------------------------------- */
/* C interface                                                               */

extern "C" {

void gmr_pool_init(void)
{
  if (strcmp(gmr_registry_name(), "pool") != 0) return;
  ARMCII_Assert(pool == NULL);

  const size_t limit = ARMCII_GLOBAL_STATE.memory_limit;
  ARMCII_Assert(limit > 0);

  void *mem = malloc(sizeof(Pool));
  if (mem == NULL) ARMCII_Error("gmr pool: out of memory\n");
  pool = new (mem) Pool();

  pool->big = make_arena(limit, 0);

  pool->small_max  = (size_t) ARMCII_Getenv_long("ARMCI_POOL_SMALL_MAX",  256);
  pool->small_size = (size_t) ARMCII_Getenv_long("ARMCI_POOL_SMALL_SIZE", 1024*1024);
  if (pool->small_max > 0 && pool->small_size > 0)
    pool->small = make_arena(pool->small_size, 1);
  else
    pool->small_max = pool->small_size = 0;
}

int gmr_pool_finalize(void)
{
  if (pool == NULL) return 0;

  int leaked = 0;
  if (pool->small != NULL) leaked += destroy_arena(pool->small);   /* reverse order of creation */
  leaked += destroy_arena(pool->big);

  pool->~Pool();
  free(pool);
  pool = NULL;
  return leaked;
}

int gmr_pool_active(void)
{
  return pool != NULL;
}

size_t gmr_pool_small_max(void)  { return pool != NULL ? pool->small_max  : 0; }
size_t gmr_pool_small_size(void) { return pool != NULL ? pool->small_size : 0; }

int gmr_pool_malloc(void **base_ptrs, armci_size_t size, ARMCI_Group *group)
{
  ARMCII_Assert(pool != NULL);
  ARMCII_Assert(base_ptrs != NULL);

  /* The choice of arena is local: a process's slice only has to lie inside
   * one of the pool's windows, and lookups search the windows by address. */
  void *p = NULL;
  if (size > 0 && pool->small != NULL && (size_t) size <= pool->small_max) {
    pool->small->lock();
    p = pool->small->slab.allocate((size_t) size);
    pool->small->unlock();
    /* If the small window is full the allocation goes to the big one. */
  }

  size_t largest = 0;
  if (p == NULL) {
    pool->big->lock();
    p = pool->big->slab.allocate((size_t) size);
    largest = pool->big->slab.largest_free();
    pool->big->unlock();
  }

  if (p == NULL && size > 0) {
    ARMCII_Error("gmr_pool_malloc: the shared memory pool is exhausted: %lu bytes requested, "
                 "largest free block is %lu bytes, ARMCI_SHM_LIMIT is %lu bytes\n",
                 (unsigned long) size, (unsigned long) largest,
                 (unsigned long) ARMCII_GLOBAL_STATE.memory_limit);
  }

  if (ARMCII_GLOBAL_STATE.debug_alloc && size > 0) {
    ARMCII_Bzero(p, size);
  }

  /* Everyone learns everyone's {base, size}.  Processes that allocate nothing
   * contribute {NULL, 0}. */
  gmr_slice_t  mine;
  mine.base = p;
  mine.size = size;
  std::vector<gmr_slice_t> all((size_t) group->size);
  MPI_Allgather(&mine, sizeof(gmr_slice_t), MPI_BYTE,
                &all[0], sizeof(gmr_slice_t), MPI_BYTE, group->comm);

  for (int i = 0; i < group->size; i++) base_ptrs[i] = all[(size_t) i].base;

  {
    const std::vector<int> w = world_ranks(group);
    pool->big->lock();
    for (int i = 0; i < group->size; i++) {
      if (all[(size_t) i].size > 0)
        pool->live.add(w[(size_t) i], (uintptr_t) all[(size_t) i].base, (size_t) all[(size_t) i].size);
    }
    pool->big->unlock();
  }

  return 0;
}

int gmr_pool_free(void *ptr, ARMCI_Group *group)
{
  ARMCII_Assert(pool != NULL);

  /* Nothing may still be in flight to the memory when it is reused, on this
   * process or on any other in the group.  A process does not know in which
   * window the others' pieces live, so flush both. */
  gmr_flushall(pool->big->mreg, 0 /* not local only */);
  if (pool->small != NULL) gmr_flushall(pool->small->mreg, 0);
  MPI_Barrier(group->comm);

  if (ptr != NULL) {
    Arena *a = pool->owner(ptr);
    bool ok = false;
    if (a != NULL) {
      a->lock();
      ok = a->slab.deallocate(ptr);
      a->unlock();
    }
    if (!ok) ARMCII_Error("gmr_pool_free: invalid shared pointer %p (not a live allocation, or freed twice)\n", ptr);
  }

  {
    /* Learn which allocations this free retires on the other processes. */
    std::vector<void *> all((size_t) group->size);
    MPI_Allgather(&ptr, sizeof(void *), MPI_BYTE,
                  &all[0], sizeof(void *), MPI_BYTE, group->comm);
    const std::vector<int> w = world_ranks(group);
    pool->big->lock();
    for (int i = 0; i < group->size; i++) {
      if (all[(size_t) i] != NULL) pool->live.remove(w[(size_t) i], (uintptr_t) all[(size_t) i]);
    }
    pool->big->unlock();
  }

  return 0;
}

int gmr_pool_range_ok(void *ptr, size_t nbytes, int proc)
{
  if (pool == NULL) return 1;
  pool->big->lock();
  const bool ok = pool->live.range_ok(proc, (uintptr_t) ptr, nbytes);
  pool->big->unlock();
  return ok;
}

void gmr_pool_range_fail(void *ptr, size_t nbytes, int proc)
{
  uintptr_t base = 0;
  size_t    size = 0;
  pool->big->lock();
  const bool found = pool->live.find(proc, (uintptr_t) ptr, &base, &size);
  pool->big->unlock();

  if (found)
    ARMCII_Error("a transfer of %lu bytes at %p on process %d runs past the end of the allocation [%p, %p) "
                 "of %lu bytes\n", (unsigned long) nbytes, ptr, proc, (void *) base, (void *) (base + size), (unsigned long) size);
  else
    ARMCII_Error("a transfer of %lu bytes at %p on process %d is not inside a live allocation "
                 "(freed memory, or the pool's padding)\n", (unsigned long) nbytes, ptr, proc);
}

void *gmr_pool_alloc_base(void *ptr, int proc)
{
  if (pool == NULL || !ARMCII_GLOBAL_STATE.acc_trace) return NULL;
  pool->big->lock();
  const uintptr_t b = pool->live.base_of(proc, (uintptr_t) ptr);
  pool->big->unlock();
  return (void *) b;
}

int gmr_pool_valid(void *ptr, int proc)
{
  if (pool == NULL || !ARMCII_GLOBAL_STATE.check_pointers) return 1;
  pool->big->lock();
  const bool ok = pool->live.contains(proc, (uintptr_t) ptr);
  pool->big->unlock();
  return ok;
}

} /* extern "C" */
