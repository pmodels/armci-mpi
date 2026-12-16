/*
 * Copyright (C) 2026. See COPYRIGHT in top-level directory.
 */

/** The registry of live windows and the address -> window lookup.
  *
  * gmr_lookup(ptr, proc) finds the window whose slice on process `proc`
  * contains the address `ptr`.  It is on the critical path of every ARMCI
  * operation (and is called for private source/destination buffers too, which
  * usually miss), so it must be cheap even when the caches are cold.
  *
  * The registry is an abstract class with four implementations; one of them
  * is created at run time (ARMCI_GMR_LOOKUP=index|list|stl|pool, default
  * index):
  *
  *   ListRegistry   windows in a linked list; lookup walks it and returns the
  *                  first match (the original implementation).
  *
  *   StlListRegistry  the same walk over a std::list.
  *
  *   PoolRegistry   for pool mode (gmr_pool.cc): there are two windows,
  *                  created at ARMCI_Init, and every allocation lives inside
  *                  one of them, so lookup is two range checks at most.  Needs a shm limit
  *                  set before ARMCI_Init; without one, "pool" falls back to
  *                  "index" with a warning.
  *
  *   IndexRegistry  windows in an array, plus one sorted index per target
  *                  process.  The windows of a given process come from
  *                  MPI_Win_allocate, MPI_Alloc_mem or memkind, which never
  *                  return overlapping live memory, so the non-empty slices
  *                  on one process are disjoint intervals.  The intervals
  *                  differ per target process (each process has its own
  *                  address space), hence one index per process, built lazily
  *                  the first time that process is looked up and rebuilt after
  *                  any window is added or removed (both are collective and
  *                  expensive, so invalidating there costs nothing
  *                  measurable).  A per-process index is a set of dense
  *                  arrays sorted by base address, lo[i], hi[i] and mreg[i],
  *                  plus the envelope [env_lo, env_hi) of all of them.  A
  *                  lookup is
  *                    1. an O(1) envelope check, which rejects most private
  *                       buffers;
  *                    2. a binary search for the last interval with
  *                       lo <= ptr, and a check that ptr < hi for that single
  *                       candidate.
  *                  Disjointness is not checked while looking up; set
  *                  ARMCI_CHECK_OVERLAP=1 to have add() check it.
  *
  * TODO (not implemented): a tiny "recency" cache in front of the binary
  * search.  Applications touch the few most recently allocated windows most
  * often, so remembering the last handful of hits, e.g. as an array of
  * { proc, lo, hi, gmr_t * } that fits in one or two cache lines, would make
  * a hot hit one cache line instead of a binary search.  It must NOT be a
  * shared mutable array under MPI_THREAD_MULTIPLE (entries are larger than one
  * atomic word, so readers could see a torn entry and return the wrong
  * window).  Make it thread-local and tag it with the index generation so that
  * every entry is discarded after any window is added or removed.
  *
  * Implementation notes: the classes have no pure virtual functions or virtual
  * destructors; objects are created with placement new and released through
  * the virtual destroy().  Only StlListRegistry needs the C++ library (and
  * with it the C++ runtime, which configure adds to the link when C programs
  * need it).
  */

/* Only the C MPI API is used; skip the C++ bindings (they need libmpi_cxx). */
#ifndef OMPI_SKIP_MPICXX
#define OMPI_SKIP_MPICXX 1
#endif
#ifndef MPICH_SKIP_MPICXX
#define MPICH_SKIP_MPICXX 1
#endif
#include <mpi.h>
#include <list>
#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

class Registry {
public:
  virtual void        destroy()                       { fail("destroy"); }
  virtual const char *name() const                    { return "?"; }
  virtual void        add(gmr_t *)                    { fail("add"); }
  virtual void        remove(gmr_t *)                 { fail("remove"); }
  virtual gmr_t      *lookup(void *, int)             { fail("lookup"); return NULL; }
  virtual gmr_t      *first()                         { fail("first"); return NULL; }
  virtual void        for_each(gmr_visit_fn, void *)  { fail("for_each"); }

protected:
  Registry() {
#ifdef HAVE_PTHREADS
    pthread_mutex_init(&mtx, NULL);
#endif
  }

  /* Locks are taken only when threads can really call in concurrently. */
  static bool locking() {
#ifdef HAVE_PTHREADS
    return ARMCII_GLOBAL_STATE.thread_level == MPI_THREAD_MULTIPLE;
#else
    return false;
#endif
  }
  void lock() {
#ifdef HAVE_PTHREADS
    if (locking()) pthread_mutex_lock(&mtx);
#endif
  }
  void unlock() {
#ifdef HAVE_PTHREADS
    if (locking()) pthread_mutex_unlock(&mtx);
#endif
  }
  void finish() {
#ifdef HAVE_PTHREADS
    pthread_mutex_destroy(&mtx);
#endif
  }

  /* Visit a private copy of the window set, so that the lock is not held
   * while fn runs (it makes MPI calls). */
  static void visit(gmr_t **v, int n, gmr_visit_fn fn, void *ctx) {
    for (int i = 0; i < n; i++) fn(v[i], ctx);
  }

  static gmr_t **snapshot_alloc(int n) {
    gmr_t **v = (gmr_t **) malloc(sizeof(gmr_t *) * (size_t) (n > 0 ? n : 1));
    if (v == NULL) ARMCII_Error("gmr registry: out of memory\n");
    return v;
  }

private:
  static void fail(const char *what) {
    ARMCII_Error("gmr registry: %s is not implemented\n", what);
  }
#ifdef HAVE_PTHREADS
  pthread_mutex_t mtx;
#endif
};

/* ------------------------------------------------------------------------- */

class ListRegistry : public Registry {
public:
  ListRegistry() : head(NULL), tail(NULL) {}

  virtual void destroy() {
    finish();
    this->~ListRegistry();
    free(this);
  }

  virtual const char *name() const { return "list"; }

  virtual void add(gmr_t *m) {
    lock();
    m->next = NULL;
    m->prev = tail;
    if (tail != NULL) tail->next = m; else head = m;
    tail = m;
    unlock();
  }

  virtual void remove(gmr_t *m) {
    lock();
    if (m->prev != NULL) m->prev->next = m->next; else head = m->next;
    if (m->next != NULL) m->next->prev = m->prev; else tail = m->prev;
    m->prev = m->next = NULL;
    unlock();
  }

  virtual gmr_t *lookup(void *ptr, int proc) {
    gmr_t *m;
    lock();
    for (m = head; m != NULL; m = m->next) {
      ARMCII_Assert(proc < m->nslices);
      if (proc < m->nslices) {
        const uint8_t   *base = (const uint8_t *) m->slices[proc].base;
        const gmr_size_t size = m->slices[proc].size;
        if ((uint8_t *) ptr >= base && (uint8_t *) ptr < base + size) break;
      }
    }
    unlock();
    return m;
  }

  virtual gmr_t *first() {
    lock();
    gmr_t *m = head;
    unlock();
    return m;
  }

  virtual void for_each(gmr_visit_fn fn, void *ctx) {
    if (!locking()) {
      for (gmr_t *m = head; m != NULL; m = m->next) fn(m, ctx);
      return;
    }
    lock();
    int n = 0;
    for (gmr_t *m = head; m != NULL; m = m->next) n++;
    gmr_t **v = snapshot_alloc(n);
    int k = 0;
    for (gmr_t *m = head; m != NULL; m = m->next) v[k++] = m;
    unlock();
    visit(v, n, fn, ctx);
    free(v);
  }

private:
  gmr_t *head, *tail;
};

/* ------------------------------------------------------------------------- */

/* The same as ListRegistry, but on top of std::list. */
class StlListRegistry : public Registry {
public:
  StlListRegistry() {}

  virtual void destroy() {
    finish();
    this->~StlListRegistry();
    free(this);
  }

  virtual const char *name() const { return "stl"; }

  virtual void add(gmr_t *m) {
    lock();
    items.push_back(m);
    unlock();
  }

  virtual void remove(gmr_t *m) {
    lock();
    items.remove(m);
    unlock();
  }

  virtual gmr_t *lookup(void *ptr, int proc) {
    gmr_t *found = NULL;
    lock();
    for (std::list<gmr_t *>::const_iterator it = items.begin(); it != items.end(); ++it) {
      const gmr_t *m = *it;
      ARMCII_Assert(proc < m->nslices);
      if (proc < m->nslices) {
        const uint8_t   *base = (const uint8_t *) m->slices[proc].base;
        const gmr_size_t size = m->slices[proc].size;
        if ((uint8_t *) ptr >= base && (uint8_t *) ptr < base + size) {
          found = *it;
          break;
        }
      }
    }
    unlock();
    return found;
  }

  virtual gmr_t *first() {
    lock();
    gmr_t *m = items.empty() ? NULL : items.front();
    unlock();
    return m;
  }

  virtual void for_each(gmr_visit_fn fn, void *ctx) {
    if (!locking()) {
      for (std::list<gmr_t *>::const_iterator it = items.begin(); it != items.end(); ++it) fn(*it, ctx);
      return;
    }
    lock();
    const int cnt = (int) items.size();
    gmr_t **v = snapshot_alloc(cnt);
    int k = 0;
    for (std::list<gmr_t *>::const_iterator it = items.begin(); it != items.end(); ++it) v[k++] = *it;
    unlock();
    visit(v, cnt, fn, ctx);
    free(v);
  }

private:
  std::list<gmr_t *> items;
};

/* ------------------------------------------------------------------------- */

/* Pool mode: the registry holds the pool's windows (see gmr_pool.cc): the big
 * one, and optionally a small one for tiny allocations.  They are added at
 * ARMCI_Init and removed at ARMCI_Finalize, so nothing here changes while the
 * application runs and no lock is needed. */
class PoolRegistry : public Registry {
public:
  PoolRegistry() : nwin(0) { win[0] = win[1] = NULL; }

  virtual void destroy() {
    finish();
    this->~PoolRegistry();
    free(this);
  }

  virtual const char *name() const { return "pool"; }

  virtual void add(gmr_t *m) {
    ARMCII_Assert_msg(nwin < 2, "ARMCI_GMR_LOOKUP=pool: there can be only two windows\n");
    win[nwin++] = m;
  }

  virtual void remove(gmr_t *m) {
    for (int i = 0; i < nwin; i++) {
      if (win[i] == m) {
        win[i] = win[nwin-1];
        win[--nwin] = NULL;
        return;
      }
    }
    ARMCII_Assert_msg(0, "gmr registry: removing an unknown window\n");
  }

  virtual gmr_t *lookup(void *ptr, int proc) {
    for (int i = 0; i < nwin; i++) {
      gmr_t *m = win[i];
      if (proc < 0 || proc >= m->nslices) return NULL;

      /* One unsigned compare: ptr below base wraps around to a huge value. */
      const uintptr_t off = (uintptr_t) ptr - (uintptr_t) m->slices[proc].base;
      if (off >= (uintptr_t) m->slices[proc].size) continue;

      /* Optional (ARMCI_CHECK_POINTERS=1): inside the slab, but is it inside a
       * live allocation? */
      if (ARMCII_GLOBAL_STATE.check_pointers && !gmr_pool_valid(ptr, proc)) return NULL;

      return m;
    }
    return NULL;
  }

  virtual gmr_t *first() { return win[0]; }

  virtual void for_each(gmr_visit_fn fn, void *ctx) {
    for (int i = 0; i < nwin; i++) fn(win[i], ctx);
  }

private:
  gmr_t *win[2];
  int    nwin;
};

/* ------------------------------------------------------------------------- */

struct Interval {
  uintptr_t lo, hi;
  gmr_t    *mreg;
};

struct ProcIndex {
  unsigned long gen;      /* generation this index was built for (0 = never) */
  int           n;        /* number of non-empty windows on this process     */
  uintptr_t     env_lo;   /* envelope of all intervals: [env_lo, env_hi)     */
  uintptr_t     env_hi;
  uintptr_t    *lo;
  uintptr_t    *hi;
  gmr_t       **mreg;
};

static int interval_cmp(const void *a, const void *b)
{
  const uintptr_t x = ((const Interval *) a)->lo;
  const uintptr_t y = ((const Interval *) b)->lo;
  return (x > y) - (x < y);
}

static void oom() { ARMCII_Error("gmr registry: out of memory\n"); }

class IndexRegistry : public Registry {
public:
  IndexRegistry() : all(NULL), n(0), cap(0), gen(1), table(NULL), table_size(0) {}

  virtual void destroy() {
    release_table();
    free(all);
    finish();
    this->~IndexRegistry();
    free(this);
  }

  virtual const char *name() const { return "index"; }

  virtual void add(gmr_t *m) {
    lock();

    /* Optional (ARMCI_CHECK_OVERLAP=1): within each target process, the
     * slices of different windows must be disjoint, which lookup's binary
     * search relies on.  Slices on different processes are in different
     * address spaces and are never compared.  MPI never hands out
     * overlapping memory for live windows, so this should never fire. */
    if (ARMCII_GLOBAL_STATE.check_overlap) {
      for (int i = 0; i < n; i++) {
        const gmr_t *o = all[i];
        const int np = (o->nslices < m->nslices) ? o->nslices : m->nslices;
        for (int p = 0; p < np; p++) {
          const uintptr_t a = (uintptr_t) o->slices[p].base, ae = a + (uintptr_t) o->slices[p].size;
          const uintptr_t b = (uintptr_t) m->slices[p].base, be = b + (uintptr_t) m->slices[p].size;
          if (o->slices[p].size > 0 && m->slices[p].size > 0 && a < be && b < ae)
            ARMCII_Error("gmr_create: new window [%p,%p) overlaps an existing window [%p,%p) on process %d\n",
                         (void *) b, (void *) be, (void *) a, (void *) ae, p);
        }
      }
    }

    if (n == cap) {
      const int newcap = (cap == 0) ? 64 : 2 * cap;
      gmr_t **tmp = (gmr_t **) realloc(all, sizeof(gmr_t *) * (size_t) newcap);
      if (tmp == NULL) oom();
      all = tmp;
      cap = newcap;
    }
    all[n++] = m;
    gen++;
    unlock();
  }

  virtual void remove(gmr_t *m) {
    lock();
    int i = 0;
    while (i < n && all[i] != m) i++;
    ARMCII_Assert(i < n);
    for (; i + 1 < n; i++) all[i] = all[i+1];   /* keep creation order */
    n--;
    gen++;
    unlock();
  }

  virtual gmr_t *first() {
    lock();
    gmr_t *m = (n > 0) ? all[0] : NULL;
    unlock();
    return m;
  }

  virtual void for_each(gmr_visit_fn fn, void *ctx) {
    if (!locking()) {
      for (int i = 0; i < n; i++) fn(all[i], ctx);
      return;
    }
    lock();
    const int cnt = n;
    gmr_t **v = snapshot_alloc(cnt);
    if (cnt > 0) memcpy(v, all, sizeof(gmr_t *) * (size_t) cnt);
    unlock();
    visit(v, cnt, fn, ctx);
    free(v);
  }

  virtual gmr_t *lookup(void *ptr, int proc) {
    const int nproc = ARMCI_GROUP_WORLD.size;

    ARMCII_Assert(proc < nproc);
    if (proc < 0 || proc >= nproc) return NULL;   /* nothing there */

    lock();
    gmr_t *result = lookup_locked(ptr, proc, nproc);
    unlock();
    return result;
  }

private:
  gmr_t        **all;        /* every window, in creation order */
  int            n, cap;
  unsigned long  gen;        /* incremented whenever the set of windows changes */
  ProcIndex    **table;      /* one lazily built index per target process       */
  int            table_size;

  void release_proc(ProcIndex *x) {
    if (x != NULL) { free(x->lo); free(x->hi); free(x->mreg); free(x); }
  }

  void release_table() {
    for (int i = 0; i < table_size; i++) release_proc(table[i]);
    free(table);
    table = NULL;
    table_size = 0;
  }

  /** (Re)build the index of process `proc`; caller holds the lock. */
  void build(ProcIndex *x, int proc) {
    free(x->lo);   x->lo   = NULL;
    free(x->hi);   x->hi   = NULL;
    free(x->mreg); x->mreg = NULL;
    x->gen    = gen;
    x->n      = 0;
    x->env_lo = x->env_hi = 0;

    int count = 0;
    for (int i = 0; i < n; i++) {
      if (proc < all[i]->nslices && all[i]->slices[proc].size > 0) count++;
    }
    if (count == 0) return;

    Interval *tmp = (Interval *) malloc(sizeof(Interval) * (size_t) count);
    if (tmp == NULL) oom();
    int k = 0;
    for (int i = 0; i < n; i++) {
      gmr_t *m = all[i];
      if (proc < m->nslices && m->slices[proc].size > 0) {
        const uintptr_t lo = (uintptr_t) m->slices[proc].base;
        const uintptr_t hi = lo + (uintptr_t) m->slices[proc].size;
        if (hi < lo) ARMCII_Error("gmr registry: window address range wraps around\n");
        tmp[k].lo = lo; tmp[k].hi = hi; tmp[k].mreg = m;
        k++;
      }
    }
    qsort(tmp, (size_t) count, sizeof(Interval), interval_cmp);

    x->lo   = (uintptr_t *) malloc(sizeof(uintptr_t) * (size_t) count);
    x->hi   = (uintptr_t *) malloc(sizeof(uintptr_t) * (size_t) count);
    x->mreg = (gmr_t **)    malloc(sizeof(gmr_t *)   * (size_t) count);
    if (x->lo == NULL || x->hi == NULL || x->mreg == NULL) oom();
    for (int i = 0; i < count; i++) {
      x->lo[i] = tmp[i].lo; x->hi[i] = tmp[i].hi; x->mreg[i] = tmp[i].mreg;
    }
    x->n      = count;
    x->env_lo = tmp[0].lo;
    x->env_hi = tmp[count-1].hi;
    free(tmp);
  }

  gmr_t *lookup_locked(void *ptr, int proc, int nproc) {
    if (table_size != nproc) {
      release_table();
      table = (ProcIndex **) calloc((size_t) nproc, sizeof(ProcIndex *));
      if (table == NULL) oom();
      table_size = nproc;
    }

    ProcIndex *x = table[proc];
    if (x == NULL) {
      x = (ProcIndex *) calloc(1, sizeof(ProcIndex));
      if (x == NULL) oom();
      table[proc] = x;
    }
    if (x->gen != gen) build(x, proc);

    const uintptr_t p = (uintptr_t) ptr;

    /* 1. Envelope: most private (non-window) buffers are rejected here. */
    if (x->n == 0 || p < x->env_lo || p >= x->env_hi) return NULL;

    /* (A recency cache would be checked here; see the TODO above.) */

    /* 2. Binary search for the number of windows with lo <= p. */
    int first = 0, last = x->n;
    while (first < last) {
      const int mid = first + (last - first) / 2;
      if (x->lo[mid] <= p) first = mid + 1;
      else                 last  = mid;
    }
    if (first == 0) return NULL;

    /* The windows are disjoint, so the only candidate is the last one that
     * starts at or before p. */
    return (p < x->hi[first-1]) ? x->mreg[first-1] : NULL;
  }
};

template <class T>
static Registry *make_registry()
{
  void *mem = malloc(sizeof(T));
  if (mem == NULL) oom();
  return new (mem) T();
}

Registry *registry = NULL;
const char *fallback_reason = NULL;     /* why "pool" was not used, if it was not */

} /* namespace */

/* ------------------------------------------------------------------------- */
/* C interface                                                               */

extern "C" {

void gmr_registry_init(const char *method)
{
  if (registry != NULL) return;

  if (method == NULL || method[0] == '\0' || strcasecmp(method, "index") == 0)
    registry = make_registry<IndexRegistry>();
  else if (strcasecmp(method, "list") == 0)
    registry = make_registry<ListRegistry>();
  else if (strcasecmp(method, "stl") == 0)
    registry = make_registry<StlListRegistry>();
  else if (strcasecmp(method, "pool") == 0) {
    /* Pool mode needs a shm limit set before ARMCI_Init, and a window type
     * that can be sized by the limit (not MEMKIND, whose pool is the limit). */
    const char *why = NULL;
    if (ARMCII_GLOBAL_STATE.memory_limit == 0)
      why = "needs ARMCI_SHM_LIMIT or ARMCI_Set_shm_limit before ARMCI_Init";
#ifdef HAVE_MEMKIND_H
    else if (ARMCII_GLOBAL_STATE.use_win_allocate == ARMCII_MEMKIND_WINDOW_TYPE)
      why = "does not support MEMKIND windows";
#endif
    if (why != NULL) {
      fallback_reason = why;
      if (ARMCI_GROUP_WORLD.rank == 0)
        ARMCII_Warning("ARMCI_GMR_LOOKUP=pool %s; using the window-per-allocation implementation instead\n", why);
      registry = make_registry<IndexRegistry>();
    } else {
      registry = make_registry<PoolRegistry>();
    }
  }
  else
    ARMCII_Error("ARMCI_GMR_LOOKUP must be \"index\", \"list\", \"stl\" or \"pool\" (got \"%s\")\n", method);
}

void gmr_registry_finalize(void)
{
  if (registry != NULL) {
    registry->destroy();
    registry = NULL;
  }
}

const char *gmr_registry_name(void)
{
  return (registry != NULL) ? registry->name() : "none";
}

const char *gmr_registry_fallback_reason(void)
{
  return fallback_reason;
}

void gmr_registry_add(gmr_t *mreg)
{
  if (registry == NULL) gmr_registry_init(NULL);
  registry->add(mreg);
}

void gmr_registry_remove(gmr_t *mreg)
{
  registry->remove(mreg);
}

gmr_t *gmr_registry_first(void)
{
  return (registry != NULL) ? registry->first() : NULL;
}

void gmr_registry_for_each(gmr_visit_fn fn, void *ctx)
{
  if (registry != NULL) registry->for_each(fn, ctx);
}

/** Lookup a shared memory region using an address and process id.
  *
  * @param[in] ptr  Pointer within range of the segment (e.g. base pointer).
  * @param[in] proc Process on which the data lives.
  * @return         Pointer to the mem region object.
  */
gmr_t *gmr_lookup(void *ptr, int proc)
{
  return (registry != NULL) ? registry->lookup(ptr, proc) : NULL;
}

} /* extern "C" */
