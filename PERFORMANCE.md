# Performance guidance on GMR options

In 2026, we added new GMR lookup functions as well as a memory pool.
Historically, the GMR lookup function used a linked list.
We replaced this with an array (called "index"), which is much faster.
We also replaced the O(n) GA array -> ARMCI allocation -> GMR -> MPI window
situation with single-window backend.  This was initially poor because
`NXTVAL` in NWChem calls `ARMCI_Rmw`, which locks the only window, inhibiting
progress on other operations.  We then added a second window pool for tiny
arrays, which is basically used for the `NXTVAL` counter.

Simultaneously, we [changed NWChem](https://github.com/nwchemgit/nwchem/pull/1310)
to just use MPI RMA directly for `NXTVAL`, which should ameliorate the locking situation.

This records an investigation of why `ARMCI_GMR_LOOKUP=pool` made NWChem's
DFT benchmark about twice as slow as `index`, what the real cause was, and
what ARMCI-MPI does about it.  All numbers are from one machine and one run
each unless stated.

## Setup

* Open MPI 5.0.10rc2 (HPC-X 2.50), `OMPI_MCA_osc=ucx`, 16 ranks on a single
  node (20 cores, aarch64), NVHPC 26.5, otherwise idle machine.
* NWChem `web/benchmarks/dft/siosi3` and `siosi6`.
* ARMCI-MPI branch `gmr_single_window`.

## What was observed

siosi6, wall time:

| NXTVAL | `index` | `pool` |
|---|---|---|
| `ARMCI_Rmw` on a normal window (default before this work) | 1024 s | 2286 s |
| counter window with `acc_single_intrinsic=true` | 410 s | 408 s |

The first SCF iteration is dominated by the quad-precision grid-weights phase.
There rank 0 computes almost continuously and makes MPI calls rarely, and the
other 15 ranks wait on NXTVAL, i.e. on `ARMCI_Rmw(ARMCI_FETCH_AND_ADD_LONG)`
on a one-element `C_LONG` Global Array (a 16-byte allocation: GA pads each
allocation by one element).

## Cause

osc/ucx takes a per-window, per-target accumulate lock (a UCX compare-and-swap
loop, `ompi_osc_ucx_acc_lock`) around `MPI_Accumulate`, `MPI_Get_accumulate`,
`MPI_Rget_accumulate` and `MPI_Fetch_and_op`.  ARMCI-MPI's `ARMCI_Rmw` uses
`MPI_Rget_accumulate` by default.  UCX atomics over shared memory need MPI
progress at the target, and a compute-bound rank 0 provides little, so the
fifteen other ranks spin on the lock.  In the time-resolved profile the
non-zero ranks spend 74% (index) or 99% (pool) of the grid phase spinning in
that CAS loop, and rank 0 ends up doing most of the grid work.

It is not the window layout.  Microbenchmarks showed the window size does not
matter, and the counter was already alone in its own window in both modes
(`ARMCI_RMW_TRACE`, below).  An `ARMCI_ACC_TRACE` of siosi6 showed that
accumulates to different allocations never overlap in time at a target, in
either mode, so sharing a window does not add contention among accumulates:

| siosi6, default counter | index | pool |
|---|---|---|
| accumulates | 5.76 M | 5.75 M |
| mean MPI_Accumulate call | 75.5 us | 68.4 us |
| target time with overlapping accumulates, different allocations | 0.00 s | 0.00 s |
| target time with overlapping accumulates, same allocation | 83.6 s | 74.8 s |

Why pool starves harder than index under the lock was not pinned down.

## What ARMCI-MPI does

`ARMCI_INTRINSIC_MAX_ELEMS` (default 20): a window whose largest per-process
slice is below that many 8-byte elements, and the pool's small window, are
created with the info key `acc_single_intrinsic=true`.  osc/ucx then does
`MPI_Fetch_and_op` as a native UCX atomic with no lock.  The key is a promise:
osc/ucx aborts with `accumulate progress failed` (`osc_ucx_comm.c`) on any
operation on such a window that is not a single predefined-datatype atomic.
In particular `MPI_Rget_accumulate` aborts, so `ARMCI_Rmw` on such a window
always uses `MPI_Fetch_and_op` regardless of `ARMCI_USE_REQUEST_ATOMICS`.
Other MPI implementations ignore the key.

The pool has two windows: a big one for everything, and a small one (default
1 MiB per process) for allocations of at most `ARMCI_POOL_SMALL_MAX` bytes
(default 256), which is where NXTVAL's counter goes.  Each is one collective
`MPI_Win` with a slice per process.

Results with this in ARMCI-MPI and an unmodified NWChem:

| | `index` | `pool` |
|---|---|---|
| siosi3 | 10.4 s (was 31.5 s) | 10.2 s (was 31.2 s) |
| siosi6 | 410.6 s | 408.0 s |

The same times come from NWChem creating its own NXTVAL window with the key
(`-DNWCHEM_USE_MPI_RMW` in `src/util/util_gnxtval.c`).

The NWChem QA selection (`domdtests.mpi` and `doqmtests.mpi 16 fast`, 16 ranks)
gives 258 OK and 50 failed in all of `pool`, `index`, `list` and `stl`, the
same tests as before, with no `accumulate progress failed`.  The 50 failures
are NWChem-build and memory-sizing issues unrelated to ARMCI-MPI.

### Why a size threshold is enough

In practice `ARMCI_Rmw` is used only by NXTVAL, and that counter's window is
always tiny, so a size rule finds it.  A dedicated atomics-only window
requested by the caller would be more exact, but it is not needed.

### Risk

Any other accumulate into a window below the threshold, or into the pool's
small window, aborts the run.  The QA suite does not do that, but an
application that accumulates into small Global Arrays could.  Set
`ARMCI_INTRINSIC_MAX_ELEMS` lower (e.g. 3 covers only the counter) or 0.  The
pool's small window always has the key; `ARMCI_POOL_SMALL_MAX=0` gives a
single window without it.

## Tools

`ARMCI_RMW_TRACE=1`: at finalize, each rank prints the `ARMCI_Rmw` operations
it issued, by target, address, window, slice size and count.  This is how the
counter was found to be a single 16-byte allocation alone in its window.

`ARMCI_ACC_TRACE=1`: every accumulate is recorded (start and end time of the
MPI call, target, bytes, the window slice base and the allocation base) and
written to `$ARMCI_ACC_TRACE_PREFIX.<rank>` (default prefix `acc_trace`).  In
pool mode the allocation comes from the pool's table of live allocations.
`profiler/acc_analyze.py <prefix>` summarises the cost of the calls and how
often accumulates overlap at a target.  Tracing perturbs timing (siosi6
index took 1333 s traced); use it for structure, not for wall times.  It
covers accumulates only, not `ARMCI_Rmw`.

An allocation is identified by its target and base address.  The pool reuses
freed address ranges, so repeated allocations at one base are merged.  A
window is one `MPI_Win` with a slice per process; the analysis counts slices.

## Not done

* Why pool starves harder than index under the lock.
* siosi5, siosi7 and siosi8 with these settings.
