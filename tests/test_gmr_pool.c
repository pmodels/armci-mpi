/*
 * Copyright (C) 2026. See COPYRIGHT in top-level directory.
 */

/** Test of pool mode (ARMCI_GMR_LOOKUP=pool): one window for the whole run,
  * sub-allocated by ARMCI_Malloc / ARMCI_Free.
  *
  * The limit is given with ARMCI_Set_shm_limit before ARMCI_Init, which is
  * the supported way to enable the pool.  The test checks that
  *   - the pool is active, big allocations live in one window and tiny ones
  *     (what NXTVAL's counter is) in a second one, and when the small window
  *     is full they spill into the big one;
  *   - allocations are disjoint and RMA into them works, between all pairs;
  *   - zero-sized allocations on some processes work;
  *   - sizes that differ between processes work, in particular slices of one
  *     allocation in different windows, on both sides of ARMCI_POOL_SMALL_MAX,
  *     with the small window full on some processes only (mixed_sizes);
  *   - freeing coalesces: after freeing everything (in LIFO, in interleaved,
  *     and in reverse-interleaved order) a block almost as large as the whole
  *     slab can be allocated again;
  *   - with ARMCI_CHECK_POINTERS=1 (the default for this test), gmr_lookup()
  *     rejects freed memory and the bytes just past the end of an allocation.
  * It does not test exhaustion, which is fatal by design.
  */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include <mpi.h>
#include <armci.h>
#include <gmr.h>
#include <gmr_registry.h>
#include <gmr_pool.h>

#define LIMIT   (4UL << 20)        /* 4 MiB per process */
#define NBLOCKS 12

static int  me, nproc;
static long errors = 0;

#define CHECK(cond, ...) do { if (!(cond)) { errors++; printf("[%d] ", me); printf(__VA_ARGS__); printf("\n"); } } while (0)

static long block_size(int b, int r)
{
  if ((b * 5 + r * 3) % 7 == 0) return 0;              /* some zero-sized slices */
  return 100 + (long) ((b * 7919 + r * 104729) % 40000);
}

static void *ptrs[NBLOCKS][1024];                      /* every process' pointer, per block */

static void alloc_block(int b)
{
  ARMCI_Malloc(ptrs[b], (armci_size_t) block_size(b, me));
}

static void check_block(int b, int check_ptrs)
{
  gmr_t *pool_big = NULL, *pool_small = NULL;
  for (int p = 0; p < nproc; p++) {
    const long sz = block_size(b, p);
    if (sz == 0) { CHECK(ptrs[b][p] == NULL, "block %d: zero-size slice on %d has a pointer", b, p); continue; }
    char *base = (char *) ptrs[b][p];
    CHECK(base != NULL, "block %d: no pointer for process %d", b, p);
    if (base == NULL) continue;

    gmr_t *first = gmr_lookup(base, p);
    gmr_t *last  = gmr_lookup(base + sz - 1, p);
    gmr_t *mid   = gmr_lookup(base + sz / 2, p);
    CHECK(first != NULL && first == last && first == mid, "block %d on %d: lookup of the allocation failed", b, p);
    {
      /* tiny slices live in the small window, the rest in the big one */
      const int is_small = (size_t) sz <= gmr_pool_small_max();
      gmr_t **w = is_small ? &pool_small : &pool_big;
      if (*w == NULL) *w = first;
      CHECK(first == *w, "block %d on %d: not in the expected pool window", b, p);
    }

    /* The pool pads every allocation, so this holds even if the size is a multiple of the alignment. */
    if (check_ptrs) {
      CHECK(gmr_lookup(base + sz, p) == NULL, "block %d on %d: one past the end is not rejected", b, p);
    }
  }
}

static void rma_block(int b)
{
  const int  dst = (me + 1) % nproc;
  const int  src = (me + nproc - 1) % nproc;
  const long dsz = block_size(b, dst);
  const long msz = block_size(b, me);

  /* write a pattern into my right neighbour's block (private source buffer) */
  if (dsz > 0) {
    char *buf = (char *) malloc((size_t) dsz);
    for (long i = 0; i < dsz; i++) buf[i] = (char) ((b * 31 + me * 7 + i) & 0xff);
    ARMCI_Put(buf, ptrs[b][dst], (int) dsz, dst);
    free(buf);
  }
  ARMCI_AllFence();
  ARMCI_Barrier();

  /* my own block now holds my left neighbour's pattern */
  if (msz > 0) {
    const char *mine = (const char *) ptrs[b][me];
    for (long i = 0; i < msz; i++) {
      if (mine[i] != (char) ((b * 31 + src * 7 + i) & 0xff)) { errors++; printf("[%d] block %d: bad byte %ld\n", me, b, i); break; }
    }
  }
  ARMCI_Barrier();

  /* read it back from the right neighbour */
  if (dsz > 0) {
    char *buf = (char *) malloc((size_t) dsz);
    ARMCI_Get(ptrs[b][dst], buf, (int) dsz, dst);
    for (long i = 0; i < dsz; i++) {
      if (buf[i] != (char) ((b * 31 + me * 7 + i) & 0xff)) { errors++; printf("[%d] block %d: bad byte on get %ld\n", me, b, i); break; }
    }
    free(buf);
  }
  ARMCI_Barrier();
}

/* After everything is freed, nearly the whole slab must be allocatable. */
static void whole_slab(const char *when)
{
  void *big[1024];
  const long n = (long) LIMIT - 128;                   /* 64-byte alignment slack */
  ARMCI_Malloc(big, (armci_size_t) n);
  CHECK(big[me] != NULL, "%s: could not allocate %ld bytes from an empty pool (not coalesced?)", when, n);
  if (big[me] != NULL) {
    memset(big[me], 0x5a, (size_t) n);
    CHECK(gmr_lookup((char *) big[me] + n - 1, me) != NULL, "%s: big block not found", when);
  }
  ARMCI_Free(big[me]);
}


/* ------------------------------------------------------------------------- *
 * Non-uniform sizes.  ARMCI_Malloc's size is per process, and the pool picks
 * the window (small or big) per process, so one allocation can have slices in
 * different windows, be empty on some processes, and sit on either side of
 * ARMCI_POOL_SMALL_MAX.  Each pattern gives a size to every process; for each
 * one the test checks which window each slice landed in, and that put, get,
 * accumulate and fetch-and-add work between every pair of processes.
 * ------------------------------------------------------------------------- */

#define NPAT 8

static long msize(int pat, int r)
{
  const long smax = (long) gmr_pool_small_max();
  const long tiny = 8;
  const long edge = smax > 0 ? smax : 256;           /* the largest tiny size */
  const long over = edge + 1;                        /* the smallest size that is not */
  switch (pat) {
    case 0:  return r == 0 ? tiny : 0;               /* one process, like NXTVAL's counter */
    case 1:  return r == 0 ? 0 : tiny;               /* everyone but one */
    case 2:  return r % 2 == 0 ? tiny : over;        /* tiny and big side by side */
    case 3:  return r % 2 == 0 ? edge : over;        /* exactly on the boundary */
    case 4:  switch (r % 4) { case 0: return 0; case 1: return tiny; case 2: return over; default: return edge; }
    case 5:  return 0;                               /* nobody allocates anything */
    case 6:  return tiny + (r * 2 * over) / (nproc > 1 ? nproc - 1 : 1);   /* crosses the boundary with the rank */
    default: return r % 2 == 0 ? over : tiny;
  }
}

/* Is a slice of this size on process r expected to be in the small window?
 * fill_par >= 0 means the small window of the processes with rank%2==fill_par is full. */
static int expect_small(long sz, int r, int fill_par)
{
  if (gmr_pool_small_max() == 0 || sz <= 0 || sz > (long) gmr_pool_small_max()) return 0;
  if (fill_par >= 0 && r % 2 == fill_par) return 0;
  return 1;
}

static char mixbyte(int pat, int k, int src, long i)
{
  return (char) ((pat * 53 + k * 31 + src * 7 + i) & 0xff);
}

static void mixed_case(int pat, int fill_par, gmr_t *gs, gmr_t *gb, int check_ptrs)
{
  long  sz[1024];
  void *pt[1024];

  for (int p = 0; p < nproc; p++) sz[p] = msize(pat, p);
  ARMCI_Malloc(pt, (armci_size_t) sz[me]);

  /* where did every slice land? */
  for (int p = 0; p < nproc; p++) {
    if (sz[p] == 0) { CHECK(pt[p] == NULL, "pattern %d fill %d: empty slice on %d has a pointer", pat, fill_par, p); continue; }
    char *base = (char *) pt[p];
    CHECK(base != NULL, "pattern %d fill %d: no pointer for process %d", pat, fill_par, p);
    if (base == NULL) continue;
    gmr_t *first = gmr_lookup(base, p);
    gmr_t *last  = gmr_lookup(base + sz[p] - 1, p);
    CHECK(first != NULL && first == last, "pattern %d fill %d: slice of %d (%ld bytes) not found", pat, fill_par, p, sz[p]);
    CHECK(first == (expect_small(sz[p], p, fill_par) ? gs : gb),
          "pattern %d fill %d: slice of %d (%ld bytes) is in the %s window, expected the %s one",
          pat, fill_par, p, sz[p], first == gs ? "small" : "big", expect_small(sz[p], p, fill_par) ? "small" : "big");
    /* the whole slice, and nothing more */
    CHECK(gmr_pool_range_ok(base, (size_t) sz[p], p), "pattern %d fill %d: the whole slice of %d is not accepted", pat, fill_par, p);
    CHECK(gmr_pool_range_ok(base + sz[p] - 1, 1, p), "pattern %d fill %d: the last byte of %d is not accepted", pat, fill_par, p);
    CHECK(!gmr_pool_range_ok(base, (size_t) sz[p] + 1, p), "pattern %d fill %d: one byte too many on %d is accepted", pat, fill_par, p);
    CHECK(!gmr_pool_range_ok(base + sz[p] - 1, 2, p), "pattern %d fill %d: a transfer from the last byte of %d on is accepted", pat, fill_par, p);
    CHECK(!gmr_pool_range_ok(base, (size_t) sz[p] + 64, p), "pattern %d fill %d: a transfer into what follows %d is accepted", pat, fill_par, p);
    CHECK(!gmr_pool_range_ok(base + sz[p], 1, p), "pattern %d fill %d: the byte past the end of %d is accepted", pat, fill_par, p);
    if (check_ptrs) CHECK(gmr_lookup(base + sz[p], p) == NULL, "pattern %d fill %d: one past the end of %d is not rejected", pat, fill_par, p);
  }

  /* put and get between every pair: in round k, p writes to p+k */
  for (int k = 0; k < nproc; k++) {
    const int d = (me + k) % nproc, s = (me + nproc - k) % nproc;
    char *buf = NULL;
    if (sz[d] > 0) {
      buf = (char *) malloc((size_t) sz[d]);
      for (long i = 0; i < sz[d]; i++) buf[i] = mixbyte(pat, k, me, i);
      ARMCI_Put(buf, pt[d], (int) sz[d], d);
    }
    ARMCI_AllFence();
    ARMCI_Barrier();
    if (sz[me] > 0) {
      const char *mine = (const char *) pt[me];
      for (long i = 0; i < sz[me]; i++)
        if (mine[i] != mixbyte(pat, k, s, i)) { errors++; printf("[%d] pattern %d fill %d round %d: bad byte %ld after put\n", me, pat, fill_par, k, i); break; }
    }
    ARMCI_Barrier();
    if (sz[d] > 0) {
      memset(buf, 0, (size_t) sz[d]);
      ARMCI_Get(pt[d], buf, (int) sz[d], d);
      for (long i = 0; i < sz[d]; i++)
        if (buf[i] != mixbyte(pat, k, me, i)) { errors++; printf("[%d] pattern %d fill %d round %d: bad byte %ld on get\n", me, pat, fill_par, k, i); break; }
      free(buf);
    }
    ARMCI_Barrier();
  }

  /* accumulate: every process adds 1 to up to 4 longs of every slice */
  {
    long one[4] = {1, 1, 1, 1}, scale = 1;
    const int mine_n = (int) (sz[me] / 8 < 4 ? sz[me] / 8 : 4);
    if (sz[me] > 0) memset(pt[me], 0, (size_t) sz[me]);
    ARMCI_AllFence();
    ARMCI_Barrier();
    for (int d = 0; d < nproc; d++) {
      const int n = (int) (sz[d] / 8 < 4 ? sz[d] / 8 : 4);
      if (n > 0) ARMCI_Acc(ARMCI_ACC_LNG, &scale, one, pt[d], 8 * n, d);
    }
    ARMCI_AllFence();
    ARMCI_Barrier();
    for (int j = 0; j < mine_n; j++) {
      const long v = ((long *) pt[me])[j];
      CHECK(v == nproc, "pattern %d fill %d: accumulated element %d is %ld, expected %d", pat, fill_par, j, v, nproc);
    }
    ARMCI_Barrier();
  }

  /* fetch-and-add on the first long of every slice */
  {
    long out = -1;
    int  total_ok = 1;
    if (sz[me] >= 8) *(long *) pt[me] = 0;
    ARMCI_AllFence();
    ARMCI_Barrier();
    for (int d = 0; d < nproc; d++)
      if (sz[d] >= 8) {
        ARMCI_Rmw(ARMCI_FETCH_AND_ADD_LONG, &out, pt[d], 1, d);
        if (out < 0 || out >= nproc) total_ok = 0;
      }
    CHECK(total_ok, "pattern %d fill %d: fetch-and-add returned a value outside [0,%d)", pat, fill_par, nproc);
    ARMCI_AllFence();
    ARMCI_Barrier();
    if (sz[me] >= 8) CHECK(*(long *) pt[me] == nproc, "pattern %d fill %d: counter is %ld, expected %d", pat, fill_par, *(long *) pt[me], nproc);
    ARMCI_Barrier();
  }

  /* get-accumulate through the gmr interface: on a tiny window (gmr_atomics_only) this must become
   * element-wise MPI_Fetch_and_op, because osc/ucx aborts on MPI_Get_accumulate there */
  {
    long inc[4] = {1, 1, 1, 1}, out[4];
    const int mine_n = (int) (sz[me] / 8 < 4 ? sz[me] / 8 : 4);
    int ok = 1;
    if (sz[me] > 0) memset(pt[me], 0, (size_t) sz[me]);
    ARMCI_AllFence();
    ARMCI_Barrier();
    for (int d = 0; d < nproc; d++) {
      const int n = (int) (sz[d] / 8 < 4 ? sz[d] / 8 : 4);
      if (n == 0) continue;
      gmr_t *m = gmr_lookup(pt[d], d);
      gmr_get_accumulate(m, inc, out, pt[d], n, MPI_LONG, MPI_SUM, d, NULL);
      for (int j = 0; j < n; j++) if (out[j] < 0 || out[j] >= nproc) ok = 0;
    }
    CHECK(ok, "pattern %d fill %d: get-accumulate returned a value outside [0,%d)", pat, fill_par, nproc);
    ARMCI_AllFence();
    ARMCI_Barrier();
    for (int j = 0; j < mine_n; j++)
      CHECK(((long *) pt[me])[j] == nproc, "pattern %d fill %d: get-accumulate element %d is %ld, expected %d",
            pat, fill_par, j, ((long *) pt[me])[j], nproc);
    ARMCI_Barrier();

    /* read through get-accumulate(NO_OP) */
    for (int d = 0; d < nproc; d++) {
      const int n = (int) (sz[d] / 8 < 4 ? sz[d] / 8 : 4);
      if (n == 0) continue;
      gmr_get_accumulate(gmr_lookup(pt[d], d), inc, out, pt[d], n, MPI_LONG, MPI_NO_OP, d, NULL);
      for (int j = 0; j < n; j++) CHECK(out[j] == nproc, "pattern %d fill %d: NO_OP read gave %ld, expected %d", pat, fill_par, out[j], nproc);
    }
    ARMCI_Barrier();

    /* swap: one writer per target */
    {
      const int d = (me + 1) % nproc, src = (me + nproc - 1) % nproc;
      long val = 1000 + me, old = -1;
      if (sz[d] >= 8) gmr_get_accumulate(gmr_lookup(pt[d], d), &val, &old, pt[d], 1, MPI_LONG, MPI_REPLACE, d, NULL);
      if (sz[d] >= 8) CHECK(old == nproc, "pattern %d fill %d: swap returned %ld, expected %d", pat, fill_par, old, nproc);
      ARMCI_AllFence();
      ARMCI_Barrier();
      if (sz[me] >= 8) CHECK(*(long *) pt[me] == 1000 + src, "pattern %d fill %d: swapped value is %ld, expected %d", pat, fill_par, *(long *) pt[me], 1000 + src);
      ARMCI_Barrier();
    }
  }

  ARMCI_Free(pt[me]);
  for (int p = 0; p < nproc; p++)
    if (sz[p] > 0) CHECK(!gmr_pool_range_ok(pt[p], 1, p), "pattern %d fill %d: a transfer into the freed slice of %d is accepted", pat, fill_par, p);
  if (check_ptrs) {
    for (int p = 0; p < nproc; p++)
      if (sz[p] > 0) CHECK(gmr_lookup(pt[p], p) == NULL, "pattern %d fill %d: freed slice of %d is still found", pat, fill_par, p);
  }
}

static void mixed_sizes(int check_ptrs)
{
  const size_t smax = gmr_pool_small_max();
  gmr_t *gs = NULL, *gb = NULL;

  /* the two windows, when nothing else is allocated */
  {
    void *a[1024], *b[1024];
    ARMCI_Malloc(a, (armci_size_t) 8);
    ARMCI_Malloc(b, (armci_size_t) (smax + 4096));
    gb = gmr_lookup(b[me], me);
    gs = smax > 0 ? gmr_lookup(a[me], me) : NULL;
    CHECK(gb != NULL && (smax == 0 || (gs != NULL && gs != gb)), "could not tell the small and big windows apart");
    /* the small window only runs fetch-and-op natively; the big one takes every atomic */
    CHECK(gb != NULL && !gmr_atomics_only(gb), "the big window is marked atomics-only");
    CHECK(smax == 0 || (gs != NULL && gmr_atomics_only(gs)), "the small window is not marked atomics-only");
    ARMCI_Free(b[me]);
    ARMCI_Free(a[me]);
  }

  /* fill_par: -1 = the small window is empty everywhere; 0 or 1 = it is full on
   * the even or on the odd processes only, so those spill into the big window
   * while the others do not. */
  for (int fill_par = -1; fill_par <= 1; fill_par++) {
    if (fill_par >= 0 && (smax == 0 || nproc < 2)) continue;

    size_t nfill = 0;
    void **fill = NULL;
    if (fill_par >= 0) {
      /* Allocate (collectively) until the small window of every process with
       * rank%2 == fill_par is completely full: first full-size tiny slices, then
       * 1-byte ones, which also take up the hole left at the end, until the
       * first allocation that spills into the big window.  The others pass 0. */
      const size_t maxfill = gmr_pool_small_size() / 64 + 64;
      fill = (void **) malloc(maxfill * sizeof(void *));
      int phase = 0;          /* 0: slices of the largest tiny size; 1: 1-byte slices; 2: full */
      int spilled = 0;
      for (;;) {
        void *tmp[1024];
        const int filling = me % 2 == fill_par;
        ARMCI_Malloc(tmp, (armci_size_t) (filling ? (phase == 0 ? smax : 1) : 0));
        CHECK(nfill < maxfill, "fill %d: the small window of %d does not fill up", fill_par, me);
        if (nfill >= maxfill) break;
        fill[nfill++] = tmp[me];
        if (tmp[me] != NULL && gmr_lookup(tmp[me], me) == gb) {
          spilled++;
          if (phase == 0) phase = 1;          /* the largest slice no longer fits: use up the rest */
          else            phase = 2;          /* even 1 byte (the smallest block) no longer fits */
        }
        int pending = filling && phase < 2, any = 0;
        MPI_Allreduce(&pending, &any, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
        if (!any) break;
      }
      if (me % 2 != fill_par) CHECK(spilled == 0, "fill %d: process %d allocated nothing but has spilled slices", fill_par, me);
    }

    for (int pat = 0; pat < NPAT; pat++) mixed_case(pat, fill_par, gs, gb, check_ptrs);

    for (size_t i = nfill; i-- > 0; ) ARMCI_Free(fill[i]);
    free(fill);
  }

  /* Nothing leaked from the small window: it can be filled again without spilling. */
  if (smax > 0) {
    const size_t rounded = (smax + 1 + 63) & ~(size_t) 63;     /* one byte of padding, then 64-byte alignment */
    const size_t n = gmr_pool_small_size() / rounded - 1;
    void **many = (void **) malloc(n * sizeof(void *));
    int spilled = 0;
    for (size_t i = 0; i < n; i++) {
      void *tmp[1024];
      ARMCI_Malloc(tmp, (armci_size_t) smax);
      many[i] = tmp[me];
      if (gmr_lookup(tmp[me], me) != gs) spilled++;
    }
    CHECK(spilled == 0, "after the mixed-size tests %d of %lu tiny slices do not fit in the small window (leak)", spilled, (unsigned long) n);
    for (size_t i = n; i-- > 0; ) ARMCI_Free(many[i]);
    free(many);
  }
  whole_slab("after mixed sizes");
}

int main(int argc, char **argv)
{
  MPI_Init(&argc, &argv);
  MPI_Comm_rank(MPI_COMM_WORLD, &me);
  MPI_Comm_size(MPI_COMM_WORLD, &nproc);

  if (nproc > 1024) { MPI_Abort(MPI_COMM_WORLD, 1); }

  /* Pool mode, enabled the supported way: a limit set before ARMCI_Init. */
  setenv("ARMCI_GMR_LOOKUP", "pool", 1);
  setenv("ARMCI_CHECK_POINTERS", "1", 0);
  unsetenv("ARMCI_SHM_LIMIT");
  ARMCI_Set_shm_limit(LIMIT);
  const int check_ptrs = atoi(getenv("ARMCI_CHECK_POINTERS"));

  ARMCI_Init();

  if (me == 0) printf("Starting ARMCI gmr_pool test with %d processes\n", nproc);

  CHECK(strcmp(gmr_registry_name(), "pool") == 0, "pool mode is not active (registry is \"%s\")", gmr_registry_name());

  /* A private buffer is never in the pool. */
  {
    char priv[16];
    CHECK(gmr_lookup(priv, me) == NULL, "a stack buffer was found in the pool");
  }

  for (int b = 0; b < NBLOCKS; b++) alloc_block(b);
  for (int b = 0; b < NBLOCKS; b++) { check_block(b, check_ptrs); rma_block(b); }

  /* The blocks of one process must not overlap. */
  for (int p = 0; p < nproc; p++) {
    for (int a = 0; a < NBLOCKS; a++) {
      for (int c = a + 1; c < NBLOCKS; c++) {
        const long sa = block_size(a, p), sc = block_size(c, p);
        if (sa == 0 || sc == 0) continue;
        const uintptr_t la = (uintptr_t) ptrs[a][p], lc = (uintptr_t) ptrs[c][p];
        CHECK(la + (uintptr_t) sa <= lc || lc + (uintptr_t) sc <= la, "blocks %d and %d overlap on process %d", a, c, p);
      }
    }
  }

  /* 1. LIFO */
  for (int b = NBLOCKS - 1; b >= 0; b--) ARMCI_Free(ptrs[b][me]);
  if (check_ptrs) {
    for (int p = 0; p < nproc; p++)
      if (block_size(0, p) > 0) CHECK(gmr_lookup(ptrs[0][p], p) == NULL, "freed block 0 on %d is still found", p);
  } else {
    for (int p = 0; p < nproc; p++)
      if (block_size(0, p) > 0) CHECK(gmr_lookup(ptrs[0][p], p) != NULL, "freed memory is outside the pool window on %d", p);
  }
  whole_slab("after LIFO free");

  /* 2. Evens first, then odds. */
  for (int b = 0; b < NBLOCKS; b++) alloc_block(b);
  for (int b = 0; b < NBLOCKS; b += 2) ARMCI_Free(ptrs[b][me]);
  for (int b = 1; b < NBLOCKS; b += 2) ARMCI_Free(ptrs[b][me]);
  whole_slab("after interleaved free");

  /* 3. Odds first (backwards), then evens (backwards), with new allocations
   *    reusing the holes in between. */
  for (int b = 0; b < NBLOCKS; b++) alloc_block(b);
  for (int b = NBLOCKS - 1; b >= 0; b--) if (b % 2) ARMCI_Free(ptrs[b][me]);
  for (int b = 1; b < NBLOCKS; b += 2) { alloc_block(b); check_block(b, check_ptrs); }
  for (int b = NBLOCKS - 1; b >= 0; b--) ARMCI_Free(ptrs[b][me]);
  whole_slab("after reuse of holes");

  /* Subgroup allocations: the even and the odd processes allocate separately
   * (the pool window still spans everyone). */
  if (nproc > 1) {
    ARMCI_Group g_world, g_new;
    int grp_me, grp_nproc;
    void *gp[1024];

    ARMCI_Group_get_world(&g_world);
    ARMCIX_Group_split(&g_world, me % 2, me, &g_new);
    ARMCI_Group_rank(&g_new, &grp_me);
    ARMCI_Group_size(&g_new, &grp_nproc);

    ARMCI_Malloc_group(gp, 256 + 64 * me, &g_new);
    CHECK(gp[grp_me] != NULL, "subgroup allocation returned NULL");
    for (int i = 0; i < grp_nproc; i++) {
      const int world_rank = 2 * i + (me % 2);          /* members are me%2, me%2+2, ... */
      CHECK(gmr_lookup(gp[i], world_rank) != NULL, "subgroup allocation %d not found", i);
    }
    ARMCI_Free_group(gp[grp_me], &g_new);
    ARMCI_Group_free(&g_new);
    whole_slab("after subgroup free");
  }

  /* The small window: a counter (like NXTVAL's, on process 0 only) is in a
   * different window than a big array, and when the small window fills up
   * the tiny allocations spill into the big one. */
  if (gmr_pool_small_max() > 0) {
    void *ctr[1024], *arr[1024];
    ARMCI_Malloc(ctr, me == 0 ? 8 : 0);
    ARMCI_Malloc(arr, 4096);
    gmr_t *gc = gmr_lookup(ctr[0], 0);
    gmr_t *ga = gmr_lookup(arr[0], 0);
    CHECK(gc != NULL && ga != NULL, "counter or array not found");
    CHECK(gc != ga, "the counter is in the same window as a big array");

    long *c = (long *) ctr[0];
    if (me == 0) *c = 0;
    ARMCI_Barrier();
    long out, one = 1;
    ARMCI_Rmw(ARMCI_FETCH_AND_ADD_LONG, &out, c, (int) one, 0);
    ARMCI_Barrier();
    if (me == 0) CHECK(*c == nproc, "counter is %ld, expected %d", *c, nproc);
    ARMCI_Barrier();

    const size_t n = gmr_pool_small_size() / gmr_pool_small_max() + 16;   /* more than the small window holds */
    void **many = (void **) malloc(n * sizeof(void *));
    int in_big = 0;
    for (size_t i = 0; i < n; i++) {
      void *tmp[1024];
      ARMCI_Malloc(tmp, (armci_size_t) gmr_pool_small_max());
      many[i] = tmp[me];
      CHECK(gmr_lookup(tmp[me], me) != NULL, "tiny allocation %lu not found", (unsigned long) i);
      if (gmr_lookup(tmp[me], me) == ga) in_big++;
    }
    CHECK(in_big > 0, "the small window never filled up: no spill into the big window");
    for (size_t i = n; i-- > 0; ) ARMCI_Free(many[i]);
    free(many);
    ARMCI_Free(arr[me]);
    ARMCI_Free(ctr[me]);
    whole_slab("after small allocations");
  }

  mixed_sizes(check_ptrs);

  long total_errors = 0;
  MPI_Allreduce(&errors, &total_errors, 1, MPI_LONG, MPI_SUM, MPI_COMM_WORLD);
  if (me == 0) {
    if (total_errors == 0) printf(" + PASSED\n");
    else                   printf(" + FAILED: %ld errors\n", total_errors);
  }

  ARMCI_Finalize();
  MPI_Finalize();

  return total_errors == 0 ? 0 : 1;
}
