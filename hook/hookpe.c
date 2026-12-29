// See hookpe.h. Every offset here is a PE field the loader itself validates, so
// the checks below are about not trusting an image that says something silly: a
// section RVA past the image, an import directory whose name pointer points back
// into the middle of itself, a thunk count that would run forever.

#include "hookpe.h"

#include <stdint.h>
#include <string.h>

// The PE signatures and machine ids this walker knows, named locally rather than
// pulled from <winnt.h>: the DLL is built without the SDK's UI headers and
// wintest's TU includes windows.h, and neither wants the other's macros. The
// values are the documented PE ones.
#define WPE_SIG_PE	0x00004550u		// "PE\0\0"
#define WPE_OPT_PE32	0x10bu
#define WPE_OPT_PE32P	0x20bu
#define WPE_CPU_I386	0x014cu
#define WPE_CPU_AMD64	0x8664u

// What the walk needs out of the optional header. The offsets are the documented
// ones; SizeOfImage sits at 56 in both shapes, the data directories at 96 (PE32)
// or 112 (PE32+), and the import table is directory number 1.
//NOTE: how many reads one walk may spend. A real module needs a few hundred; this
//NOTE is a ceiling on a lying image, not a target.
#define WPE_BUDGET	(1024u * 1024u)
#define WPE_OFF_SIZEOF_IMAGE	56
#define WPE_OFF_NDIRS_PE32	92
#define WPE_OFF_NDIRS_PE32P	108
#define WPE_OFF_DIRS_PE32	96
#define WPE_OFF_DIRS_PE32P	112

// A reader over one image, so no field is read past the size the caller vouched
// for. `size` is the module's committed image size, not a guess: the read
// callback may be a plain memcpy, which cannot fail politely.
struct wpe_img {
	uintptr_t base;
	size_t size;
	wintest_pe_readfn read;
	void* arg;
	//NOTE: the walk is bounded by work as well as by addresses. An image whose
	//NOTE import directory lies can offer 4096 descriptors of 65536 thunks each —
	//NOTE and this box has third-party DLLs injected into every process (measured
	//NOTE 2026-12-29: a Windhawk mod the walker ran a long time over, long enough
	//NOTE that the DLL's own load timed out). One read is one unit, and when the
	//NOTE budget is spent the walk stops where it is: a module left unpatched is
	//NOTE visible in the report, a hang under the loader lock is not.
	uint64_t left;
};

// Read len little-endian bytes at off into v, 0 when the range is not inside the
// image or the read failed.
static uint64_t
wpe_get (struct wpe_img* im, uintptr_t off, int bytes)
{
	uint8_t b[8];
	if (bytes <= 0 || bytes > (int) sizeof b) return 0;
	if (!im->left) return 0;
	im->left -= 1;
	if (off > im->size || (size_t) off + (size_t) bytes > im->size) return 0;
	if (im->read (im->arg, im->base + off, b, (size_t) bytes)) return 0;
	uint64_t v = 0;
	for (int i = bytes - 1; i >= 0; i--)
		v = (v << 8) | (uint64_t) b[i];
	return v;
}

// A NUL-terminated name out of the image into buf, one read for the whole thing
// (a byte at a time would be one syscall per character when the reader is
// ReadProcessMemory). Returns buf; "" when there is nothing to read.
static const char*
wpe_str (struct wpe_img* im, uintptr_t off, char* buf, size_t cap)
{
	if (!cap) return "";
	buf[0] = '\0';
	if (!off || off >= im->size) return buf;
	size_t room = im->size - off;
	if (room > cap - 1) room = cap - 1;
	if (im->read (im->arg, im->base + off, buf, room)) return buf;
	size_t n = 0;
	while (n < room && buf[n]) n++;
	//NOTE: an unterminated name is truncated at the image's end rather than
	//NOTE trusted to have one; the buffer is always terminated either way.
	buf[n] = '\0';
	return buf;
}

// Where the data-directory table is, or 0 when the image is not a PE this
// walker understands. *pe32p gets the shape, *imgsize its SizeOfImage.
static uintptr_t
wpe_dirs (struct wpe_img* im, int* pe32p, uint32_t* imgsize, uint32_t* ndirs)
{
	uint64_t lfanew = wpe_get (im, 0x3c, 4);
	if (!lfanew || lfanew + 24 > im->size) return 0;
	if (wpe_get (im, (uintptr_t) lfanew, 4) != WPE_SIG_PE) return 0;
	uint16_t machine = (uint16_t) wpe_get (im, (uintptr_t) lfanew + 4, 2);
	if (machine != WPE_CPU_AMD64 && machine != WPE_CPU_I386) return 0;
	uintptr_t opt = (uintptr_t) lfanew + 24;	//NOTE: the file header is 20 bytes.
	uint16_t magic = (uint16_t) wpe_get (im, opt, 2);
	if (magic != WPE_OPT_PE32 && magic != WPE_OPT_PE32P) return 0;
	*pe32p = (magic == WPE_OPT_PE32P);
	*imgsize = (uint32_t) wpe_get (im, opt + WPE_OFF_SIZEOF_IMAGE, 4);
	uint32_t n = *pe32p ? (uint32_t) wpe_get (im, opt + WPE_OFF_NDIRS_PE32P, 4)
			    : (uint32_t) wpe_get (im, opt + WPE_OFF_NDIRS_PE32, 4);
	//NOTE: a plausible ceiling, not the loader's: sixteen directories is all the
	//NOTE spec defines, and anything else is a bad image.
	if (n > 16) n = 16;
	*ndirs = n;
	return opt + (*pe32p ? WPE_OFF_DIRS_PE32P : WPE_OFF_DIRS_PE32);
}

void
wintest_pe_imports (uintptr_t base, size_t size, wintest_pe_readfn read, void* rarg,
		    wintest_pe_importfn hit, void* harg)
{
	if (!base || !size || !read || !hit) return;
	struct wpe_img im = { base, size, read, rarg, WPE_BUDGET };
	int pe32p = 0;
	uint32_t imgsize = 0;
	uint32_t ndirs = 0;
	uintptr_t dirs = wpe_dirs (&im, &pe32p, &imgsize, &ndirs);
	if (!dirs || ndirs < 2) return;
	//NOTE: SizeOfImage is authoritative when it says less than what the caller
	//NOTE vouched for, so the walk never leaves the module it was pointed at.
	if (imgsize && (size_t) imgsize < size)
		im.size = (size_t) imgsize;

	// The import table is data directory 1: an RVA and a size.
	uintptr_t imp_rva = (uintptr_t) wpe_get (&im, dirs + 8, 4);
	uint32_t imp_size = (uint32_t) wpe_get (&im, dirs + 12, 4);
	if (!imp_rva || !imp_size) return;
	//NOTE: 20 bytes per descriptor plus a null terminator; more than this many
	//NOTE is an image that means something else by those bytes.
	uint32_t ndesc = imp_size / 20;
	if (!ndesc || ndesc > 4096) return;

	char dllbuf[260];
	char funcbuf[512];
	int width = pe32p ? 8 : 4;
	for (uint32_t d = 0; d < ndesc; d++) {
		uintptr_t desc = imp_rva + (uintptr_t) d * 20;
		uintptr_t orig = (uintptr_t) wpe_get (&im, desc + 0, 4);
		uintptr_t iat = (uintptr_t) wpe_get (&im, desc + 16, 4);
		uint32_t name_rva = (uint32_t) wpe_get (&im, desc + 12, 4);
		//NOTE: the array is terminated by a descriptor with no name, and that is
		//NOTE where the walk ends: past it the bytes are other data, and reading
		//NOTE them as descriptors invents imports out of machine code.
		if (!name_rva) break;
		//NOTE: no OriginalFirstThunk is a delay-load stub or a forwarder: the IAT's
		//NOTE contents would be addresses read as offsets, so it is skipped.
		if (!orig) continue;
		wpe_str (&im, name_rva, dllbuf, sizeof dllbuf);

		//NOTE: the two thunks are not the same thing in a *loaded* image. The
		//NOTE loader has already filled FirstThunk — the IAT, and what a patcher
		//NOTE overwrites — with each function's runtime address, while the name
		//NOTE RVAs survive in OriginalFirstThunk. So the names are read through
		//NOTE OriginalFirstThunk and the patch target is FirstThunk.
		uintptr_t names = orig;
		//NOTE: the array ends at a null thunk; the count below only keeps a lying
		//NOTE size from spinning, and the reads refuse anything past the image.
		uint32_t maxthunk = (uint32_t) ((im.size - names) / (uintptr_t) width);
		if (!maxthunk || maxthunk > 65536) maxthunk = 65536;
		for (uint32_t t = 0; t < maxthunk; t++) {
			uint64_t thunk = wpe_get (&im, names + (uintptr_t) t * (uintptr_t) width,
						  (int) width);
			if (!thunk) break;
			//NOTE: the top bit of a name thunk is the ordinal flag; an ordinal
			//NOTE import has no name to match, so it is skipped, not guessed at.
			uint64_t byname = thunk;
			if (pe32p) {
				if (thunk & (1ull << 63)) continue;
				byname &= 0x7fffffffull;
			} else {
				if (thunk & (1ull << 31)) continue;
				byname &= 0x7fffffffu;
			}
			if (!byname) continue;
			//NOTE: IMAGE_IMPORT_BY_NAME is a 2-byte hint then the name.
			wpe_str (&im, byname + 2, funcbuf, sizeof funcbuf);
			//NOTE: the slot the loader filled and a patcher overwrites, as an
			//NOTE address: the field in the descriptor is an RVA, and a caller
			//NOTE that wrote through the RVA would fault (measured
			//NOTE 2026-12-29: the DLL's install took the whole process down
			//NOTE with it, and the load came back ERROR_DLL_INIT_FAILED).
			uintptr_t slot = iat ? im.base + iat + (uintptr_t) t * (uintptr_t) width
					     : 0;
			hit (harg, dllbuf, funcbuf, slot);
		}
	}
}
