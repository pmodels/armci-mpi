/*
 * Copyright (C) 2010. See COPYRIGHT in top-level directory.
 */

#include <stdio.h>
#include <stdlib.h>

#include <armci.h>
#include <armci_internals.h>
#include <gmr.h>
#include <debug.h>


/* -- begin weak symbols block -- */
#if defined(HAVE_PRAGMA_WEAK)
#  pragma weak ARMCI_Rmw = PARMCI_Rmw
#elif defined(HAVE_PRAGMA_HP_SEC_DEF)
#  pragma _HP_SECONDARY_DEF PARMCI_Rmw ARMCI_Rmw
#elif defined(HAVE_PRAGMA_CRI_DUP)
#  pragma _CRI duplicate ARMCI_Rmw as PARMCI_Rmw
#endif
/* -- end weak symbols block -- */

/** Perform atomic read-modify-write on the given integer or long location and
  * return the location's original value.
  *
  * \note ARMCI RMW operations are atomic with respect to other RMW operations,
  * but not with respect to other one-sided operations (get, put, acc, etc).
  *
  * @param[in]  op    Operation to be performed:
  *                     ARMCI_FETCH_AND_ADD (int)
  *                     ARMCI_FETCH_AND_ADD_LONG
  *                     ARMCI_SWAP (int)
  *                     ARMCI_SWAP_LONG
  * @param[out] ploc  Location to store the original value.
  * @param[in]  prem  Location on which to perform atomic operation.
  * @param[in]  value Value to add to remote location (ignored for swap).
  * @param[in]  proc  Process rank for the target buffer.
  */
/* ARMCI_RMW_TRACE=1: count read-modify-writes per target address and print the
 * table (which window, how large, how often) at ARMCI_Finalize.  It tells what
 * memory the application's atomic counters live in. */
#define RMW_TRACE_MAX 32
static struct { void *addr; int proc; int op; unsigned long count; unsigned long slice; void *mreg; } rmw_trace[RMW_TRACE_MAX];
static int rmw_trace_n = 0;

static void rmw_trace_add(int op, void *prem, int proc, gmr_t *m)
{
  for (int i = 0; i < rmw_trace_n; i++) {
    if (rmw_trace[i].addr == prem && rmw_trace[i].proc == proc && rmw_trace[i].op == op) { rmw_trace[i].count++; return; }
  }
  if (rmw_trace_n < RMW_TRACE_MAX) {
    rmw_trace[rmw_trace_n].addr = prem; rmw_trace[rmw_trace_n].proc = proc; rmw_trace[rmw_trace_n].op = op;
    rmw_trace[rmw_trace_n].count = 1; rmw_trace[rmw_trace_n].mreg = m;
    rmw_trace[rmw_trace_n].slice = (unsigned long) m->slices[proc].size;
    rmw_trace_n++;
  }
}

void ARMCII_Rmw_trace_report(void)
{
  for (int i = 0; i < rmw_trace_n; i++)
    printf("[%d] RMW_TRACE op=%d target=%d addr=%p window=%p slice_size=%lu count=%lu\n", ARMCI_GROUP_WORLD.rank,
           rmw_trace[i].op, rmw_trace[i].proc, rmw_trace[i].addr, rmw_trace[i].mreg, rmw_trace[i].slice, rmw_trace[i].count);
  fflush(stdout);
}

int PARMCI_Rmw(int op, void *ploc, void *prem, int value, int proc)
{
  int is_swap = 0, is_long = 0;
  MPI_Datatype type;
  MPI_Op       rop;
  gmr_t *src_mreg, *dst_mreg;

  /* If NOGUARD is set, assume the buffer is not shared */
  if (ARMCII_GLOBAL_STATE.shr_buf_method != ARMCII_SHR_BUF_NOGUARD)
    src_mreg = gmr_lookup(ploc, ARMCI_GROUP_WORLD.rank);
  else
    src_mreg = NULL;

  dst_mreg = gmr_lookup(prem, proc);

  ARMCII_Assert_msg(dst_mreg != NULL, "Invalid remote pointer");

  if (ARMCII_GLOBAL_STATE.rmw_trace) rmw_trace_add(op, prem, proc, dst_mreg);

  if (op == ARMCI_SWAP_LONG || op == ARMCI_FETCH_AND_ADD_LONG) {
    is_long = 1;
    type = MPI_LONG;
  }
  else
    type = MPI_INT;

  if (op == ARMCI_SWAP || op == ARMCI_SWAP_LONG) {
    is_swap = 1;
    rop = MPI_REPLACE;
  }
  else if (op == ARMCI_FETCH_AND_ADD || op == ARMCI_FETCH_AND_ADD_LONG)
    rop = MPI_SUM;
  else
    ARMCII_Error("invalid operation (%d)", op);

  /* The request path only has a possible synchronization advantage with
   * USE_REQUEST_ATOMICS=1 and FLUSH_REQUEST_ATOMICS=0.  MPI_Wait provides the
   * result at the origin but does not target-complete the replacement, and the
   * contended swap test can consequently hang.  Adding the required target
   * flush removes the point of request-based MPI_REPLACE for a blocking swap.
   * If the two operations are split in the future, request atomics may still
   * be worth retaining for fetch-and-add. */

  /* We hold the DLA lock if (src_mreg != NULL). */

  if (is_swap) {

    if (is_long) {

      long out_val_l, src_val_l = *((long*)ploc);

      // this is a blocking operation
      gmr_fetch_and_op(dst_mreg, (void*) &src_val_l, (void*) &out_val_l, prem /* dst */, type, rop, proc);

      *(long*) ploc = out_val_l;

    } else {

      int out_val_i, src_val_i = *((int*)ploc);

      // this is a blocking operation
      gmr_fetch_and_op(dst_mreg, (void*) &src_val_i, (void*) &out_val_i, prem /* dst */, type, rop, proc);

      *(int*) ploc = out_val_i;

    }
  }
  else /* fetch-and-add */ {

    if (is_long) {

      long fetch_val_l, add_val_l = value;

      // this is a blocking operation
      gmr_fetch_and_op(dst_mreg, (void*) &add_val_l, (void*) &fetch_val_l, prem /* dst */, type, rop, proc);

      *(long*) ploc = fetch_val_l;

    } else {

      int  fetch_val_i, add_val_i = value;

      // this is a blocking operation
      gmr_fetch_and_op(dst_mreg, (void*) &add_val_i, (void*) &fetch_val_i, prem /* dst */, type, rop, proc);

      *(int*) ploc = fetch_val_i;

    }
  }

  return 0;
}
