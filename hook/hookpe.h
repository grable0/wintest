// The PE import walker shared by the hook DLL and wintest's detector: both walk
// each module's import directory for "which modules import these functions, and
// where are their IAT slots," and differ only in how a byte is read — the DLL is
// in-process and memcpys, wintest reads with ReadProcessMemory. So the walk takes
// a read callback and touches nothing else, which is also what makes it testable.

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

// Walk every import of the module based at `base` (its image is `size` bytes —
// the extent the caller vouches for; a memcpy reader cannot fail politely, so it
// must be the module's real size) and report each named import through hit. DLLs
// are walked in order; an ordinal import has no name and is not reported. Nothing
// here follows a pointer outside [base, base + size): every read is bounds-checked,
// so a malformed or hostile image cannot walk the walk off the end.
extern void wintest_pe_imports (uintptr_t base, size_t size, wintest_pe_readfn read,
				void* rarg, wintest_pe_importfn hit, void* harg);
