// wintest_hook.dll — the input hook wintest injects into the apps it launches.
//
// On load it opens the shared block named after its own pid (wintest created it
// before resuming the child, so there is no race), patches the user32 imports
// below in every loaded module's IAT, and marks the block alive. From
// then a stub reads the block and answers with synthetic state, falling through
// to the real API whenever there is nothing pending — an idle hook changes
// nothing an app can observe.
//
// Why IAT patching and not inline detours: no trampoline, so Control Flow Guard
// is not tripped and there is nothing to unwind. What it costs is a function
// resolved once through GetProcAddress and cached, which never goes through an
// IAT: the block's counts make that visible (the DLL is alive, the count is
// zero) rather than mysterious.
//
// Where the real entry points come from matters: the loader has already filled
// every import slot with the real address before this DLL runs, so the patch
// loop *takes the old value* instead of calling GetProcAddress. That keeps the
// whole install to memory reads and module enumeration — no loader-lock call in
// DllMain, which is the one thing this file must not do.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

#include "wintest_hook.h"
#include "hookpe.h"

#include <stdbool.h>
#include <string.h>

//NOTE: w64devkit's winuser.h has no RI_MOUSE_HARDWARE_DATA3 (the SDK names the
//NOTE 12 bytes that follow the header); the mouse report is the header plus a
//NOTE RAWMOUSE, and that is what a buffer has to hold.
#define WINTEST_HOOK_MOUSE_REPORT	(sizeof (RAWINPUTHEADER) + sizeof (RAWMOUSE))


//
//	state
//

// The block, mapped for the life of the process. NULL when it could not be
// opened, and every stub then falls straight through to the real API.
static volatile struct wintest_hook_abi* wintest_blk;
static HANDLE wintest_map;

// The real entry points, taken from the IAT slots before they were overwritten.
// One per hooked API, in wintest_hook_apis' order.
static void* wintest_real[WINTEST_HOOK_NCOUNTS];

// The window the app registered for raw input (see the pump below): set from the
// app's own RegisterRawInputDevices call, so it is declared up here with the
// other process state.
static volatile HWND wintest_target;

static const char* const wintest_hook_apis[WINTEST_HOOK_NCOUNTS] = {
	"GetAsyncKeyState",
	"GetKeyState",
	"GetRawInputData",
	"RegisterRawInputDevices",
	"GetRawInputBuffer",
	"GetQueueStatus",
	"MsgWaitForMultipleObjects",
	//NOTE: the Ex form shares one counter with the plain one: they are the same
	//NOTE wait, and an app that calls the Ex form is the same app waiting.
	"MsgWaitForMultipleObjectsEx",
	"GetForegroundWindow",
	"ClipCursor",
	"SetCursorPos",
	"ShowCursor",
};

static void
wintest_hook_block_name (wchar_t* buf, size_t cap, unsigned long pid)
{
	//NOTE: built by hand rather than with a printf family: mingw's swprintf is
	//NOTE the MS one unless __USE_MINGW_ANSI_STDIO is set. The name is a fixed
	//NOTE prefix and a number, and the prefix is the header's.
	static const wchar_t* prefix = WINTEST_HOOK_NAME_PREFIX;
	size_t plen = wcslen (prefix);
	wchar_t digits[12];
	size_t nd = 0;
	if (pid == 0) {
		digits[nd++] = L'0';
	} else {
		unsigned long v = pid;
		wchar_t rev[12];
		size_t nr = 0;
		while (v && nr < sizeof rev / sizeof *rev) {
			rev[nr++] = (wchar_t) (L'0' + (v % 10));
			v /= 10;
		}
		while (nr > 0 && nd < sizeof digits / sizeof *digits) digits[nd++] = rev[--nr];
	}
	if (plen + nd + 1 > cap) {
		buf[0] = L'\0';
		return;
	}
	memcpy (buf, prefix, plen * sizeof *prefix);
	for (size_t i = 0; i < nd; i++)
		buf[plen + i] = digits[i];
	buf[plen + nd] = L'\0';
}

// Which hooked API this name is, or -1.
static int
wintest_hook_api_index (const char* name)
{
	for (int i = 0; i < WINTEST_HOOK_NCOUNTS; i++)
		if (strcmp (wintest_hook_apis[i], name) == 0)
			return i;
	return -1;
}


//
//	the block
//

// Open the block named after this process. 0 success.
static int
wintest_hook_block_open (void)
{
	wchar_t name[64];
	wintest_hook_block_name (name, sizeof name / sizeof *name,
				 (unsigned long) GetCurrentProcessId ());
	if (!name[0]) return -1;
	//NOTE: the same session as wintest (the child inherits its station), so the
	//NOTE Local\ prefix is the right namespace.
	HANDLE map = OpenFileMappingW (FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
	if (!map) return -1;
	void* view = MapViewOfFile (map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
				    sizeof (struct wintest_hook_abi));
	if (!view) {
		CloseHandle (map);
		return -1;
	}
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) view;
	if (b->magic != WINTEST_HOOK_MAGIC || b->abi != WINTEST_HOOK_ABI) {
		UnmapViewOfFile (view);
		CloseHandle (map);
		return -1;
	}
	wintest_map = map;
	wintest_blk = b;
	return 0;
}

// Take the block under the seqlock: retry while a write is in flight. The caller
// gets a consistent snapshot in `snap` and the sequence number it was stable at.
static void
wintest_hook_snap (struct wintest_hook_abi* snap, uint32_t* seq_out)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	for (int spin = 0; spin < 64; spin++) {
		uint32_t a = b->seq;
		if (a & 1) {
			Sleep (0);
			continue;
		}
		*snap = *b;
		if (b->seq == a) {
			*seq_out = a;
			return;
		}
	}
	//NOTE: a writer that never settles is not worth spinning for: hand back what
	//NOTE was read and let the caller fall through to the real API.
	*snap = *b;
	*seq_out = 0xffffffffu;
}

// The writer's side of the protocol. Two writers exist — wintest feeding state
// and the stub clearing what it consumed — so the lock, not the sequence number,
// is what keeps them apart; `seq` is what lets a *reader* tell a torn snapshot.
static void
wintest_hook_write_begin (struct wintest_hook_abi* b)
{
	while (InterlockedExchange ((LONG*) &b->lock, 1))
		Sleep (0);
	b->seq += 1;		//NOTE: odd from here: a reader retries.
}

static void
wintest_hook_write_end (struct wintest_hook_abi* b)
{
	b->notify += 1;		//NOTE: one batch. The pump below posts one WM_INPUT per
				//NOTE bump, so what wintest fed is delivered once.
	b->seq += 1;		//NOTE: even again.
	InterlockedExchange ((LONG*) &b->lock, 0);
}


//
//	the stubs
//

// The synthetic bits of a key state: bit 0x01 is "down", 0x80 "changed since the
// last feed" — which is what the real API's 0x8000 toggle bit means to a poller.
static SHORT
wintest_hook_keybits (uint8_t ks, SHORT real)
{
	if (ks & 0x01) real |= 1;
	if (ks & 0x80) real |= (SHORT) 0x8000;
	return real;
}

typedef SHORT (WINAPI *wintest_hook_getstate_t) (int vk);

static SHORT WINAPI
wintest_hook_async (int vk)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_ASYNC]);
	SHORT r = wintest_real[WINTEST_HOOK_ASYNC]
		  ? ((wintest_hook_getstate_t) wintest_real[WINTEST_HOOK_ASYNC]) (vk) : 0;
	if (!b || (unsigned) vk >= (unsigned) sizeof b->key_state) return r;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	return wintest_hook_keybits (snap.key_state[(unsigned) vk], r);
}

static SHORT WINAPI
wintest_hook_keystate (int vk)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_KEYSTATE]);
	SHORT r = wintest_real[WINTEST_HOOK_KEYSTATE]
		  ? ((wintest_hook_getstate_t) wintest_real[WINTEST_HOOK_KEYSTATE]) (vk) : 0;
	if (!b || (unsigned) vk >= (unsigned) sizeof b->key_state) return r;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	//NOTE: GetKeyState's low-order byte is the key's state, the same shape as
	//NOTE GetAsyncKeyState's, so the same bits land in the same place.
	return wintest_hook_keybits (snap.key_state[(unsigned) vk], r);
}

typedef UINT (WINAPI *wintest_hook_rawdata_t) (HANDLE, UINT, LPVOID, UINT*, UINT);
//NOTE: the real signature is (const RAWINPUTDEVICE*, UINT ndev, UINT cbSize): the
//NOTE window is inside the array, in hwndTarget, which is what the pump below
//NOTE posts to — not an argument of its own.
typedef BOOL (WINAPI *wintest_hook_regdev_t) (const RAWINPUTDEVICE*, UINT, UINT);
typedef UINT (WINAPI *wintest_hook_rawbuf_t) (PRAWINPUT, UINT*, UINT);
typedef DWORD (WINAPI *wintest_hook_qstatus_t) (DWORD);
typedef DWORD (WINAPI *wintest_hook_msgwait_t) (DWORD, const HANDLE*, BOOL, DWORD, DWORD);
typedef DWORD (WINAPI *wintest_hook_msgwaitex_t) (DWORD, const HANDLE*, BOOL, DWORD, DWORD,
						  DWORD);

//NOTE: the uiCommand codes, straight from winuser.h: RID_INPUT is the report (the
//NOTE data, or its size when pData is NULL) and RID_HEADER is the header alone.
//NOTE Everything else — a device list, a properties query — is not about motion
//NOTE and goes to the real API untouched.
#define WINTEST_HOOK_RID_INPUT	RID_INPUT
#define WINTEST_HOOK_RID_HEADER	RID_HEADER

// Is there a report for an app to read? The one condition every raw stub tests
// before it answers anything of its own.
static bool
wintest_hook_pending (const struct wintest_hook_abi* s)
{
	return s->dx || s->dy || s->wheel || s->buttons;
}

// One mouse report out of the pending state, written to `out`, and the state
// consumed so the same motion is not reported twice. The size is what the report
// occupies; 0 when nothing was pending.
static UINT
wintest_hook_mouse_report (struct wintest_hook_abi* b, const struct wintest_hook_abi* snap,
			   HANDLE hdev, RAWINPUT* out)
{
	if (!wintest_hook_pending (snap)) return 0;
	memset (out, 0, sizeof *out);
	out->header.dwType = RIM_TYPEMOUSE;
	out->header.dwSize = (UINT) sizeof (RAWINPUTHEADER);
	out->header.hDevice = hdev;
	out->data.mouse.usButtonFlags = snap->buttons;
	out->data.mouse.lLastX = snap->dx;
	out->data.mouse.lLastY = snap->dy;
	//NOTE: RI_MOUSE_WHEEL carries the wheel delta in usButtonData, signed 16-bit
	//NOTE and already in WHEEL_DELTA units, exactly as the driver does.
	if (snap->wheel) {
		out->data.mouse.usButtonFlags |= (USHORT) WINTEST_HOOK_RB_WHEEL;
		out->data.mouse.usButtonData = (USHORT) (int16_t) snap->wheel;
	}
	//NOTE: the motion is consumed, so one agent motion is delivered once and a
	//NOTE later poll sees nothing: InterlockedExchangeAdd takes exactly what was
	//NOTE read, and a feed that landed meanwhile survives for the next report.
	InterlockedExchangeAdd ((LONG*) &b->dx, -snap->dx);
	InterlockedExchangeAdd ((LONG*) &b->dy, -snap->dy);
	InterlockedExchangeAdd ((LONG*) &b->wheel, -snap->wheel);
	//NOTE: the button flags are edges, not level state: they are reported once and
	//NOTE cleared, like the driver's, while the key state stays a level.
	if (snap->buttons) {
		wintest_hook_write_begin (b);
		b->buttons &= (uint8_t) ~snap->buttons;
		wintest_hook_write_end (b);
	}
	return (UINT) WINTEST_HOOK_MOUSE_REPORT;
}

static UINT WINAPI
wintest_hook_rawdata (HANDLE hRawInput, UINT uiCommand, LPVOID pData, UINT* pcbSize,
		      UINT cbSizeHeader)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_rawdata_t real =
		(wintest_hook_rawdata_t) wintest_real[WINTEST_HOOK_RAWDATA];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_RAWDATA]);
	//NOTE: not gated on what the app registered *through* the hook: an app that
	//NOTE registered before wintest injected (the usual order — a window comes up,
	//NOTE then the DLL lands) has registered for all we can see, and gating on it
	//NOTE would leave the whole raw path dead for exactly the apps it is for. The
	//NOTE gate that matters is the command and whether anything is pending.
	if (!b || !pcbSize
	    || (uiCommand != WINTEST_HOOK_RID_INPUT && uiCommand != WINTEST_HOOK_RID_HEADER))
		return real ? real (hRawInput, uiCommand, pData, pcbSize, cbSizeHeader) : 0;

	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	//NOTE: nothing synthetic pending: the app gets the real report, which is what
	//NOTE an idle hook has to do to be invisible.
	if (!wintest_hook_pending (&snap))
		return real ? real (hRawInput, uiCommand, pData, pcbSize, cbSizeHeader) : 0;

	//NOTE: RAWINPUTHEADER + RI_MOUSE_HARDWARE_DATA3 is what a mouse report is;
	//NOTE a buffer smaller than that cannot hold one, so say how big it needs to
	//NOTE be and leave it alone, the way the real API does.
	UINT need = (UINT) (WINTEST_HOOK_MOUSE_REPORT);
	//NOTE: the sizing call — pData NULL, pcbSize the answer — has to be answered
	//NOTE here too: hand it to the real API and it fails on a report this DLL
	//NOTE invented, the app reads 0, and the whole raw path stays dark (measured
	//NOTE 2026-12-29: the probe's first call is exactly this one).
	if (!pData) {
		*pcbSize = need;
		return need;
	}
	//NOTE: RID_HEADER wants the header alone: the type is what an app reads it
	//NOTE for, and a report of the kind below is the only kind this DLL invents.
	if (uiCommand == WINTEST_HOOK_RID_HEADER) {
		if (*pcbSize < sizeof (RAWINPUTHEADER)) {
			*pcbSize = (UINT) sizeof (RAWINPUTHEADER);
			return (UINT) sizeof (RAWINPUTHEADER);
		}
		RAWINPUTHEADER hd;
		memset (&hd, 0, sizeof hd);
		hd.dwType = RIM_TYPEMOUSE;
		hd.dwSize = (UINT) sizeof (RAWINPUTHEADER);
		hd.hDevice = hRawInput;
		memcpy (pData, &hd, sizeof hd);
		*pcbSize = (UINT) sizeof (RAWINPUTHEADER);
		return (UINT) sizeof (RAWINPUTHEADER);
	}
	if (*pcbSize < need) {
		*pcbSize = need;
		return need;
	}
	RAWINPUT ri;
	UINT n = wintest_hook_mouse_report (b, &snap, hRawInput, &ri);
	if (!n) return real ? real (hRawInput, uiCommand, pData, pcbSize, cbSizeHeader) : 0;
	memcpy (pData, &ri, n);
	*pcbSize = n;
	return n;
}

static BOOL WINAPI
wintest_hook_regdev (const RAWINPUTDEVICE* devices, UINT ndev, UINT cbSize)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_REGDEV]);
	wintest_hook_regdev_t real = (wintest_hook_regdev_t) wintest_real[WINTEST_HOOK_REGDEV];
	if (!b || !devices || !ndev)
		return real ? real (devices, ndev, cbSize) : FALSE;
	//NOTE: recorded before the real call, so an app that registers and then
	//NOTE immediately asks for a report still sees its own device type. The bits
	//NOTE are the RIM_TYPE_* values, which is what the report names.
	wintest_hook_write_begin (b);
	for (UINT i = 0; i < ndev && i < 16; i++) {
		//NOTE: the window the app wants its reports on. NULL means "whichever
		//NOTE window is current", which is what SDL's relative mouse mode
		//NOTE registers with, so the pump falls back to the foreground one.
		if (devices[i].hwndTarget && IsWindow (devices[i].hwndTarget))
			wintest_target = devices[i].hwndTarget;
		if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x02)
			b->registered |= WINTEST_HOOK_REG_MOUSE;
		else if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x06)
			b->registered |= WINTEST_HOOK_REG_KEYBOARD;
		else if (devices[i].usUsagePage == 0x07)
			b->registered |= WINTEST_HOOK_REG_KEYBOARD;
	}
	wintest_hook_write_end (b);
	return real ? real (devices, ndev, cbSize) : FALSE;
}

// GetRawInputBuffer: the pull form, which is what an app that reads its own raw
// queue uses (SDL's raw-input thread is one; this DLL's own SDL2 does not, but
// newer SDLs do, and an app may mix the two). One report per call, the pending
// state consumed, and the real API for anything else.
static UINT WINAPI
wintest_hook_rawbuf (PRAWINPUT pData, UINT* pcbSize, UINT cbSizeHeader)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_rawbuf_t real = (wintest_hook_rawbuf_t) wintest_real[WINTEST_HOOK_RAWBUF];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_RAWBUF]);
	if (!b || !pcbSize) return real ? real (pData, pcbSize, cbSizeHeader) : 0;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!wintest_hook_pending (&snap))
		return real ? real (pData, pcbSize, cbSizeHeader) : 0;
	UINT need = (UINT) WINTEST_HOOK_MOUSE_REPORT;
	//NOTE: the sizing call, and a buffer too small for the report: both say how big
	//NOTE it has to be and write nothing, exactly as the real API does.
	if (!pData || *pcbSize < need) {
		*pcbSize = need;
		return need;
	}
	RAWINPUT ri;
	UINT n = wintest_hook_mouse_report (b, &snap, NULL, &ri);
	if (!n) return real ? real (pData, pcbSize, cbSizeHeader) : 0;
	memcpy (pData, &ri, n < *pcbSize ? n : *pcbSize);
	*pcbSize = n;
	return n;
}

// GetQueueStatus: the flag an app waits raw input on. Nothing wintest posts sets
// QS_RAWINPUT (measured 2026-12-29: PostMessage of WM_INPUT leaves it clear), so
// while synthetic input is pending the bit is reported here — both words, since
// the high one is "raw input is pending *now*", which is what a waiter tests.
static DWORD WINAPI
wintest_hook_queuestatus (DWORD flags)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_qstatus_t real = (wintest_hook_qstatus_t) wintest_real[WINTEST_HOOK_QUEUESTATUS];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_QUEUESTATUS]);
	DWORD r = real ? real (flags) : 0;
	if (!b || !(flags & QS_RAWINPUT)) return r;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!wintest_hook_pending (&snap)) return r;
	return r | (DWORD) (QS_RAWINPUT | (QS_RAWINPUT << 16));
}

// MsgWaitForMultipleObjects(+Ex): the waiter, not a filter. An app that pulls raw
// input from its own thread blocks here on QS_RAWINPUT — SDL's raw-input thread
// does, with INFINITE — and nothing wintest can post wakes it, so the wait is
// served in slices instead: each slice asks the real API for a short wait, and a
// feed that lands during one is answered the moment it is seen. Without this a
// relative-mouse app never reads a synthetic report at all, however good the
// stubs above are (measured 2026-12-29 on SDL 2.30.7: the raw thread stayed
// blocked and GetRawInputData was never called).
//
//NOTE: only waits whose mask asks for QS_RAWINPUT are sliced; every other wait —
//NOTE and every call from an app with nothing pending — goes to the real API with
//NOTE its own arguments untouched, so an app's timing is its own.
#define WINTEST_HOOK_WAIT_SLICE_MS	20

static DWORD
wintest_hook_msgwait (int which, DWORD nCount, const HANDLE* pHandles, BOOL fAlertable,
		      DWORD dwMilliseconds, DWORD dwWakeMask, DWORD dwFlags)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	void* fn = wintest_real[which];
	if (b) InterlockedIncrement ((LONG*) &b->counts[which]);
	if (!b || !fn || !(dwWakeMask & QS_RAWINPUT)) {
		//NOTE: not this DLL's business: the real wait, with the caller's own
		//NOTE arguments, whether it is the plain form or the Ex one.
		if (which == WINTEST_HOOK_MSGWAITEMS)
			return ((wintest_hook_msgwaitex_t) fn) (nCount, pHandles, fAlertable,
								dwMilliseconds, dwWakeMask, dwFlags);
		return ((wintest_hook_msgwait_t) fn) (nCount, pHandles, fAlertable,
						      dwMilliseconds, dwWakeMask);
	}
	DWORD left = dwMilliseconds;
	for (;;) {
		struct wintest_hook_abi snap;
		uint32_t seq;
		wintest_hook_snap (&snap, &seq);
		if (wintest_hook_pending (&snap)) {
			//NOTE: the budget bounds an app that waits and then never reads:
			//NOTE the read consumes the state, so one feed normally costs one
			//NOTE wakeup, and the rest is only for a loop that ignores it.
			if (InterlockedDecrement ((LONG*) &b->wake_budget) >= 0)
				return WAIT_OBJECT_0 + nCount;
			InterlockedIncrement ((LONG*) &b->wake_budget);
		}
		DWORD slice = left == INFINITE ? WINTEST_HOOK_WAIT_SLICE_MS
					       : (left < WINTEST_HOOK_WAIT_SLICE_MS ? left
										   : WINTEST_HOOK_WAIT_SLICE_MS);
		DWORD r;
		if (which == WINTEST_HOOK_MSGWAITEMS)
			r = ((wintest_hook_msgwaitex_t) fn) (nCount, pHandles, fAlertable, slice,
							     dwWakeMask, dwFlags);
		else
			r = ((wintest_hook_msgwait_t) fn) (nCount, pHandles, fAlertable, slice,
							   dwWakeMask);
		if (r != WAIT_TIMEOUT) return r;
		if (left == INFINITE) continue;
		if (left <= slice) return WAIT_TIMEOUT;
		left -= slice;
	}
}

static DWORD WINAPI
wintest_hook_msgwait_plain (DWORD nCount, const HANDLE* pHandles, BOOL fAlertable,
			    DWORD dwMilliseconds, DWORD dwWakeMask)
{
	return wintest_hook_msgwait (WINTEST_HOOK_MSGWAIT, nCount, pHandles, fAlertable,
				     dwMilliseconds, dwWakeMask, 0);
}

static DWORD WINAPI
wintest_hook_msgwait_ex (DWORD nCount, const HANDLE* pHandles, BOOL fAlertable,
			 DWORD dwMilliseconds, DWORD dwWakeMask, DWORD dwFlags)
{
	return wintest_hook_msgwait (WINTEST_HOOK_MSGWAITEMS, nCount, pHandles, fAlertable,
				     dwMilliseconds, dwWakeMask, dwFlags);
}

// GetForegroundWindow: the desktop's foreground window, which on the agent
// desktop there is none of (measured 2026-12-29 — NULL from the app's own thread,
// not only from wintest's agent thread). An app that gates input on it then never
// reads anything: SDL's WM_INPUT case breaks out unless its window *is* the
// foreground window, so a relative-mouse app on the agent desktop would ignore
// every report this hook delivers. The calling thread's own active window is the
// honest answer for a window of this process, and only when the real call has
// nothing to say is it given.
typedef HWND (WINAPI *wintest_hook_getforeground_t) (void);

static HWND WINAPI
wintest_hook_getforeground (void)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_getforeground_t real =
		(wintest_hook_getforeground_t) wintest_real[WINTEST_HOOK_FOREGROUND];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_FOREGROUND]);
	HWND r = real ? real () : NULL;
	if (r || !b) return r;
	GUITHREADINFO gi = { 0 };
	gi.cbSize = sizeof gi;
	if (!GetGUIThreadInfo (GetCurrentThreadId (), &gi) || !gi.hwndActive) return NULL;
	DWORD pid = 0;
	GetWindowThreadProcessId (gi.hwndActive, &pid);
	//NOTE: only this process's own window: another process's active window is not
	//NOTE something this DLL would invent an answer for.
	return pid == (DWORD) GetCurrentProcessId () ? gi.hwndActive : NULL;
}

// The three cursor calls, and the only three the hook answers instead of passing
// on. Measured 2026-12-29: the clip rectangle ClipCursor sets is session state, so
// an app on the agent desktop clips the cursor the user is moving — a process on
// the user's own desktop, calling nothing itself, read a 1x1 rectangle at the
// cursor's position while an SDL app here was in relative mouse mode. SetCursorPos
// is the same story for the warp half: it moves the user's cursor to where an app
// on a desktop with no cursor thinks the cursor is. ShowCursor would hide it.
//
// None of the three is worth anything to the app here: the agent desktop shows no
// cursor, GetCursorPos reads whatever that desktop keeps, and the app is fed
// deltas through the raw path. So they are counted — describe_window says what an
// app asked for — and stopped.
typedef BOOL (WINAPI *wintest_hook_clipcursor_t) (const RECT*);

static BOOL WINAPI
wintest_hook_clipcursor (const RECT* rc)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	(void) rc;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPCURSOR]);
	return TRUE;
}

typedef BOOL (WINAPI *wintest_hook_setcursorpos_t) (int, int);

static BOOL WINAPI
wintest_hook_setcursorpos (int x, int y)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	(void) x;
	(void) y;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_SETCURSORPOS]);
	return TRUE;
}

typedef int (WINAPI *wintest_hook_showcursor_t) (BOOL);

static int WINAPI
wintest_hook_showcursor (BOOL bShow)
{
	struct wintest_hook_abi* block = (struct wintest_hook_abi*) wintest_blk;
	(void) bShow;
	if (block) InterlockedIncrement ((LONG*) &block->counts[WINTEST_HOOK_SHOWCURSOR]);
	//NOTE: 1, the count ShowCursor returns when the cursor is shown: the honest
	//NOTE answer for a desktop that never hid it.
	return 1;
}


//
//	the pump: delivering raw input
//
// RegisterRawInputDevices is a promise of *events*: the app waits for WM_INPUT
// and only then asks for a report, so patching GetRawInputData alone would leave
// an app in relative mouse mode never calling it at all. So this DLL runs one
// thread that posts WM_INPUT to the window the app registered, with an HRAWINPUT
// of its own — the app reads the report through the patched GetRawInputData, on
// the path it already reads real input on.
//
// `notify` is what keeps that honest: wintest bumps it once per feed, so each
// batch is posted once. An app that ignores WM_INPUT is not spammed, and an idle
// hook posts nothing.
//
// The headers are handed out from a small pool: the app reads one while it is
// handling the message, and 32 in flight is far more than a frame of input.

#define WINTEST_HOOK_POOL	32
#define WINTEST_HOOK_PUMP_MS	4			//NOTE: while a report is outstanding.
#define WINTEST_HOOK_IDLE_MS	64			//NOTE: and while nothing is.

static RAWINPUT wintest_pool[WINTEST_HOOK_POOL];
static volatile LONG wintest_pool_next;
static volatile LONG wintest_pump_on;

// The window to post to, best first: the one the app registered for, then the one
// wintest is driving (every feed names it, and an app that registered before the
// DLL landed never says so through the hook), then the current window — but only
// when it belongs to this process.
static HWND
wintest_hook_target (void)
{
	HWND t = wintest_target;
	if (t && IsWindow (t)) return t;
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) {
		HWND driven = (HWND) (uintptr_t) b->target;
		if (driven && IsWindow (driven)) return driven;
	}
	HWND fg = GetForegroundWindow ();
	if (!fg) return NULL;
	DWORD pid = 0;
	GetWindowThreadProcessId (fg, &pid);
	return pid == (DWORD) GetCurrentProcessId () ? fg : NULL;
}

// Post one mouse report's WM_INPUT. The header says what kind of report this is;
// its payload is filled by the GetRawInputData stub when the app asks for it.
static void
wintest_hook_post (void)
{
	HWND hwnd = wintest_hook_target ();
	if (!hwnd) return;
	LONG i = InterlockedIncrement (&wintest_pool_next);
	RAWINPUT* ri = &wintest_pool[((unsigned) i) % WINTEST_HOOK_POOL];
	ri->header.dwType = RIM_TYPEMOUSE;
	ri->header.dwSize = sizeof (RAWINPUTHEADER);
	//NOTE: a stand-in for a device handle: nothing in-process can look it up, and
	//NOTE the stub answers RID_INPUT from the block whatever it is given.
	ri->header.hDevice = (HANDLE) (uintptr_t) 0xdeadbeef;
	ri->header.wParam = 0;
	PostMessageW (hwnd, WM_INPUT, 0, (LPARAM) &ri->header);
}

static DWORD WINAPI
wintest_hook_pump (LPVOID arg)
{
	(void) arg;
	bool seen = false;
	uint32_t last = 0;
	while (wintest_pump_on) {
		if (!wintest_blk) return 0;
		struct wintest_hook_abi snap;
		uint32_t seq;
		wintest_hook_snap (&snap, &seq);
		//NOTE: only what a raw report can carry counts as deliverable: a key the
		//NOTE app polls is already answered by the stub, with no message. What
		//NOTE the app registered for is not a condition — an app that registered
		//NOTE before the DLL was injected is invisible to us, and a window that
		//NOTE never registered simply never reads the WM_INPUT this posts.
		bool pending = (snap.dx || snap.dy || snap.wheel || snap.buttons);
		if (seen && snap.notify != last && pending)
			wintest_hook_post ();
		seen = true;
		last = snap.notify;
		Sleep (pending ? WINTEST_HOOK_PUMP_MS : WINTEST_HOOK_IDLE_MS);
	}
	return 0;
}


//
//	the install
//

// The in-process reader: a memcpy, so every range handed to the walker has to be
// inside the module it came from (see hookpe.h).
static int
wintest_hook_read_local (void* arg, uintptr_t addr, void* buf, size_t len)
{
	(void) arg;
	if (!addr || !buf) return -1;
	memcpy (buf, (const void*) addr, len);
	return 0;
}

// Patch one import whose name we know: the slot's current value is the real
// entry point (the loader put it there), so it is saved and replaced.
struct wintest_hook_patch {
	size_t n;
	int have[WINTEST_HOOK_NCOUNTS];
};

// The stub for a hooked API, in the table's own order. A switch rather than a
// chain of ternaries now that there are nine: the chain had grown to the point
// where the last arm was "whatever is left", which is how a new API would have
// been patched with the wrong stub.
static void*
wintest_hook_stub (int id)
{
	switch (id) {
	case WINTEST_HOOK_ASYNC:		return (void*) wintest_hook_async;
	case WINTEST_HOOK_KEYSTATE:		return (void*) wintest_hook_keystate;
	case WINTEST_HOOK_RAWDATA:		return (void*) wintest_hook_rawdata;
	case WINTEST_HOOK_REGDEV:		return (void*) wintest_hook_regdev;
	case WINTEST_HOOK_RAWBUF:		return (void*) wintest_hook_rawbuf;
	case WINTEST_HOOK_QUEUESTATUS:		return (void*) wintest_hook_queuestatus;
	case WINTEST_HOOK_MSGWAIT:		return (void*) wintest_hook_msgwait_plain;
	case WINTEST_HOOK_MSGWAITEMS:		return (void*) wintest_hook_msgwait_ex;
	case WINTEST_HOOK_FOREGROUND:		return (void*) wintest_hook_getforeground;
	case WINTEST_HOOK_CLIPCURSOR:		return (void*) wintest_hook_clipcursor;
	case WINTEST_HOOK_SETCURSORPOS:		return (void*) wintest_hook_setcursorpos;
	case WINTEST_HOOK_SHOWCURSOR:		return (void*) wintest_hook_showcursor;
	default:				return NULL;
	}
}

static void
wintest_hook_patch_cb (void* arg, const char* dll, const char* func, uintptr_t iat)
{
	(void) dll;
	struct wintest_hook_patch* p = (struct wintest_hook_patch*) arg;
	int id = wintest_hook_api_index (func);
	if (id < 0) return;
	void* stub = wintest_hook_stub (id);
	if (!stub) return;
	void** slot = (void**) iat;
	void* real = *slot;
	if (!real) return;		//NOTE: an unbound slot: nothing to save or patch.
	if (!p->have[id]) {
		wintest_real[id] = real;
		p->have[id] = 1;
	}
	//NOTE: the page has to be writable to patch it, and an IAT is not always: a
	//NOTE system DLL's own import table sits in a read-only section (measured
	//NOTE 2026-12-29 — writing user32's own GetKeyState slot faulted, and the load
	//NOTE came back ERROR_DLL_INIT_FAILED with the process still alive). So the
	//NOTE page is made writable for the write and put straight back; a slot whose
	//NOTE protection cannot be changed is left alone, and the count says so.
	DWORD old = 0;
	DWORD after = 0;
	if (!VirtualProtect (slot, sizeof (void*), PAGE_READWRITE, &old)) return;
	*slot = wintest_hook_stub (id);
	VirtualProtect (slot, sizeof (void*), old, &after);
	p->n++;
}

// This module's readable extent: how far forward from its base the loader's
// committed pages run, up to a ceiling. VirtualQuery is a kernel call and the
// loop is a handful of syscalls per module, which keeps the install free of any
// loader-lock call.
//
//NOTE: the extent is a "may I read this" bound, not the image size: the loader
//NOTE commits section by section, so the first region is usually smaller than the
//NOTE image. What keeps the walk inside the module is the image's own
//NOTE SizeOfImage, which the walker takes as the smaller of the two.
#define WINTEST_HOOK_MAX_EXTENT	(64u << 20)

static size_t
wintest_hook_module_extent (HMODULE mod)
{
	size_t total = 0;
	uintptr_t p = (uintptr_t) mod;
	while (total < WINTEST_HOOK_MAX_EXTENT) {
		MEMORY_BASIC_INFORMATION mbi;
		memset (&mbi, 0, sizeof mbi);
		if (!VirtualQuery ((void*) p, &mbi, sizeof mbi)) break;
		if (mbi.State != MEM_COMMIT || !mbi.RegionSize) break;
		total += (size_t) mbi.RegionSize;
		uintptr_t next = (uintptr_t) mbi.BaseAddress + (size_t) mbi.RegionSize;
		if (next <= p) break;
		p = next;
	}
	return total;
}

// Walk every loaded module and patch what it imports. Returns the number of
// slots patched; the block's `modules` counts the modules that had at least one.
static size_t
wintest_hook_install (void)
{
	static HMODULE mods[512];
	DWORD cb = 0;
	if (!EnumProcessModulesEx (GetCurrentProcess (), mods, sizeof mods, &cb,
				   LIST_MODULES_ALL))
		return 0;
	size_t nmods = cb / sizeof (HMODULE);
	if (!nmods) return 0;
	if (nmods > sizeof mods / sizeof *mods) nmods = sizeof mods / sizeof *mods;

	struct wintest_hook_patch patch = { 0 };
	size_t nmodules = 0;
	for (size_t i = 0; i < nmods; i++) {
		HMODULE mod = mods[i];
		if (!mod) continue;
		size_t size = wintest_hook_module_extent (mod);
		if (!size) continue;
		size_t before = patch.n;
		wintest_pe_imports ((uintptr_t) mod, size, wintest_hook_read_local, NULL,
				    wintest_hook_patch_cb, &patch);
		if (patch.n > before) nmodules++;
	}
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) {
		b->modules = (uint32_t) nmodules;
		//NOTE: last, so `alive` never says "the patches are in" before they
		//NOTE are: a reader that sees it treats the block as live.
		b->alive = 1;
	}
	return patch.n;
}


//
//	DllMain
//

BOOL APIENTRY
DllMain (HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
	(void) hinst;
	(void) reserved;
	if (reason != DLL_PROCESS_ATTACH) return TRUE;
	DisableThreadLibraryCalls (hinst);
	//NOTE: everything here runs under the loader lock, which is why the install is
	//NOTE limited to module enumeration and memory reads (plus the page protection
	//NOTE one patch needs). Failure is silent and total: no block means every stub
	//NOTE falls through to the real API, and wintest's report says hook=none.
	if (wintest_hook_block_open ()) return TRUE;
	wintest_hook_install ();
	//NOTE: the pump thread is started here, under the loader lock. CreateThread
	//NOTE takes no loader lock, and until DllMain returns the thread does nothing
	//NOTE but sleep and read the block, so there is nothing for the lock to
	//NOTE guard; it starts posting only once wintest has fed it, which cannot
	//NOTE have happened yet.
	wintest_pump_on = 1;
	CreateThread (NULL, 0, wintest_hook_pump, NULL, 0, NULL);
	return TRUE;
}
