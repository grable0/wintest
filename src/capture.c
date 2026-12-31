// wintest capture: PrintWindow grabs of windows on the agent desktop (works
// cross-desktop within the window station — no screen grabbing involved) and
// PNG encoding through libpng's memory-write API.

#include "wintest.h"

#include <png.h>
#include <stdlib.h>
#include <string.h>


//
//	grab
//

// True when the bitmap is (nearly) uniformly black — what an app that does not
// paint into WM_PRINT hands back.
static bool
wintest_bmp_is_black (const struct wintest_bmp* bmp)
{
	size_t n = bmp->w * bmp->h;
	if (!n) return true;
	//NOTE: sample a coarse grid; a full scan costs more than the check saves.
	size_t stride = n / 64 + 1;
	for (size_t i = 0; i < n; i += stride) {
		const uint8_t* p = bmp->px + i * 4;
		if (p[0] || p[1] || p[2]) return false;
	}
	return true;
}


static int
wintest_grab (HWND hwnd, struct wintest_bmp* bmp, bool use_printwindow)
{
	RECT r = { 0 };
	//NOTE: the same frame rect input maps image-space clicks through
	//NOTE (wintest_frame_rect): DWM extended frame bounds exclude the invisible
	//NOTE resize border that GetWindowRect includes on Win10+.
	if (!wintest_frame_rect (hwnd, &r)) return -1;
	if (r.right <= r.left || r.bottom <= r.top) return -1;

	size_t w = (size_t) (r.right - r.left);
	size_t h = (size_t) (r.bottom - r.top);
	if (w > WINTEST_CAPTURE_MAX_DIM || h > WINTEST_CAPTURE_MAX_DIM) return -1;

	//NOTE: malloc, not calloc: the memcpy below overwrites every byte on the
	//NOTE success path, and the failure path frees without reading. Zeroing up to
	//NOTE WINTEST_CAPTURE_MAX_DIM^2 * 4 bytes first is work nobody sees.
	uint8_t* px = malloc (w * h * 4);
	if (!px) return -1;

	// Top-down 32bpp DIB section; the bits are the bitmap directly.
	BITMAPINFO bmi = { 0 };
	bmi.bmiHeader.biSize = sizeof bmi.bmiHeader;
	bmi.bmiHeader.biWidth = (LONG) w;
	bmi.bmiHeader.biHeight = -(LONG) h;	// negative: top-down
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	HDC screen = GetDC (NULL);
	HDC dc = CreateCompatibleDC (screen);
	ReleaseDC (NULL, screen);
	if (!dc) { free (px); return -1; }

	void* bits = NULL;
	HBITMAP dib = CreateDIBSection (dc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
	if (!dib || !bits) {
		DeleteDC (dc);
		free (px);
		return -1;
	}
	HGDIOBJ old = SelectObject (dc, dib);

	int ok;
	if (use_printwindow) {
		//NOTE: PW_RENDERFULLCONTENT reaches DWM-composited and
		//NOTE: DirectComposition content; it also works for windows that are
		//NOTE: not visible on any screen (our whole point).
		ok = PrintWindow (hwnd, dc, PW_RENDERFULLCONTENT);
	} else {
		HDC wdc = GetWindowDC (hwnd);
		ok = wdc && BitBlt (dc, 0, 0, (int) w, (int) h, wdc, 0, 0, SRCCOPY);
		if (wdc) ReleaseDC (hwnd, wdc);
	}

	if (ok) {
		// 32bpp DIB sections have no row padding; take the bits as-is.
		memcpy (px, bits, w * h * 4);
	}

	SelectObject (dc, old);
	DeleteObject (dib);
	DeleteDC (dc);
	if (!ok) {
		free (px);
		return -1;
	}
	bmp->w = w;
	bmp->h = h;
	bmp->px = px;
	return 0;
}


//NOTE: a window on the agent desktop can never be that desktop's foreground
//NOTE: window (GetForegroundWindow is NULL there and SetForegroundWindow is
//NOTE: refused), so win32k paints its title bar inactive — grey where the user's
//NOTE: desktop shows blue — and reverts any WM_NCACTIVATE(TRUE) we send within
//NOTE: about 700 ms. A capture that should look like the app's own active state
//NOTE: therefore forces the active non-client paint for exactly the grab and puts
//NOTE: the inactive one straight back: the lie lives inside this call, and the
//NOTE: app's activation state (WM_ACTIVATE, GetGUIThreadInfo) is never touched.
static void
wintest_capture_active (HWND hwnd, bool on)
{
	SendMessageTimeoutW (hwnd, WM_NCACTIVATE, on ? TRUE : FALSE, 0,
			     SMTO_ABORTIFHUNG | SMTO_BLOCK, WINTEST_NCACTIVATE_TIMEOUT_MS, NULL);
}


// The grab, on a thread of its own so a window that stopped pumping cannot take
// the agent thread — and with it the whole server — down with it.
//
//NOTE: PrintWindow sends WM_PRINTCLIENT and waits for the answer. An app whose
//NOTE: UI thread is blocked (a modal loop gone wrong, a deadlock, a debugger
//NOTE: pause) never answers, and the call does not time out on its own: measured
//NOTE: 2026-12-23 with a window whose thread stopped pumping — a screenshot of
//NOTE: it never returned, and every later tool call queued behind it.
struct wintest_grab_args {
	HWND hwnd;
	struct wintest_bmp bmp;
};


static void*
wintest_grab_thread (void* p)
{
	struct wintest_grab_args* a = (struct wintest_grab_args*) p;
	wintest_capture_active (a->hwnd, true);
	if (wintest_grab (a->hwnd, &a->bmp, true)) {
		wintest_capture_active (a->hwnd, false);
		return NULL;
	}
	//NOTE: apps that ignore WM_PRINT come back black; try the GDI fallback and
	//NOTE: keep whichever capture has content.
	if (wintest_bmp_is_black (&a->bmp)) {
		struct wintest_bmp alt = { 0 };
		bool got = !wintest_grab (a->hwnd, &alt, false);
		//NOTE: the fallback that comes back black too is dropped, not kept:
		//NOTE its pixels are the caller's failure, not a second capture.
		if (got && !wintest_bmp_is_black (&alt)) {
			free (a->bmp.px);
			a->bmp = alt;
		} else {
			free (alt.px);
		}
	}
	//NOTE: PrintWindow leaves alpha untouched (often 0); force opaque so
	//NOTE: viewers do not render the capture as transparent.
	for (size_t i = 3; i < a->bmp.w * a->bmp.h * 4; i += 4)
		if (!a->bmp.px[i]) a->bmp.px[i] = 255;
	//NOTE: back to the paint the desktop actually gives it, before returning.
	wintest_capture_active (a->hwnd, false);
	return NULL;
}

int
wintest_capture_window (HWND hwnd, struct wintest_bmp* out)
{
	if (!out) return -1;
	out->px = NULL;
	out->w = out->h = 0;

	struct wintest_grab_args* a = calloc (1, sizeof *a);
	if (!a) return -1;
	a->hwnd = hwnd;
	void* res = NULL;
	if (!wintest_run_bounded (wintest_grab_thread, a,
				  WINTEST_CAPTURE_DEADLINE_MS, &res)) {
		//NOTE: abandoned — the thread still owns a and whatever bitmap it is
		//NOTE: filling. Leaked with it; see wintest_run_bounded. The caller is
		//NOTE: told this apart from a capture that failed, because the cause is
		//NOTE: the app, not the window: it stopped answering.
		return -2;
	}
	*out = a->bmp;
	free (a);
	return 0;
}


//
//	the desktop composite
//
// The whole agent desktop as one picture: the virtual screen's canvas (the
// set_screen profile when one is set, the real desktop's bounds when none is),
// every visible window of the session's apps drawn onto it where it really sits.
// This is what the screenshot tool's desktop mode answers with.

// Append one skipped window's name and reason to the "; "-joined list, leaving
// room for the NUL; the list truncates rather than overruns when it fills.
static void
wintest_desktop_skip (char* buf, size_t cap, size_t* used, const char* title,
		      const char* why)
{
	if (!buf || !used || *used + 1 >= cap) return;
	int n = snprintf (buf + *used, cap - *used, "%s%s (%s)",
			  *used ? "; " : "", title && title[0] ? title : "?", why);
	if (n > 0 && (size_t) n < cap - *used) *used += (size_t) n;
	else *used = cap - 1;
}

int
wintest_capture_desktop (struct wintest_bmp* out, int* nwindows,
			 char* skipped, size_t skipcap)
{
	if (!out) return -1;
	out->px = NULL;
	out->w = out->h = 0;
	size_t used = 0;
	if (skipped && skipcap) skipped[0] = '\0';

	//NOTE: the canvas: the virtual screen when a profile is set — the picture an
	//NOTE app sees and places its windows within — else the real desktop's bounds,
	//NOTE which is what an unprofiled app sees (the server is not hooked, so these
	//NOTE are the machine's own metrics). Bounded like every capture: a profile
	//NOTE past the cap is clamped to it, and the tool's text line reports the
	//NOTE canvas the pixels actually have (out->w/h).
	int cw = 0;
	int ch = 0;
	if (!wintest_screen_profile_get (&cw, &ch)) {
		cw = GetSystemMetrics (SM_CXSCREEN);
		ch = GetSystemMetrics (SM_CYSCREEN);
	}
	if (cw < 1 || ch < 1) return -1;
	if (cw > WINTEST_CAPTURE_MAX_DIM) cw = WINTEST_CAPTURE_MAX_DIM;
	if (ch > WINTEST_CAPTURE_MAX_DIM) ch = WINTEST_CAPTURE_MAX_DIM;

	size_t npx = (size_t) cw * (size_t) ch;
	uint8_t* px = malloc (npx * 4);
	if (!px) return -1;
	//NOTE: opaque black ground: a region of the desktop with no window over it
	//NOTE shows black, not transparent, and the PNG must not read it as such.
	for (size_t i = 0; i < npx; i++) {
		px[i * 4 + 0] = 0;
		px[i * 4 + 1] = 0;
		px[i * 4 + 2] = 0;
		px[i * 4 + 3] = 255;
	}
	out->px = px;
	out->w = (size_t) cw;
	out->h = (size_t) ch;

	//NOTE: the session's visible windows (list_windows already keeps only those
	//NOTE that show), minus the minimized ones, which have nothing to composite.
	static struct wintest_window wins[WINTEST_MAX_WINDOWS];
	ssize_t nw = wintest_list_windows (wins, WINTEST_MAX_WINDOWS);
	if (nw < 0) nw = 0;
	int idx[WINTEST_MAX_WINDOWS];	// indices into wins[], the paintable set
	int n = 0;
	for (ssize_t i = 0; i < nw; i++) {
		if (wins[i].minimized) continue;
		idx[n++] = (int) i;
	}

	//NOTE: order the set top-first by z — a window is topmost when no unpainted
	//NOTE member sits above it — the same walk list_windows' front marker uses,
	//NOTE because the enumeration order is not a z-order to trust.
	int topfirst[WINTEST_MAX_WINDOWS];
	bool left[WINTEST_MAX_WINDOWS];
	for (int i = 0; i < n; i++) left[i] = true;
	int nt = 0;
	for (;;) {
		int top = -1;
		for (int i = 0; i < n; i++) {
			if (!left[i]) continue;
			bool above = false;
			HWND w = GetWindow (wins[idx[i]].hwnd, GW_HWNDPREV);
			for (int s = 0; w && s < 128 && !above; s++) {
				for (int j = 0; j < n; j++)
					if (left[j] && wins[idx[j]].hwnd == w) { above = true; break; }
				if (!above) w = GetWindow (w, GW_HWNDPREV);
			}
			if (!above) { top = i; break; }
		}
		if (top < 0) break;
		left[top] = false;
		topfirst[nt++] = top;
	}

	//NOTE: paint bottom-first — the reverse of the top-first order — so each
	//NOTE window lands over the ones beneath it the way the desktop stacks them.
	int ncomp = 0;
	for (int t = nt - 1; t >= 0; t--) {
		const struct wintest_window* w = &wins[idx[topfirst[t]]];
		RECT r = { 0 };
		if (!wintest_frame_rect (w->hwnd, &r)) {
			wintest_desktop_skip (skipped, skipcap, &used, w->title, "no frame rect");
			continue;
		}
		//NOTE: the part of the window that lands on the canvas, in canvas
		//NOTE coordinates; a window wholly off it simply is not in the picture.
		LONG x0 = r.left < 0 ? 0 : r.left;
		LONG y0 = r.top < 0 ? 0 : r.top;
		LONG x1 = r.right > cw ? cw : r.right;
		LONG y1 = r.bottom > ch ? ch : r.bottom;
		if (x0 >= x1 || y0 >= y1) continue;
		struct wintest_bmp bmp = { 0 };
		int crc = wintest_capture_window (w->hwnd, &bmp);
		if (crc == -2) {
			wintest_desktop_skip (skipped, skipcap, &used, w->title,
					      "thread not answering");
			continue;
		}
		if (crc) {
			wintest_desktop_skip (skipped, skipcap, &used, w->title, "capture failed");
			continue;
		}
		//NOTE: blit the intersecting span: the grab is the frame rect's own
		//NOTE pixels, so a canvas point maps to the window's local one, and
		//NOTE the bounds checks hold even if the window resized mid-grab.
		for (LONG y = y0; y < y1; y++) {
			LONG wy = y - r.top;
			if (wy < 0 || wy >= (LONG) bmp.h) continue;
			for (LONG x = x0; x < x1; x++) {
				LONG wx = x - r.left;
				if (wx < 0 || wx >= (LONG) bmp.w) continue;
				const uint8_t* src = bmp.px + ((size_t) wy * bmp.w + (size_t) wx) * 4;
				uint8_t* dst = px + ((size_t) y * cw + (size_t) x) * 4;
				dst[0] = src[0];
				dst[1] = src[1];
				dst[2] = src[2];
				dst[3] = src[3];
			}
		}
		free (bmp.px);
		ncomp++;
	}
	if (nwindows) *nwindows = ncomp;
	return 0;
}


//
//	PNG encoding (libpng memory write)
//

struct wintest_png_wr {
	uint8_t* buf;
	size_t len;
	size_t cap;
};


static void
wintest_png_write_cb (png_structp png, png_bytep data, png_size_t length)
{
	struct wintest_png_wr* wr = (struct wintest_png_wr*) png_get_io_ptr (png);
	if (wr->len + length > wr->cap) {
		//NOTE: png_error longjmps to wintest_bmp_png's handler, which frees
		//NOTE: the buffer: nothing here has to record the failure and be read
		//NOTE: back later.
		png_error (png, "output buffer overflow");
		return;
	}
	memcpy (wr->buf + wr->len, data, length);
	wr->len += length;
}


static void
wintest_png_err_cb (png_structp png, png_const_charp msg)
{
	(void) msg;
	png_longjmp (png, 1);
}


int
wintest_bmp_png (const struct wintest_bmp* bmp, uint8_t** png_out, size_t* len_out)
{
	if (!bmp || !bmp->px || !png_out) return -1;
	*png_out = NULL;
	if (len_out) *len_out = 0;

	//NOTE: the guess is the raw pixels plus slack: a PNG of a 32bpp bitmap is
	//NOTE normally smaller than the bitmap, and the write callback grows the buffer
	//NOTE if it is not (see WINTEST_PNG_SLACK).
	struct wintest_png_wr wr = { NULL, 0,
				     bmp->w * bmp->h * WINTEST_BMP_BPP + WINTEST_PNG_SLACK };
	wr.buf = malloc (wr.cap);
	if (!wr.buf) return -1;
	//NOTE: declared before the setjmp below: a longjmp from anywhere in the
	//NOTE: writes (the write callback's own png_error included) lands in that
	//NOTE: handler, which has to free both buffers.
	uint8_t* row = NULL;

	png_structp png = png_create_write_struct (PNG_LIBPNG_VER_STRING, NULL, wintest_png_err_cb, NULL);
	if (!png) { free (wr.buf); return -1; }
	png_infop info = png_create_info_struct (png);
	if (!info) {
		png_destroy_write_struct (&png, NULL);
		free (wr.buf);
		return -1;
	}
	if (setjmp (png_jmpbuf (png))) {
		png_destroy_write_struct (&png, &info);
		free (wr.buf);
		free (row);
		return -1;
	}

	png_set_write_fn (png, &wr, wintest_png_write_cb, NULL);
	png_set_IHDR (png, info, (png_uint_32) bmp->w, (png_uint_32) bmp->h, 8,
		      PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
		      PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_write_info (png, info);

	//NOTE: PNG stores scanlines top-down like our top-down bmp: row 0 of the
	//NOTE: file is the top row, so feed the rows in order (an earlier revision
	//NOTE: reversed them and shipped every capture upside down). Swap BGRA to
	//NOTE: RGBA on the fly.
	row = malloc (bmp->w * 4);
	if (!row) {
		//NOTE: no write_end: the bytes in wr.buf are going back to malloc
		//NOTE either way, and a half-written PNG is not a shorter one.
		png_destroy_write_struct (&png, &info);
		free (wr.buf);
		return -1;
	}
	for (size_t y = 0; y < bmp->h; y++) {
		const uint8_t* src = bmp->px + y * bmp->w * 4;
		for (size_t x = 0; x < bmp->w; x++) {
			row[x * 4 + 0] = src[x * 4 + 2];
			row[x * 4 + 1] = src[x * 4 + 1];
			row[x * 4 + 2] = src[x * 4 + 0];
			row[x * 4 + 3] = src[x * 4 + 3];
		}
		png_write_row (png, row);
	}
	free (row);

	png_write_end (png, NULL);
	png_destroy_write_struct (&png, &info);

	*png_out = wr.buf;
	if (len_out) *len_out = wr.len;
	return 0;
}
