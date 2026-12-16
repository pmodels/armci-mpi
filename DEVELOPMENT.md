# Development notes

## Why byte pointers are `uint8_t *`, not `void *`

ARMCI's public API takes and returns `void *` (`armci.h`): callers pass pointers to `double`,
`long`, structs, and so on, and any `T *` converts to `void *` implicitly. Inside the library,
though, we constantly do arithmetic on addresses: the displacement of a pointer from the base of
a window slice, the address of element `i` of a strided or vector transfer, the end of an
allocation. For that, the library converts to `uint8_t *` (see `gmr.c`, `strided.c`,
`conflict_tree.c`).

(The history behind the original choice was inferred from the code, not documented; the
reasoning below is why it is the right choice, whoever made it.)

### Why not do the arithmetic on `void *`

- Arithmetic on `void *` is not standard C. It is a GNU extension that treats `sizeof(void)` as 1.
  Strict compilers, `-pedantic`, MSVC, and some vendor compilers reject or warn about it.
- It is not allowed in C++ at all, and `gmr_pool.cc` is C++.
- It makes the unit implicit. With `uint8_t *`, `p + n` visibly means "n bytes".

### Why a byte pointer is safe with respect to aliasing

C99 6.5p7 lets an lvalue of character type access an object of any type, so accessing memory
through a character-type pointer is never a strict-aliasing violation. Converting `T *` to a
byte pointer and back is also well defined. We use byte pointers for addresses and
displacements, and hand the real data to `memcpy` and MPI, which are opaque to the optimizer.

### Why `uint8_t *` and not the alternatives

| Choice | Verdict |
| --- | --- |
| `void *` | No arithmetic in standard C or C++ (above). Fine for the public API, wrong for internals. |
| `char *` | Also correct and has the same aliasing exemption. Plain `char` may be signed, so reading a byte *value* through it can yield negatives. That never matters for pure address arithmetic, but it is a trap if someone later reads or compares bytes. |
| `unsigned char *` | The most portable spelling: character type, no padding bits or trap representations, unsigned. Equivalent to `uint8_t *` in practice. |
| `uint8_t *` | Says "bytes" most clearly and is unsigned. In practice it is a typedef of `unsigned char`, so it gets the same aliasing exemption. |
| `uintptr_t` | Good for arithmetic, but converting pointer to integer and back is implementation-defined, loses the pointer type (no `-Wincompatible-pointer-types` help), and gets in the way of provenance-aware tools and compilers. |
| `ptrdiff_t` / `char *` subtraction only | Fine for a difference, but we also need to *form* element addresses, which needs a pointer type. |

### Caveats

- `uint8_t` is an optional type. If an implementation defined it as an extended integer type
  rather than a typedef of `unsigned char`, it would not get the aliasing exemption. No
  implementation we support does this. `unsigned char *` is the choice that needs no such
  assumption.
- Where a site never reads a byte value (pure `ptr + offset`), `char *` is equally correct.
- Do not write byte-by-byte copy or scale loops through a character pointer. Because it may
  alias anything, the compiler must assume each store can change any other object, which blocks
  hoisting and vectorization. Use `memcpy`, or cast to the real element type (`double *`, with
  `restrict`) inside the loop.
- The real strict-aliasing risk in this code is the accumulate and scale loops that cast a user
  buffer to `double *` or `long *`. That is fine for malloc'd or window memory, which has no
  declared type.
