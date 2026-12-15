/*
 * Copyright (C) 2026. See COPYRIGHT in top-level directory.
 */

/** In pool mode every allocation shares one big window, so MPI cannot tell that a transfer runs off
  * the end of an allocation.  ARMCI-MPI must abort instead of overwriting whatever follows.
  *
  * This test writes one byte more than the allocation holds, and is expected to fail (XFAIL_TESTS):
  * it only exits normally, and so is reported as an unexpected pass, if the overflow was not detected. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mpi.h>
#include <armci.h>

#define LIMIT (4UL << 20)
#define N     100

int main(int argc, char **argv)
{
  int   me, nproc;
  void *ptrs[1024];
  char  buf[N + 1];

  MPI_Init(&argc, &argv);
  MPI_Comm_rank(MPI_COMM_WORLD, &me);
  MPI_Comm_size(MPI_COMM_WORLD, &nproc);
  if (nproc > 1024) MPI_Abort(MPI_COMM_WORLD, 1);

  setenv("ARMCI_GMR_LOOKUP", "pool", 1);
  unsetenv("ARMCI_SHM_LIMIT");
  ARMCI_Set_shm_limit(LIMIT);
  ARMCI_Init();

  ARMCI_Malloc(ptrs, N);               /* more than one allocation, so there is memory after this one */
  {
    void *other[1024];
    ARMCI_Malloc(other, N);
  }
  memset(buf, 1, sizeof(buf));

  /* exactly the allocation: fine */
  ARMCI_Put(buf, ptrs[(me + 1) % nproc], N, (me + 1) % nproc);
  ARMCI_AllFence();
  ARMCI_Barrier();

  /* one byte too many: ARMCI-MPI must not do this */
  ARMCI_Put(buf, ptrs[(me + 1) % nproc], N + 1, (me + 1) % nproc);
  ARMCI_AllFence();
  ARMCI_Barrier();

  if (me == 0) printf(" + overflow was NOT detected\n");

  ARMCI_Finalize();
  MPI_Finalize();
  return 0;
}
