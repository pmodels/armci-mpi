/*
 * Copyright (C) 2026. See COPYRIGHT in top-level directory.
 */

/** Multithreaded test of the address -> window lookup (gmr_lookup).
  *
  * Worker threads hammer gmr_lookup() with addresses inside a set of stable
  * windows and with private buffers while the main thread concurrently
  * creates and frees other windows (which rebuilds the lookup index).  Run it
  * under ThreadSanitizer to check the locking.
  */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#include <mpi.h>
#include <armci.h>
#include <armciconf.h>

#ifdef HAVE_PTHREADS

#include <pthread.h>
#include <gmr.h>

#define NSTABLE   40
#define NTHREADS  4
#define NLOOKUPS  150000
#define NCHURN    60

static int    me, nproc;
static void **stable[NSTABLE];
static long   stable_size[NSTABLE][64];
static gmr_t *stable_id[NSTABLE][64];   /* per process: in pool mode a window's slices can be in different gmr_t */
static long   thread_errors[NTHREADS];

static long slice_size(int w, int r)
{
  return 32 + ((w * 131 + r * 17 + 7) % 900);
}

static void *worker(void *arg)
{
  const int t = (int) (intptr_t) arg;
  unsigned s = 977u * (unsigned) (t + 1) + (unsigned) me;
  char *priv = malloc(4096);

  for (long i = 0; i < NLOOKUPS; i++) {
    s = s * 1103515245u + 12345u;
    const unsigned r = s >> 8;
    const int w = (int) (r % NSTABLE);
    const int p = (int) ((r >> 8) % (unsigned) nproc);

    if (r & 1) {
      /* an address strictly inside a stable window */
      const long size = stable_size[w][p];
      const long off  = (long) ((r >> 4) % (unsigned long) size);
      gmr_t *g = gmr_lookup((char *) stable[w][p] + off, p);
      if (g != stable_id[w][p]) thread_errors[t]++;
    } else {
      /* a private buffer is never in a window */
      gmr_t *g = gmr_lookup(priv + (r % 4096), p);
      if (g != NULL) thread_errors[t]++;
    }
  }

  free(priv);
  return NULL;
}

int main(int argc, char **argv)
{
  int provided;
  MPI_Init_thread(&argc, &argv, MPI_THREAD_MULTIPLE, &provided);
  if (provided < MPI_THREAD_MULTIPLE) {
    printf("MPI_THREAD_MULTIPLE not available; skipping\n");
    MPI_Finalize();
    return 0;
  }
  ARMCI_Init_thread(MPI_THREAD_MULTIPLE);

  MPI_Comm_rank(MPI_COMM_WORLD, &me);
  MPI_Comm_size(MPI_COMM_WORLD, &nproc);
  if (nproc > 64) { printf("too many processes\n"); MPI_Abort(MPI_COMM_WORLD, 1); }

  if (me == 0) printf("Starting ARMCI threaded gmr_lookup test with %d processes\n", nproc);

  for (int w = 0; w < NSTABLE; w++) {
    stable[w] = malloc(sizeof(void *) * (size_t) nproc);
    for (int r = 0; r < nproc; r++) stable_size[w][r] = slice_size(w, r);
    ARMCI_Malloc(stable[w], (armci_size_t) stable_size[w][me]);
    for (int p = 0; p < nproc; p++) {
      stable_id[w][p] = gmr_lookup(stable[w][p], p);
      if (stable_id[w][p] == NULL && stable_size[w][p] > 0) { printf("not found\n"); MPI_Abort(MPI_COMM_WORLD, 1); }
    }
  }
  ARMCI_Barrier();

  pthread_t th[NTHREADS];
  for (int t = 0; t < NTHREADS; t++) pthread_create(&th[t], NULL, worker, (void *) (intptr_t) t);

  /* Concurrent churn: collective create/free of other windows. */
  for (int c = 0; c < NCHURN; c++) {
    void **b = malloc(sizeof(void *) * (size_t) nproc);
    ARMCI_Malloc(b, (armci_size_t) (64 + 8 * c));
    ARMCI_Free(b[me]);
    free(b);
  }

  for (int t = 0; t < NTHREADS; t++) pthread_join(th[t], NULL);

  long errors = 0;
  for (int t = 0; t < NTHREADS; t++) errors += thread_errors[t];

  ARMCI_Barrier();
  for (int w = 0; w < NSTABLE; w++) { ARMCI_Free(stable[w][me]); free(stable[w]); }

  long total = 0;
  MPI_Allreduce(&errors, &total, 1, MPI_LONG, MPI_SUM, MPI_COMM_WORLD);
  if (me == 0) {
    if (total == 0) printf(" + PASSED\n");
    else            printf(" + FAILED: %ld errors\n", total);
  }

  ARMCI_Finalize();
  MPI_Finalize();
  return total == 0 ? 0 : 1;
}

#else /* !HAVE_PTHREADS */

int main(int argc, char **argv)
{
  MPI_Init(&argc, &argv);
  printf("no pthreads; skipping\n");
  MPI_Finalize();
  return 0;
}

#endif
