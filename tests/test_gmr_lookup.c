/*
 * Copyright (C) 2026. See COPYRIGHT in top-level directory.
 */

/** Test of the address -> window lookup (gmr_lookup).
  *
  * Creates and frees many windows of irregular sizes (including zero-sized
  * slices on some processes) in a pseudo-random but process-consistent order.
  * After every change, gmr_lookup() is checked against a brute-force oracle
  * for addresses at and around the edges of every window, for random
  * addresses, and for private (non-window) buffers, on every target process.
  * Finally it does a little real RMA to an interior address of each window.
  *
  * With ARMCI_GMR_LOOKUP=pool (and a shm limit) every allocation lives in one
  * window, so all of them must resolve to the same gmr_t instead of distinct
  * ones; everything else is checked the same way.  The pool only rejects an
  * address that is inside its window but not inside a live allocation if
  * ARMCI_CHECK_POINTERS=1, so the test turns that on for itself in pool mode.
  */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>

#include <mpi.h>
#include <armci.h>
#include <gmr.h>
#include <gmr_registry.h>

#define MAX_WINDOWS 400
#define ROUNDS      60

typedef struct {
  void **bases;   /* per process (world rank) base address, NULL if empty */
  long  *sizes;   /* per process slice size                               */
  int    live;
  gmr_t **ids;    /* per process: the gmr_t that gmr_lookup returns for the slice (in pool mode
                   * a window's slices can be in different gmr_t: the big and the small window) */
} win_t;

static int  me, nproc;
static win_t wins[MAX_WINDOWS];
static int  nwins = 0;
static long checks = 0, errors = 0;
static int  single_window = 0;   /* pool mode: allocations are in the big or the small window */

/* identical on every process so that collective calls match */
static unsigned rng_state = 12345u;
static unsigned rng(void)
{
  rng_state = rng_state * 1103515245u + 12345u;
  return (rng_state >> 8) & 0xffffffu;
}

static long slice_size(int w, int r)
{
  if ((w * 7 + r * 3) % 5 == 0) return 0;
  return 16 + ((w * 131 + r * 17) % 1000);
}

static int window_nonempty(int w)
{
  for (int r = 0; r < nproc; r++) if (slice_size(w, r) > 0) return 1;
  return 0;
}

/* Brute force: which live window contains addr on process p (-1: none, -2: more than one)? */
static int oracle(uintptr_t addr, int p)
{
  int found = -1;
  for (int w = 0; w < nwins; w++) {
    if (!wins[w].live || wins[w].sizes[p] <= 0) continue;
    const uintptr_t lo = (uintptr_t) wins[w].bases[p];
    const uintptr_t hi = lo + (uintptr_t) wins[w].sizes[p];
    if (addr >= lo && addr < hi) found = (found == -1) ? w : -2;
  }
  return found;
}

static void check_point(uintptr_t addr, int p, const char *what)
{
  const int expect = oracle(addr, p);
  gmr_t *got = gmr_lookup((void *) addr, p);
  checks++;

  if (expect == -2) {
    printf("[%d] windows overlap on process %d at %p (%s): unexpected\n", me, p, (void *) addr, what);
    errors++;
  } else if (expect == -1) {
    if (got != NULL) {
      printf("[%d] %s: addr %p proc %d: expected no window, got %p\n", me, what, (void *) addr, p, (void *) got);
      errors++;
    }
  } else if (got != wins[expect].ids[p]) {
    printf("[%d] %s: addr %p proc %d: expected window %d (%p), got %p\n",
           me, what, (void *) addr, p, expect, (void *) wins[expect].ids[p], (void *) got);
    errors++;
  }
}

/* Learn which gmr_t each live window maps to, and check the ids are distinct
 * (or, in pool mode, no more than two in all: the big and the small window). */
static void refresh_ids(void)
{
  gmr_t *distinct[4]; int ndistinct = 0;   /* pool mode: at most two (big and small window) */
  gmr_t *first[MAX_WINDOWS];               /* the gmr_t of the first non-empty slice of each window */

  for (int w = 0; w < nwins; w++) {
    first[w] = NULL;
    if (!wins[w].live) continue;
    for (int p = 0; p < nproc; p++) {
      wins[w].ids[p] = NULL;
      if (wins[w].sizes[p] <= 0) continue;
      gmr_t *g = gmr_lookup(wins[w].bases[p], p);
      if (g == NULL) {
        printf("[%d] window %d proc %d: base %p not found\n", me, w, p, wins[w].bases[p]);
        errors++;
        continue;
      }
      wins[w].ids[p] = g;
      if (first[w] == NULL) first[w] = g;
      else if (first[w] != g && !single_window) {
        printf("[%d] window %d: procs disagree on gmr_t (%p vs %p)\n", me, w, (void *) first[w], (void *) g);
        errors++;
      }
      if (single_window) {
        int k = 0;
        while (k < ndistinct && distinct[k] != g) k++;
        if (k == ndistinct && ndistinct < 4) distinct[ndistinct++] = g;
        if (ndistinct > 2) { printf("[%d] pool mode has more than two gmr_t\n", me); errors++; ndistinct = 2; }
      }
    }
    if (!single_window) {
      for (int v = 0; v < w; v++) {
        if (first[v] != NULL && first[w] != NULL && first[v] == first[w]) {
          printf("[%d] windows %d and %d share a gmr_t\n", me, v, w);
          errors++;
        }
      }
    }
  }
}

static void verify(const char *when)
{
  static char *priv[8];
  static int   have_priv = 0;
  if (!have_priv) {
    for (int i = 0; i < 8; i++) priv[i] = malloc(64 + 997 * (size_t) i);
    have_priv = 1;
  }

  refresh_ids();

  /* Probe the edges of every window we ever created, live or freed.  A freed
   * window's addresses must stop resolving (unless the memory was reused by a
   * live window, which the oracle accounts for); this catches a stale index. */
  for (int w = 0; w < nwins; w++) {
    if (wins[w].bases == NULL) continue;
    for (int p = 0; p < nproc; p++) {
      const long size = wins[w].sizes[p];
      if (size <= 0) continue;
      const uintptr_t lo = (uintptr_t) wins[w].bases[p];
      check_point(lo - 1,            p, when);
      check_point(lo,                p, when);
      check_point(lo + 1,            p, when);
      check_point(lo + (uintptr_t) size / 2, p, when);
      check_point(lo + (uintptr_t) size - 1, p, when);
      check_point(lo + (uintptr_t) size,     p, when);
      check_point(lo + (uintptr_t) size + 1, p, when);
    }
  }

  /* random addresses near windows, and private buffers, on every process */
  for (int p = 0; p < nproc; p++) {
    for (int i = 0; i < 200 && nwins > 0; i++) {
      const int w = (int) (rng() % (unsigned) nwins);
      if (!wins[w].live || wins[w].sizes[p] <= 0) continue;
      const uintptr_t lo = (uintptr_t) wins[w].bases[p];
      check_point(lo + (rng() % 4096) - 2048, p, when);
    }
    for (int i = 0; i < 8; i++) {
      check_point((uintptr_t) priv[i], p, when);
      check_point((uintptr_t) (priv[i] + 63), p, when);
    }
    int local = 0;
    check_point((uintptr_t) &local, p, when);
    check_point((uintptr_t) &nwins, p, when);
    check_point(0, p, when);
    check_point(UINTPTR_MAX, p, when);
  }
}

static void do_alloc(int w)
{
  wins[w].bases = malloc(sizeof(void *) * (size_t) nproc);
  wins[w].sizes = malloc(sizeof(long)   * (size_t) nproc);
  for (int r = 0; r < nproc; r++) wins[w].sizes[r] = slice_size(w, r);
  ARMCI_Malloc(wins[w].bases, (armci_size_t) wins[w].sizes[me]);
  wins[w].live = 1;
  wins[w].ids  = calloc((size_t) nproc, sizeof(gmr_t *));
  /* a zero-sized slice reports a NULL base; make sure ARMCI agrees */
  for (int r = 0; r < nproc; r++) {
    if (wins[w].sizes[r] == 0 && wins[w].bases[r] != NULL) {
      printf("[%d] window %d proc %d: zero-size slice has base %p\n", me, w, r, wins[w].bases[r]);
      errors++;
    }
  }
}

static void do_free(int w)
{
  ARMCI_Free(wins[w].bases[me]);
  wins[w].live = 0;
}

int main(int argc, char **argv)
{
  MPI_Init(&argc, &argv);

  /* Pool mode only reports "not in a live allocation" if asked to. */
  {
    const char *method = getenv("ARMCI_GMR_LOOKUP");
    if (method != NULL && strcasecmp(method, "pool") == 0) setenv("ARMCI_CHECK_POINTERS", "1", 0);
  }

  ARMCI_Init();

  MPI_Comm_rank(MPI_COMM_WORLD, &me);
  MPI_Comm_size(MPI_COMM_WORLD, &nproc);

  single_window = (strcmp(gmr_registry_name(), "pool") == 0);
  if (single_window) {
    const char *chk = getenv("ARMCI_CHECK_POINTERS");
    if (chk != NULL && atoi(chk) == 0) {   /* the user asked for no check: misses inside the pool are not promised */
      if (me == 0) printf("SKIP: pool mode needs ARMCI_CHECK_POINTERS=1\n");
      ARMCI_Finalize();
      MPI_Finalize();
      return 77;
    }
  }

  if (me == 0) printf("Starting ARMCI gmr_lookup test with %d processes\n", nproc);

  /* Nothing allocated yet: every lookup misses. */
  verify("empty");

  int next_w = 0;
  for (int round = 0; round < ROUNDS; round++) {
    const int do_free_now = (rng() % 3 == 0);
    const int burst = 1 + (int) (rng() % 12);

    for (int b = 0; b < burst; b++) {
      int nlive = 0;
      for (int w = 0; w < nwins; w++) nlive += wins[w].live;

      if (do_free_now && nlive > 0) {
        int pick = (int) (rng() % (unsigned) nlive);
        for (int w = 0; w < nwins; w++) {
          if (wins[w].live && pick-- == 0) { do_free(w); break; }
        }
      } else if (nwins < MAX_WINDOWS) {
        while (next_w < MAX_WINDOWS && !window_nonempty(next_w)) {
          /* skip indices whose windows would be empty everywhere (no window is created) */
          wins[nwins].live = 0; wins[nwins].bases = NULL; wins[nwins].sizes = NULL;
          nwins++; next_w++;
        }
        if (next_w < MAX_WINDOWS && nwins < MAX_WINDOWS) {
          /* window index == next_w == nwins by construction */
          do_alloc(nwins);
          nwins++; next_w++;
        }
      }
    }

    verify("churn");
  }

  /* Real RMA to an interior address of every live window. */
  ARMCI_Barrier();
  {
    int *src = malloc(sizeof(int));
    for (int w = 0; w < nwins; w++) {
      if (!wins[w].live) continue;
      const int target = (me + 1) % nproc;
      const long size  = wins[w].sizes[target];
      if (size < (long) (2 * sizeof(int))) continue;
      const long off = (size / 2) & ~((long) sizeof(int) - 1);
      *src = 0x5000 + w;
      ARMCI_Put(src, (char *) wins[w].bases[target] + off, sizeof(int), target);
    }
    ARMCI_AllFence();
    ARMCI_Barrier();
    for (int w = 0; w < nwins; w++) {
      if (!wins[w].live) continue;
      const int writer = (me + nproc - 1) % nproc;
      const long size  = wins[w].sizes[me];
      if (size < (long) (2 * sizeof(int))) continue;
      const long off = (size / 2) & ~((long) sizeof(int) - 1);
      ARMCI_Access_begin(wins[w].bases[me]);
      int got;
      memcpy(&got, (char *) wins[w].bases[me] + off, sizeof(int)); /* the window base need not be int-aligned */
      ARMCI_Access_end(wins[w].bases[me]);
      (void) writer;
      if (got != 0x5000 + w) {
        printf("[%d] window %d: RMA wrote %x, expected %x\n", me, w, got, 0x5000 + w);
        errors++;
      }
    }
    free(src);
  }
  ARMCI_Barrier();

  /* Free everything that is left; all lookups must then miss. */
  for (int w = 0; w < nwins; w++) if (wins[w].live) do_free(w);
  verify("all freed");

  long total_errors = 0, total_checks = 0;
  MPI_Allreduce(&errors, &total_errors, 1, MPI_LONG, MPI_SUM, MPI_COMM_WORLD);
  MPI_Allreduce(&checks, &total_checks, 1, MPI_LONG, MPI_SUM, MPI_COMM_WORLD);

  if (me == 0) {
    if (total_errors == 0) printf(" + PASSED (%ld lookups checked, %d windows created)\n", total_checks, nwins);
    else                   printf(" + FAILED: %ld errors in %ld lookups\n", total_errors, total_checks);
  }

  ARMCI_Finalize();
  MPI_Finalize();

  return total_errors == 0 ? 0 : 1;
}
