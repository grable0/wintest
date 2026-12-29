// The PE import walker shared by the hook DLL and wintest's detector.
//
// Both sides need the same answer — "which modules of this process import these
// functions, and where are their IAT slots" — and both can get it the same way:
// walk each module's import directory. They differ only in how a byte is read:
// the DLL is inside the process and memcpys, wintest reads the target with
// ReadProcessMemory. So the walk takes a read callback and touches nothing else.
//
// The callback design is also what makes it testable: tst/test_hook.c feeds the
// walk a read function over its own image, which is a real on-disk PE.

#pragma once

#include <stddef.h>
#include <stdint.h>

// Read len bytes at addr into buf. 0 on success, non-zero when the range cannot
// be read (unmapped, or past the end of the module being walked).
typedef int (*wintest_pe_readfn) (void* arg, uintptr_t addr, void* buf, size_t len);

// One import found: dll and func are NUL-terminated names read out of the image
// (valid only for the duration of the call), iat is the **address** of the slot
// the loader filled — base plus the IAT's RVA — which is what a patcher
// overwrites. 0 when the image has no IAT to name (a delay-load stub).
typedef void (*wintest_pe_importfn) (void* arg, const char* dll, const char* func,
				     uintptr_t iat);

// Walk every import of the module based at `base` (its image is `size` bytes)
// and report each named import through hit. DLLs are walked in order; an
// ordinal import has no name and is not reported. Nothing here follows a pointer
// outside [base, base + size): every read is bounds-checked, so a malformed or
// hostile image cannot walk the walk off the end.
extern void wintest_pe_imports (uintptr_t base, size_t size, wintest_pe_readfn read,
				void* rarg, wintest_pe_importfn hit, void* harg);

// The size of the module's image in bytes, or 0 when the headers cannot be read
// or are not a PE. read/arg as above. `size` is how much of the address space
// around base the caller vouches for: the walk never reads past it, so a caller
// whose read callback is a plain memcpy must pass the module's real extent.
extern void wintest_pe_imports (uintptr_t base, size_t size, wintest_pe_readfn read,
				void* rarg, wintest_pe_importfn hit, void* harg);
