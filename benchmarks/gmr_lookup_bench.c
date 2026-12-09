/*
 * Copyright (C) 2010. See COPYRIGHT in top-level directory.
 */

/** Benchmark of the address -> window lookup (gmr_lookup) and of small puts.
  *
  * Allocates N windows, then measures, per call, the latency of
  *   - a hit on the newest window(s)      (the typical NWChem hot set),
  *   - a hit on the oldest window,
  *   - a miss on a private buffer         (e.g. the source of a put),
  * with warm caches and with the caches flushed before every call (to model
  * BLAS or other compute evicting everything between ARMCI calls).  It also
  * times a blocking 8-byte ARMCI_Put to the newest window the same way.
  *
  * Usage: mpiexec -n 2 gmr_lookup_bench [nwindows [flush_MiB [samples]]]
  *
  * The lookup cases use only ARMCI_Malloc and gmr_lookup, so the same source
  * can be built against any version of the library for comparison.
  */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

#include <mpi.h>
#include <armci.h>
#include <gmr.h>

#define WIN_BYTES 4096

static volatile char sink;

/* MPI_Wtime and CLOCK_MONOTONIC have only ~1 us resolution on some systems
 * (e.g. macOS); use the finest clock available. */
static inline double now(void)
{
#if defined(__APPLE__)
  return 1e-9 * (double) clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double) ts.tv_sec + 1e-9 * (double) ts.tv_nsec;
#endif
}

/* Warm-cache cases are tens of ns, comparable to the clock itself, so they
 * time WARM_BATCH back-to-back calls and report the per-call average. */
#define WARM_BATCH 64

static void flush_caches(volatile char *buf, size_t bytes)
{
  for (size_t i = 0; i < bytes; i += 64) buf[i] = (char) (buf[i] + 1);
  sink = buf[bytes / 2];
}

static int cmp_double(const void *a, const void *b)
{
  const double x = *(const double *) a, y = *(const double *) b;
  return (x > y) - (x < y);
}

static void report(const char *name, double *t, int n, double overhead)
{
  qsort(t, (size_t) n, sizeof(double), cmp_double);
  double sum = 0.0;
  for (int i = 0; i < n; i++) sum += t[i];
  const double med = t[n / 2] - overhead;
  const double p90 = t[(int) (0.9 * n)] - overhead;
  printf("  %-44s median %9.1f ns   p90 %9.1f ns   mean %9.1f ns\n",
         name, 1e9 * (med > 0 ? med : 0), 1e9 * (p90 > 0 ? p90 : 0), 1e9 * (sum / n - overhead));
}

int main(int argc, char **argv)
{
  MPI_Init(&argc, &argv);
  ARMCI_Init();

  int me, nproc;
  MPI_Comm_rank(MPI_COMM_WORLD, &me);
  MPI_Comm_size(MPI_COMM_WORLD, &nproc);

  const int    nwin    = (argc > 1) ? atoi(argv[1]) : 100;
  const size_t flushmb = (argc > 2) ? (size_t) atoi(argv[2]) : 64;
  const int    samples = (argc > 3) ? atoi(argv[3]) : 1000;
  const size_t flushsz = flushmb << 20;

  void ***bases = malloc(sizeof(void **) * (size_t) nwin);
  for (int w = 0; w < nwin; w++) {
    bases[w] = malloc(sizeof(void *) * (size_t) nproc);
    ARMCI_Malloc(bases[w], WIN_BYTES);
  }
  ARMCI_Barrier();

  if (me == 0) {
    volatile char *flushbuf = malloc(flushsz);
    memset((void *) flushbuf, 1, flushsz);
    char *priv = malloc(8192);
    memset(priv, 0, 8192);
    double *t = malloc(sizeof(double) * (size_t) samples);

    printf("gmr_lookup benchmark: %d windows, %d processes, flush buffer %zu MiB, %d samples\n",
           nwin, nproc, flushmb, samples);

    /* cost of reading the clock twice */
    for (int i = 0; i < samples; i++) {
      const double a = now();
      const double b = now();
      t[i] = b - a;
    }
    qsort(t, (size_t) samples, sizeof(double), cmp_double);
    const double overhead = t[samples / 2];
    printf("  (timer overhead %.1f ns subtracted)\n", 1e9 * overhead);

    const int procs[2] = { 0, (nproc > 1) ? 1 : 0 };
    for (int pi = 0; pi < 2; pi++) {
      const int p = procs[pi];
      if (pi == 1 && procs[1] == procs[0]) break;
      printf("target process %d (%s):\n", p, p == me ? "self" : "remote");

      for (int cold = 0; cold < 2; cold++) {
        const char *c = cold ? "cold" : "warm";
        char name[128];
        gmr_t *r = NULL;

        /* One sample: a single call when cold, WARM_BATCH back-to-back calls
         * (reported per call) when warm.  EXPECT_HIT checks the result. */
#define BENCH_LOOKUP(NAME, ADDR_EXPR, EXPECT_HIT)                                 \
        do {                                                                      \
          const int batch = cold ? 1 : WARM_BATCH;                                \
          for (int i = 0; i < samples; i++) {                                     \
            if (cold) flush_caches(flushbuf, flushsz);                            \
            const double a = now();                                               \
            for (int k = 0; k < batch; k++) {                                     \
              const int j = i + k; (void) j;                                      \
              void *addr = (ADDR_EXPR);                                           \
              r = gmr_lookup(addr, p);                                            \
              sink = (char) (intptr_t) r;                                         \
            }                                                                     \
            const double b = now();                                               \
            if (((r != NULL) != (EXPECT_HIT))) { printf("unexpected result\n"); MPI_Abort(MPI_COMM_WORLD, 1); } \
            t[i] = (b - a) / batch;                                               \
          }                                                                       \
          snprintf(name, sizeof(name), "%s, %s", (NAME), c);                      \
          report(name, t, samples, overhead / batch);                             \
        } while (0)

        BENCH_LOOKUP("hit, newest 3 windows",  (char *) bases[nwin - 1 - (j % (nwin < 3 ? nwin : 3))][p] + 100, 1);
        BENCH_LOOKUP("hit, oldest window",     (char *) bases[0][p] + 100, 1);
        BENCH_LOOKUP("miss, private buffer",   priv + (j % 4096), 0);
#undef BENCH_LOOKUP
      }
    }

    /* end to end: blocking 8-byte put to the newest window of the last process */
    if (nproc > 1) {
      const int tgt = nproc - 1;
      long v = 42;
      printf("ARMCI_Put 8 bytes, newest window, target %d:\n", tgt);
      for (int cold = 0; cold < 2; cold++) {
        for (int i = 0; i < samples; i++) {
          if (cold) flush_caches(flushbuf, flushsz);
          const double a = now();
          ARMCI_Put(&v, (char *) bases[nwin - 1][tgt] + 64, sizeof(v), tgt);
          const double b = now();
          t[i] = b - a;
        }
        report(cold ? "put, cold" : "put, warm", t, samples, overhead);
      }
    }

    free(t);
    free(priv);
    free((void *) flushbuf);
  }

  ARMCI_Barrier();
  for (int w = 0; w < nwin; w++) {
    ARMCI_Free(bases[w][me]);
    free(bases[w]);
  }
  free(bases);

  ARMCI_Finalize();
  MPI_Finalize();
  return 0;
}
