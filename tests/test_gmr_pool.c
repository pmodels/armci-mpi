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
