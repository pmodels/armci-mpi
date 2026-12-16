/*
 * Copyright (C) 2026. See COPYRIGHT in top-level directory.
 */

#ifndef HAVE_GMR_REGISTRY_H
#define HAVE_GMR_REGISTRY_H

#include "gmr.h"

/* The registry of live windows (global memory regions).
 *
 * This interface is plain C; it is implemented in C++ (gmr_registry.cc) as an
 * abstract class with interchangeable implementations that are chosen at
 * run time:
 *
 *   "index"  windows in an array plus a sorted per-process address index
 *            (the default; fast gmr_lookup, see gmr_registry.cc)
 *   "list"   windows in a linked list; gmr_lookup walks it (the original
 *            implementation)
 *   "stl"    the same walk over a std::list
 *   "pool"   one window for the whole run, sub-allocated (see gmr_pool.h);
 *            needs a shm limit set before ARMCI_Init, else falls back to "index"
 *
 * gmr_lookup() itself is declared in gmr.h.
 */

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*gmr_visit_fn)(gmr_t *mreg, void *ctx);

/** Choose and create the registry: "index", "list", "stl", "pool" or NULL (the default).
  * Aborts on an unknown name.  Does nothing if a registry already exists. */
void        gmr_registry_init(const char *method);
/** Free the registry (it must be empty). */
void        gmr_registry_finalize(void);
const char *gmr_registry_name(void);
/** If a method was requested but another one is in use, why (else NULL). */
const char *gmr_registry_fallback_reason(void);

void        gmr_registry_add(gmr_t *mreg);
void        gmr_registry_remove(gmr_t *mreg);
/** Any one window (the oldest), or NULL if there is none. */
gmr_t      *gmr_registry_first(void);
/** Call fn(mreg, ctx) for every window.  The set of windows must not be
  * changed by fn. */
void        gmr_registry_for_each(gmr_visit_fn fn, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* HAVE_GMR_REGISTRY_H */
