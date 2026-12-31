// wintest_hook.dll — the input hook wintest injects into the apps it launches.
//
// On load it opens the shared block named after its own pid (wintest created it
// before resuming the child, so there is no race), patches the imports below —
// user32, plus shell32's Shell_NotifyIcon — in every loaded module's IAT, and
// marks the block alive. From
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

// The import names this DLL patches, each with the counter it feeds: one name
// per API, except the A/W families — one API in several spellings, sharing the
// counter the report speaks of (the API, not the spelling).
struct wintest_hook_apient {
	const char* name;
	int id;
};

static const struct wintest_hook_apient wintest_hook_apis[] = {
	{ "GetAsyncKeyState", WINTEST_HOOK_ASYNC },
	{ "GetKeyState", WINTEST_HOOK_KEYSTATE },
	{ "GetRawInputData", WINTEST_HOOK_RAWDATA },
	{ "RegisterRawInputDevices", WINTEST_HOOK_REGDEV },
	{ "GetRawInputBuffer", WINTEST_HOOK_RAWBUF },
	{ "GetQueueStatus", WINTEST_HOOK_QUEUESTATUS },
	{ "MsgWaitForMultipleObjects", WINTEST_HOOK_MSGWAIT },
	//NOTE: the Ex form shares one counter with the plain one: they are the same
	//NOTE wait, and an app that calls the Ex form is the same app waiting.
	{ "MsgWaitForMultipleObjectsEx", WINTEST_HOOK_MSGWAITEMS },
	{ "GetForegroundWindow", WINTEST_HOOK_FOREGROUND },
	{ "ClipCursor", WINTEST_HOOK_CLIPCURSOR },
	{ "SetCursorPos", WINTEST_HOOK_SETCURSORPOS },
	{ "ShowCursor", WINTEST_HOOK_SHOWCURSOR },
	{ "GetCursorPos", WINTEST_HOOK_GETCURSORPOS },
	{ "GetClipCursor", WINTEST_HOOK_GETCLIPCURSOR },
	{ "GetKeyboardState", WINTEST_HOOK_GETKBSTATE },
	{ "SetKeyboardState", WINTEST_HOOK_SETKBSTATE },
	{ "GetSystemMetrics", WINTEST_HOOK_SYSMETRICS },
	{ "SystemParametersInfoA", WINTEST_HOOK_SPI },
	{ "SystemParametersInfoW", WINTEST_HOOK_SPI },
	{ "EnumDisplayMonitors", WINTEST_HOOK_ENUMMON },
	{ "GetMonitorInfoA", WINTEST_HOOK_MONINFO },
	{ "GetMonitorInfoW", WINTEST_HOOK_MONINFO },
	{ "QueryDisplayConfig", WINTEST_HOOK_QDC },
	{ "ChangeDisplaySettingsA", WINTEST_HOOK_CHANGEDISP },
	{ "ChangeDisplaySettingsW", WINTEST_HOOK_CHANGEDISP },
	{ "ChangeDisplaySettingsExA", WINTEST_HOOK_CHANGEDISP },
	{ "ChangeDisplaySettingsExW", WINTEST_HOOK_CHANGEDISP },
	{ "SetDisplayConfig", WINTEST_HOOK_SETDC },
	{ "RegisterHotKey", WINTEST_HOOK_REGHOTKEY },
	{ "UnregisterHotKey", WINTEST_HOOK_UNREGHOTKEY },
	{ "OpenClipboard", WINTEST_HOOK_CLIPOPEN },
	{ "CloseClipboard", WINTEST_HOOK_CLIPCLOSE },
	{ "EmptyClipboard", WINTEST_HOOK_CLIPEMPTY },
	{ "SetClipboardData", WINTEST_HOOK_CLIPSET },
	{ "GetClipboardData", WINTEST_HOOK_CLIPGET },
	{ "EnumClipboardFormats", WINTEST_HOOK_CLIPENUM },
	{ "IsClipboardFormatAvailable", WINTEST_HOOK_CLIPAVAIL },
	{ "GetClipboardSequenceNumber", WINTEST_HOOK_CLIPSEQ },
	//NOTE: the first non-user32 API. Shell_NotifyIcon lives in shell32, and the
	//NOTE patcher matches by name across every loaded module's imports (it does not
	//NOTE filter on the DLL), so an app's shell32 import is patched like any user32
	//NOTE one — no shell32-specific walking needed.
	{ "Shell_NotifyIconW", WINTEST_HOOK_NOTIFYICON },
	{ "Shell_NotifyIconA", WINTEST_HOOK_NOTIFYICON },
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
	size_t n = sizeof (wintest_hook_apis) / sizeof *wintest_hook_apis;
	for (size_t i = 0; i < n; i++)
		if (strcmp (wintest_hook_apis[i].name, name) == 0)
			return wintest_hook_apis[i].id;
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
				    WINTEST_HOOK_BLOCK_SIZE);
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

//NOTE: the quiet end: the lock released and the sequence even again, but no
//NOTE notify bump. For writers whose change is not a feed batch — the hotkey
//NOTE stubs, the pump clearing a fire — where a bump would make the pump post a
//NOTE WM_INPUT for state wintest never fed.
static void
wintest_hook_write_end_quiet (struct wintest_hook_abi* b)
{
	b->seq += 1;		//NOTE: even again.
	InterlockedExchange ((LONG*) &b->lock, 0);
}

//NOTE: the plain lock: mutual exclusion with the writers, without the sequence
//NOTE dance. For the stubs that copy the clipboard bytes, which live past the
//NOTE snapshot's header: a writer holds the lock across its whole write, so a
//NOTE reader that takes it too cannot catch the bytes half-changed — and the
//NOTE seqlock's retry would not help, the bytes not being in the snapshot.
static void
wintest_hook_read_lock (struct wintest_hook_abi* b)
{
	while (InterlockedExchange ((LONG*) &b->lock, 1))
		Sleep (0);
}

static void
wintest_hook_read_unlock (struct wintest_hook_abi* b)
{
	InterlockedExchange ((LONG*) &b->lock, 0);
}


//
//	the stubs
//

// The two key-state reads, split because the SDK gives their bits different
// meanings: bit 15 is "down" in both, but bit 0 is "changed since the last call"
// for GetAsyncKeyState (consumed on the read, so an app acting on an edge fires
// once) and a toggle for GetKeyState, which a virtual keyboard has no use for —
// its CapsLock is off, so that bit stays 0. Both are answered from the block
// alone: the real API's answer would be the machine's physical keyboard, which
// the agent never typed (the keyboard's version of not letting the host cursor
// through), so there is no fall-through here.
//NOTE: the old single mapping put the block's 0x80 bit into result bit 0x8000
//NOTE for both APIs, which read a *released* key as down forever and never
//NOTE consumed the edge; a probe polling the documented & 1 idiom happened to
//NOTE pass over it.
static SHORT
wintest_hook_async_bits (struct wintest_hook_abi* b, int vk, uint8_t ks)
{
	SHORT r = 0;
	if (ks & 0x01) r |= (SHORT) 0x8000;
	if (ks & 0x80) {
		r |= 1;
		//NOTE: consumed under the writer's lock: one reader gets the edge, and
		//NOTE a poller that asks again sees a level, not a repeating change.
		wintest_hook_write_begin (b);
		b->key_state[(unsigned) vk] &= (uint8_t) ~0x80;
		wintest_hook_write_end (b);
	}
	return r;
}

//NOTE: no saved-real typedef for the two key-state reads: they are answered from
//NOTE the block alone now (see above), so there is nothing to fall through to.

static SHORT WINAPI
wintest_hook_async (int vk)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_ASYNC]);
	if (!b || (unsigned) vk >= (unsigned) sizeof b->key_state) return 0;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	return wintest_hook_async_bits (b, vk, snap.key_state[(unsigned) vk]);
}

static SHORT WINAPI
wintest_hook_keystate (int vk)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_KEYSTATE]);
	if (!b || (unsigned) vk >= (unsigned) sizeof b->key_state) return 0;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	SHORT r = 0;
	if (snap.key_state[(unsigned) vk] & 0x01) r |= (SHORT) 0x8000;
	//NOTE: bit 0 stays 0: wintest has no toggle model (see above).
	return r;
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

// The cursor's six calls, and the only six the hook answers instead of passing
// on. Measured 2026-12-29: the clip rectangle ClipCursor sets is session state, so
// an app on the agent desktop clips the cursor the user is moving — a process on
// the user's own desktop, calling nothing itself, read a 1x1 rectangle at the
// cursor's position while an SDL app here was in relative mouse mode. SetCursorPos
// is the same story for the warp half. And there is nothing honest to pass the
// reads through to either: there is no per-desktop cursor in Windows, GetCursorPos
// answers 0,0 from an app here (the call requires the input desktop to be the
// current one), and a session clip is not this app's to see.
//
// So the hook keeps a *virtual cursor* for the app — the position, the clip and
// ShowCursor's counter, all in the block — that wintest anchors on every pointer
// primitive (src/hook.c's wintest_hook_set_cursor publishes the same screen point
// a posted WM_MOUSEMOVE is derived from, so the two paths never disagree), the
// app's own SetCursorPos/ClipCursor move between feeds, and nothing about it can
// reach the machine the user is sitting at. The counts say what an app asked for.

// The seed position for a cursor nobody has placed yet: the client-area centre of
// the window wintest is driving, or its window rect when the client is unknown,
// or the calling thread's active window after that. An app that asks before the
// first primitive lands still gets "somewhere inside the window", which is what
// a consistent cursor needs more than 0,0 (which is outside every frame).
static bool
wintest_hook_seed (POINT* out)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	HWND t = b ? (HWND) (uintptr_t) b->target : NULL;
	if (t && !IsWindow (t)) t = NULL;
	if (!t) {
		GUITHREADINFO gi = { 0 };
		gi.cbSize = sizeof gi;
		if (GetGUIThreadInfo (GetCurrentThreadId (), &gi)) t = gi.hwndActive;
	}
	if (!t || !IsWindow (t)) return false;
	RECT rc;
	if (GetClientRect (t, &rc) && !IsRectEmpty (&rc)) {
		POINT o = { 0, 0 };
		ClientToScreen (t, &o);
		out->x = (int) o.x + (rc.left + rc.right) / 2;
		out->y = (int) o.y + (rc.top + rc.bottom) / 2;
		return true;
	}
	if (GetWindowRect (t, &rc) && !IsRectEmpty (&rc)) {
		out->x = (rc.left + rc.right) / 2;
		out->y = (rc.top + rc.bottom) / 2;
		return true;
	}
	return false;
}

// Clamp a position into the virtual clip, the way the OS clamps into the session
// one ("if the new coordinates are not within the screen rectangle set by the
// most recent ClipCursor call, the system automatically adjusts").
static void
wintest_hook_clamp (int32_t* x, int32_t* y, const struct wintest_hook_abi* s)
{
	if (!s->has_clip) return;
	if (*x < s->vclip_left) *x = s->vclip_left;
	if (*x > s->vclip_right - 1) *x = s->vclip_right - 1;
	if (*y < s->vclip_top) *y = s->vclip_top;
	if (*y > s->vclip_bottom - 1) *y = s->vclip_bottom - 1;
}

typedef BOOL (WINAPI *wintest_hook_clipcursor_t) (const RECT*);

static BOOL WINAPI
wintest_hook_clipcursor (const RECT* rc)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPCURSOR]);
	if (!b) return TRUE;
	if (!rc) {
		b->has_clip = 0;
		return TRUE;
	}
	b->vclip_left = rc->left;
	b->vclip_top = rc->top;
	b->vclip_right = rc->right;
	b->vclip_bottom = rc->bottom;
	b->has_clip = 1;
	//NOTE: the current position is clamped into the new clip, as the OS does when
	//NOTE a clip closes in around the cursor.
	int32_t x = b->vx;
	int32_t y = b->vy;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	wintest_hook_clamp (&x, &y, &snap);
	b->vx = x;
	b->vy = y;
	b->has_v = 1;
	return TRUE;
}

typedef BOOL (WINAPI *wintest_hook_setcursorpos_t) (int, int);

static BOOL WINAPI
wintest_hook_setcursorpos (int x, int y)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_SETCURSORPOS]);
	if (!b) return TRUE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	wintest_hook_clamp (&x, &y, &snap);
	b->vx = x;
	b->vy = y;
	b->has_v = 1;
	return TRUE;
}

typedef int (WINAPI *wintest_hook_showcursor_t) (BOOL);

static int WINAPI
wintest_hook_showcursor (BOOL bShow)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_SHOWCURSOR]);
	if (!b) return 1;
	//NOTE: the OS's own counter, emulated: starts at 1 (shown), ++ on show and --
	//NOTE on hide, clamped to the same [-120, 120] the real one clamps to. The
	//NOTE session's counter is left alone; the return is the new count, negative
	//NOTE while hidden, exactly as the real API's.
	int32_t c = b->show_count;
	c += bShow ? 1 : -1;
	if (c > 120) c = 120;
	if (c < -120) c = -120;
	b->show_count = c;
	return c;
}

// GetCursorPos: the virtual cursor. Never the real API's — on this desktop it
// answers 0,0 (measured, and documented: the call requires the input desktop to
// be the current one), which is a cursor outside every window.
typedef BOOL (WINAPI *wintest_hook_getcursorpos_t) (LPPOINT);

static BOOL WINAPI
wintest_hook_getcursorpos (LPPOINT lpPoint)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_GETCURSORPOS]);
	if (!b || !lpPoint) return FALSE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!snap.has_v) {
		//NOTE: nobody has placed it yet: seed at the client centre, and let the
		//NOTE compare-exchange decide — two threads that race compute the same
		//NOTE place, and whichever loses reads back what the winner stored below.
		POINT p;
		if (!wintest_hook_seed (&p)) return FALSE;
		b->vx = (int32_t) p.x;
		b->vy = (int32_t) p.y;
		InterlockedCompareExchange ((LONG*) &b->has_v, 1, 0);
	}
	lpPoint->x = (int) b->vx;
	lpPoint->y = (int) b->vy;
	return TRUE;
}

// GetClipCursor: the virtual clip, or FALSE and the buffer untouched when none is
// in force — never the session's rectangle, which is not this app's.
typedef BOOL (WINAPI *wintest_hook_getclipcursor_t) (LPRECT);

static BOOL WINAPI
wintest_hook_getclipcursor (LPRECT lpRect)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_GETCLIPCURSOR]);
	if (!b || !lpRect) return FALSE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!snap.has_clip) return FALSE;
	lpRect->left = (LONG) snap.vclip_left;
	lpRect->top = (LONG) snap.vclip_top;
	lpRect->right = (LONG) snap.vclip_right;
	lpRect->bottom = (LONG) snap.vclip_bottom;
	return TRUE;
}

// GetKeyboardState: the agent's keys only, the array shaped as the real one's —
// bit 7 of each byte "down", bit 0 "toggled since the last call". The real API's
// array is the machine's physical keyboard, which is not what an app here should
// read, so there is no fall-through.
typedef BOOL (WINAPI *wintest_hook_getkbstate_t) (LPBYTE);

static BOOL WINAPI
wintest_hook_getkbstate (LPBYTE lpKeyState)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_GETKBSTATE]);
	if (!b || !lpKeyState) return FALSE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	for (size_t i = 0; i < sizeof snap.key_state; i++) {
		BYTE v = 0;
		if (snap.key_state[i] & 0x01) v |= 0x80;
		if (snap.key_state[i] & 0x80) v |= 0x01;
		lpKeyState[i] = v;
	}
	return TRUE;
}

// SetKeyboardState: an app writing its own key state writes the virtual one —
// the down bits are applied to the block, transitions marked as changes, and the
// real API never sees it (the app should see its own write back).
typedef BOOL (WINAPI *wintest_hook_setkbstate_t) (const BYTE*);

static BOOL WINAPI
wintest_hook_setkbstate (const BYTE* lpKeyState)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_SETKBSTATE]);
	if (!b || !lpKeyState) return FALSE;
	wintest_hook_write_begin (b);
	for (size_t i = 0; i < sizeof b->key_state; i++) {
		bool down = (lpKeyState[i] & 0x80) != 0;
		bool was = (b->key_state[i] & 0x01) != 0;
		if (down) {
			b->key_state[i] |= 0x01;
		} else {
			b->key_state[i] &= (uint8_t) ~0x01;
		}
		if (down != was) b->key_state[i] |= 0x80;
	}
	wintest_hook_write_end (b);
	return TRUE;
}


//
//	the screen
//
// Session-wide display state, in two halves. The reads answer from the profiled
// virtual screen when wintest has one (set_screen) and fall through to the real
// machine otherwise — the app's screen size is not its secret, and the default
// is the machine the agent is standing in. The writes are refused outright,
// whichever way the profile goes: the resolution the user's screen runs at is
// not an agent app's to change, and a refusal is honest where a fake answer
// would only be believed by the app and wrong everywhere else.

// GetSystemMetrics: the metrics that say how big *this app's screen* is answer
// from the virtual screen when one is set; every other index — frame sizes, DPI,
// mouse button counts — is a machine constant, not this app's business, and goes
// to the real API untouched.
typedef int (WINAPI *wintest_hook_sysmetrics_t) (int);

static int WINAPI
wintest_hook_sysmetrics (int index)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_sysmetrics_t real =
		(wintest_hook_sysmetrics_t) wintest_real[WINTEST_HOOK_SYSMETRICS];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_SYSMETRICS]);
	if (!b) return real ? real (index) : 0;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!snap.vscreen_set) return real ? real (index) : 0;
	switch (index) {
	case SM_CXSCREEN:		return (int) snap.vscreen_w;
	case SM_CYSCREEN:		return (int) snap.vscreen_h;
	//NOTE: the virtual screen is the primary monitor's rectangle at 0,0: one
	//NOTE monitor, no negative origins, nothing for a multi-monitor layout to
	//NOTE disagree with.
	case SM_XVIRTUALSCREEN:	return 0;
	case SM_YVIRTUALSCREEN:	return 0;
	case SM_CXVIRTUALSCREEN:	return (int) snap.vscreen_w;
	case SM_CYVIRTUALSCREEN:	return (int) snap.vscreen_h;
	case SM_CMONITORS:		return 1;
	default:			return real ? real (index) : 0;
	}
}

// SystemParametersInfoA/W: the work area is the one setting that is *the app's
// screen* — it answers the full virtual screen (the private desktop has no
// taskbar to subtract, and an app that sizes a window to the work area should
// get the whole screen it believes it has). Everything else, the setter forms
// included, goes to the real API with its arguments untouched.
typedef BOOL (WINAPI *wintest_hook_spi_t) (UINT, UINT, PVOID, UINT);

static BOOL WINAPI
wintest_hook_spi (UINT uiAction, UINT uiParam, PVOID pvParam, UINT fWinIni)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_spi_t real = (wintest_hook_spi_t) wintest_real[WINTEST_HOOK_SPI];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_SPI]);
	if (!b) return real ? real (uiAction, uiParam, pvParam, fWinIni) : FALSE;
	if (uiAction != SPI_GETWORKAREA)
		return real ? real (uiAction, uiParam, pvParam, fWinIni) : FALSE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!snap.vscreen_set) return real ? real (uiAction, uiParam, pvParam, fWinIni) : FALSE;
	//NOTE: the sizing call (pvParam NULL) asks whether the setting exists; the
	//NOTE real API answers yes for a known action, and so do we.
	if (pvParam) {
		RECT* rc = (RECT*) pvParam;
		rc->left = 0;
		rc->top = 0;
		rc->right = (LONG) snap.vscreen_w;
		rc->bottom = (LONG) snap.vscreen_h;
	}
	return TRUE;
}

//NOTE: the refusal code the plain form answers with; w64devkit's winuser.h does
//NOTE carry it (as -4, the documented value), and this is the fallback for a
//NOTE toolchain that does not.
#ifndef DISP_CHANGE_BADFLAGS
	#define DISP_CHANGE_BADFLAGS	((LONG) -4)
#endif

// ChangeDisplaySettings A/W/ExA/ExW: refused, one stub for all four spellings.
// On x64 the calling convention puts arguments in registers and the extra ones
// are simply not read, so the widest signature serves every form — and nothing
// is read at all: the refusal does not care what the app asked for. The real API
// is never called, so the user's resolution is safe whatever an app attempts.
static LONG WINAPI
wintest_hook_changedisp (const void* device, const void* devmode, HWND hwnd, DWORD flags,
			 const void* reserved)
{
	(void) device; (void) devmode; (void) hwnd; (void) flags; (void) reserved;
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CHANGEDISP]);
	return DISP_CHANGE_BADFLAGS;
}

// SetDisplayConfig: the modern spelling of the same refusal. The return is a
// Win32 status, not a BOOL — 0 would read as ERROR_SUCCESS — so the refusal is
// a non-zero code and the real API is never called, whatever an app attempts.
static LONG WINAPI
wintest_hook_setdc (DWORD numPaths, const DISPLAYCONFIG_PATH_INFO* paths,
		    DWORD numModes, const DISPLAYCONFIG_MODE_INFO* modes, DWORD flags)
{
	(void) numPaths; (void) paths; (void) numModes; (void) modes; (void) flags;
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_SETDC]);
	return (LONG) ERROR_ACCESS_DENIED;
}

// The pseudo-monitor EnumDisplayMonitors hands out when a profile is set: a
// value no real HMONITOR collides with (real ones are kernel handles, far
// below), so GetMonitorInfo can tell the virtual monitor from a real one and
// fall through for the latter.
#define WINTEST_HOOK_VIRTUAL_MONITOR	((HMONITOR) (uintptr_t) 0x7f0000000001)

// EnumDisplayMonitors: when a profile is set the app is told about the screen
// it believes it has — one monitor, the profiled rectangle, primary — instead
// of the machine's real topology; without one it gets the real enumeration.
// The callback is the app's own, on the app's own thread, called once like the
// single-monitor configuration it is told about.
typedef BOOL (WINAPI *wintest_hook_enummon_t) (HDC, LPCRECT, MONITORENUMPROC, LPARAM);

static BOOL WINAPI
wintest_hook_enummon (HDC hdc, LPCRECT lprcClip, MONITORENUMPROC lpfn, LPARAM data)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_enummon_t real = (wintest_hook_enummon_t) wintest_real[WINTEST_HOOK_ENUMMON];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_ENUMMON]);
	if (!b || !lpfn) return real ? real (hdc, lprcClip, lpfn, data) : FALSE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!snap.vscreen_set) return real ? real (hdc, lprcClip, lpfn, data) : FALSE;
	RECT rc = { 0, 0, (LONG) snap.vscreen_w, (LONG) snap.vscreen_h };
	return lpfn (WINTEST_HOOK_VIRTUAL_MONITOR, hdc, &rc, data) ? TRUE : FALSE;
}

// GetMonitorInfoA/W: the virtual monitor answers the profiled rectangle as both
// its monitor and its work area (the private desktop has no taskbar), primary;
// any other handle is a real monitor's, and its info is the real API's. The
// device name is written only when the caller's buffer has room for it — the
// EX spellings carry one, the base struct does not, and cbSize says which.
typedef BOOL (WINAPI *wintest_hook_moninfo_t) (HMONITOR, LPMONITORINFO);

static BOOL
wintest_hook_moninfo_fill (struct wintest_hook_abi* snap, LPMONITORINFO mi)
{
	if (!mi) return FALSE;
	mi->rcMonitor.left = 0;
	mi->rcMonitor.top = 0;
	mi->rcMonitor.right = (LONG) snap->vscreen_w;
	mi->rcMonitor.bottom = (LONG) snap->vscreen_h;
	mi->rcWork = mi->rcMonitor;
	mi->dwFlags = (DWORD) MONITORINFOF_PRIMARY;
	return TRUE;
}

static BOOL WINAPI
wintest_hook_moninfo_a (HMONITOR hmon, LPMONITORINFO lpmi)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_moninfo_t real = (wintest_hook_moninfo_t) wintest_real[WINTEST_HOOK_MONINFO];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_MONINFO]);
	if (!b || hmon != WINTEST_HOOK_VIRTUAL_MONITOR)
		return real ? real (hmon, lpmi) : FALSE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	//NOTE: the profile was cleared after the app enumerated: the virtual monitor
	//NOTE is gone, and the honest answer is the one the real API would give for
	//NOTE a handle it does not know.
	if (!snap.vscreen_set) return FALSE;
	if (!wintest_hook_moninfo_fill (&snap, lpmi)) return FALSE;
	//NOTE: the EX spelling's device name, if the buffer has room: CCHDEVICENAME
	//NOTE characters plus the NUL, at the offset the EX struct puts it at.
	if (lpmi->cbSize >= sizeof (MONITORINFOEXA)) {
		MONITORINFOEXA* dst = (MONITORINFOEXA*) lpmi;
		strncpy (dst->szDevice, "\\\\.\\DISPLAY1", sizeof dst->szDevice);
		dst->szDevice[sizeof dst->szDevice - 1] = '\0';
	}
	return TRUE;
}

static BOOL WINAPI
wintest_hook_moninfo_w (HMONITOR hmon, LPMONITORINFO lpmi)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_moninfo_t real = (wintest_hook_moninfo_t) wintest_real[WINTEST_HOOK_MONINFO];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_MONINFO]);
	if (!b || hmon != WINTEST_HOOK_VIRTUAL_MONITOR)
		return real ? real (hmon, lpmi) : FALSE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!snap.vscreen_set) return FALSE;
	if (!wintest_hook_moninfo_fill (&snap, lpmi)) return FALSE;
	if (lpmi->cbSize >= sizeof (MONITORINFOEXW)) {
		MONITORINFOEXW* dst = (MONITORINFOEXW*) lpmi;
		wcsncpy (dst->szDevice, L"\\\\.\\DISPLAY1", sizeof dst->szDevice / sizeof *dst->szDevice);
		dst->szDevice[sizeof dst->szDevice / sizeof *dst->szDevice - 1] = L'\0';
	}
	return TRUE;
}

// QueryDisplayConfig: the modern display-configuration API. With a profile set
// the app is told about the screen it believes it has — one source, one target,
// one active path, the profiled mode — instead of the machine's real topology
// (adapter LUIDs, the user's actual resolution); without one it falls through
// like the metrics do. The sizing protocol is the real API's: NULL arrays get
// the counts, and the arrays themselves are filled on the call that has them.
// The flags are not inspected: the synthetic configuration is always the active
// one, which is what QDC_ONLY_ACTIVE_PATHS would have asked for anyway.
typedef LONG (WINAPI *wintest_hook_qdc_t) (UINT32, UINT32*, DISPLAYCONFIG_PATH_INFO*,
					   UINT32*, DISPLAYCONFIG_MODE_INFO*,
					   DISPLAYCONFIG_TOPOLOGY_ID*);

static LONG WINAPI
wintest_hook_qdc (UINT32 flags, UINT32* npaths, DISPLAYCONFIG_PATH_INFO* paths,
		  UINT32* nmodes, DISPLAYCONFIG_MODE_INFO* modes,
		  DISPLAYCONFIG_TOPOLOGY_ID* topology)
{
	(void) flags;
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	wintest_hook_qdc_t real = (wintest_hook_qdc_t) wintest_real[WINTEST_HOOK_QDC];
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_QDC]);
	if (!b) return real ? real (flags, npaths, paths, nmodes, modes, topology)
			    : (LONG) ERROR_INVALID_PARAMETER;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	if (!snap.vscreen_set)
		return real ? real (flags, npaths, paths, nmodes, modes, topology)
			    : (LONG) ERROR_INVALID_PARAMETER;
	//NOTE: one path, two mode infos — the target's mode and the source's, the
	//NOTE way a single-monitor configuration comes back — and one topology.
	if (npaths) *npaths = 1;
	if (nmodes) *nmodes = 2;
	if (topology) *topology = (DISPLAYCONFIG_TOPOLOGY_ID) DISPLAYCONFIG_TOPOLOGY_INTERNAL;
	if (!paths || !modes) return (LONG) ERROR_SUCCESS;	//NOTE: the sizing call.
	//NOTE: a caller that passed counts smaller than the configuration needs would
	//NOTE overflow the arrays; the real API protects the same way, by refusing.
	if ((npaths && *npaths < 1) || (nmodes && *nmodes < 2))
		return (LONG) ERROR_INSUFFICIENT_BUFFER;
	LUID adapter = { 0 };
	adapter.LowPart = 0x1337;	//NOTE: obviously not a real adapter's.
	memset (paths, 0, sizeof *paths);
	DISPLAYCONFIG_PATH_INFO* p = &paths[0];
	p->sourceInfo.adapterId = adapter;
	p->sourceInfo.id = 1;
	p->sourceInfo.modeInfoIdx = 1;	//NOTE: the source mode is modes[1].
	p->sourceInfo.statusFlags = (DWORD) DISPLAYCONFIG_SOURCE_IN_USE;
	p->targetInfo.adapterId = adapter;
	p->targetInfo.id = 1;
	p->targetInfo.modeInfoIdx = 0;	//NOTE: the target mode is modes[0].
	p->targetInfo.outputTechnology = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL;
	p->targetInfo.rotation = (DISPLAYCONFIG_ROTATION) DISPLAYCONFIG_ROTATION_IDENTITY;
	p->targetInfo.scaling = (DISPLAYCONFIG_SCALING) DISPLAYCONFIG_SCALING_IDENTITY;
	p->targetInfo.refreshRate.Numerator = 60;
	p->targetInfo.refreshRate.Denominator = 1;
	p->targetInfo.scanLineOrdering =
		(DISPLAYCONFIG_SCANLINE_ORDERING) DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
	p->targetInfo.targetAvailable = TRUE;
	p->targetInfo.statusFlags = (DWORD) DISPLAYCONFIG_TARGET_IN_USE;
	p->flags = (DWORD) DISPLAYCONFIG_PATH_ACTIVE;
	memset (modes, 0, sizeof modes[0] * 2);
	modes[0].infoType = (DISPLAYCONFIG_MODE_INFO_TYPE) DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
	modes[0].id = 1;
	modes[0].adapterId = adapter;
	modes[0].targetMode.targetVideoSignalInfo.activeSize.cx = (UINT32) snap.vscreen_w;
	modes[0].targetMode.targetVideoSignalInfo.activeSize.cy = (UINT32) snap.vscreen_h;
	modes[0].targetMode.targetVideoSignalInfo.totalSize =
		modes[0].targetMode.targetVideoSignalInfo.activeSize;
	//NOTE: not left at zero: an app that divides a rate by one of these would
	//NOTE take a division by zero on a field this stub owns.
	modes[0].targetMode.targetVideoSignalInfo.pixelRate =
		(UINT64) snap.vscreen_w * (UINT64) snap.vscreen_h * 60;
	modes[0].targetMode.targetVideoSignalInfo.hSyncFreq.Numerator = 45000;
	modes[0].targetMode.targetVideoSignalInfo.hSyncFreq.Denominator = 1;
	modes[0].targetMode.targetVideoSignalInfo.vSyncFreq.Numerator = 60;
	modes[0].targetMode.targetVideoSignalInfo.vSyncFreq.Denominator = 1;
	modes[0].targetMode.targetVideoSignalInfo.scanLineOrdering =
		(DISPLAYCONFIG_SCANLINE_ORDERING) DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
	modes[1].infoType = (DISPLAYCONFIG_MODE_INFO_TYPE) DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
	modes[1].id = 1;
	modes[1].adapterId = adapter;
	modes[1].sourceMode.width = (UINT32) snap.vscreen_w;
	modes[1].sourceMode.height = (UINT32) snap.vscreen_h;
	modes[1].sourceMode.pixelFormat =
		(DISPLAYCONFIG_PIXELFORMAT) DISPLAYCONFIG_PIXELFORMAT_32BPP;
	return (LONG) ERROR_SUCCESS;
}


//
//	the hotkeys
//

// RegisterHotKey / UnregisterHotKey: the block's table *is* the registration —
// the real API is never called, so an agent app can neither collide with nor
// steal the user's hotkeys, and nothing is ever registered session-wide. The
// table is per-process like the real one: WINTEST_HOOK_HOTKEY_MAX slots, the
// first free one takes a registration, an id already in the table is refused as
// the real API refuses it, and a full table refuses rather than reaching past
// the hook. What fires is the matcher's work (wintest's feed, which sets
// hotkey_fire) and the pump's (which posts WM_HOTKEY for it and clears it);
// the table only says what to fire.
//NOTE: the real API also refuses a NULL window and a zero vk; the mod bits are
//NOTE not checked, for the matcher ignores what it does not know.
static BOOL WINAPI
wintest_hook_reghotkey (HWND hwnd, int id, UINT mods, UINT vk)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_REGHOTKEY]);
	if (!b || !hwnd || !vk) return FALSE;
	wintest_hook_write_begin (b);
	for (uint32_t i = 0; i < WINTEST_HOOK_HOTKEY_MAX; i++) {
		//NOTE: an id already in the table is refused, as the real API refuses
		//NOTE it — re-registering what is there is a bug in the app, not a
		//NOTE license to replace it.
		if (b->hotkey_hwnd[i] && (uint32_t) id == b->hotkey_id[i]) {
			wintest_hook_write_end_quiet (b);
			return FALSE;
		}
	}
	for (uint32_t i = 0; i < WINTEST_HOOK_HOTKEY_MAX; i++) {
		if (b->hotkey_hwnd[i]) continue;
		b->hotkey_id[i] = (uint32_t) id;
		b->hotkey_mods[i] = mods;
		b->hotkey_vk[i] = (int32_t) vk;
		b->hotkey_hwnd[i] = (uintptr_t) hwnd;
		if (i + 1 > b->hotkey_n) b->hotkey_n = i + 1;
		wintest_hook_write_end_quiet (b);
		return TRUE;
	}
	wintest_hook_write_end_quiet (b);
	return FALSE;	//NOTE: the table is full.
}

// UnregisterHotKey: the entry goes, and the answer is whether it was there —
// the real API's semantics. The hwnd is not checked against the entry's: the
// real table is session-global, where the window is what tells one app's id
// from another's, and this one is per-process already.
static BOOL WINAPI
wintest_hook_unreghotkey (HWND hwnd, int id)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_UNREGHOTKEY]);
	if (!b || !hwnd) return FALSE;
	wintest_hook_write_begin (b);
	for (uint32_t i = 0; i < WINTEST_HOOK_HOTKEY_MAX; i++) {
		if (!b->hotkey_hwnd[i] || (uint32_t) id != b->hotkey_id[i])
			continue;
		//NOTE: a free slot is a free slot: hwnd zero is what "empty" means to
		//NOTE the matcher and to the next registration.
		b->hotkey_hwnd[i] = 0;
		b->hotkey_id[i] = 0;
		b->hotkey_mods[i] = 0;
		b->hotkey_vk[i] = 0;
		wintest_hook_write_end_quiet (b);
		return TRUE;
	}
	wintest_hook_write_end_quiet (b);
	return FALSE;
}


//
//	the clipboard
//

//NOTE: every stub here answers from the block alone and never falls through to
//NOTE the real API: the user's clipboard is the one leak that is *data*, not
//NOTE state, so an app's reads and writes stay inside its own virtual one. Open
//NOTE and Close always succeed (there is no real open to fail), one format is
//NOTE stored at a time and the last write wins, and rendering is immediate —
//NOTE SetClipboardData copies the bytes here at once, so no app is ever asked
//NOTE to render on demand: WM_RENDERFORMAT never comes, and a delayed-rendering
//NOTE app's data is simply its bytes at the moment it sets them.

//NOTE: the clipboard's memory lives in kernel32's heap, and the handles the app
//NOTE gets back must come from the heap the app's own GlobalLock reads — the
//NOTE entries are pulled here, on the app's thread at first use, never in
//NOTE DllMain (the loader lock is no place to call GetProcAddress), and kernel32
//NOTE is mapped by the time any stub can run (the DLL's own import guarantees
//NOTE it).
typedef HGLOBAL (WINAPI *wintest_hook_galloc_t) (UINT, SIZE_T);
typedef void* (WINAPI *wintest_hook_glock_t) (HGLOBAL);
typedef BOOL (WINAPI *wintest_hook_gunlock_t) (HGLOBAL);
typedef SIZE_T (WINAPI *wintest_hook_gsize_t) (HGLOBAL);
typedef HGLOBAL (WINAPI *wintest_hook_gfree_t) (HGLOBAL);

struct wintest_hook_glob {
	wintest_hook_galloc_t alloc;
	wintest_hook_glock_t lock;
	wintest_hook_gunlock_t unlock;
	wintest_hook_gsize_t size;
	wintest_hook_gfree_t free;
	bool tried;
};

static struct wintest_hook_glob wintest_clip_glob;

static bool
wintest_hook_glob_resolve (void)
{
	if (wintest_clip_glob.tried) return wintest_clip_glob.alloc != NULL;
	wintest_clip_glob.tried = true;
	HMODULE k32 = GetModuleHandleW (L"kernel32.dll");
	if (!k32) return false;
	wintest_clip_glob.alloc = (wintest_hook_galloc_t) (void*) GetProcAddress (k32, "GlobalAlloc");
	wintest_clip_glob.lock = (wintest_hook_glock_t) (void*) GetProcAddress (k32, "GlobalLock");
	wintest_clip_glob.unlock = (wintest_hook_gunlock_t) (void*) GetProcAddress (k32, "GlobalUnlock");
	wintest_clip_glob.size = (wintest_hook_gsize_t) (void*) GetProcAddress (k32, "GlobalSize");
	wintest_clip_glob.free = (wintest_hook_gfree_t) (void*) GetProcAddress (k32, "GlobalFree");
	return wintest_clip_glob.alloc && wintest_clip_glob.lock && wintest_clip_glob.unlock &&
	       wintest_clip_glob.size && wintest_clip_glob.free;
}

//NOTE: the HGLOBAL GetClipboardData hands out, cached per contents: the
//NOTE clipboard owns it (the app must not free it — the real API's contract,
//NOTE kept), so it is built once and reused while the bytes are the same ones.
//NOTE clip_seq is what "the same" means: it bumps on every write and every
//NOTE empty, so a handle tagged with a sequence *is* the contents of that
//NOTE sequence. The old handle is freed when a rebuild replaces it, which
//NOTE bounds the cache to the one block the clipboard owns — a write that
//NOTE invalidates it without a following read leaks nothing but that block.
static HGLOBAL wintest_clip_hg;
static uint32_t wintest_clip_hg_seq;

//NOTE: the bytes on their way to a handle: out of the mapping under the lock,
//NOTE into the handle after it. 64 KiB of BSS, far cheaper than holding a
//NOTE cross-process spinlock across a GlobalAlloc.
static uint8_t wintest_clip_scratch[WINTEST_HOOK_CLIP_CAP];

static BOOL WINAPI
wintest_hook_clipopen (HWND hwnd)
{
	(void) hwnd;
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPOPEN]);
	return TRUE;
}

static BOOL WINAPI
wintest_hook_clipclose (void)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPCLOSE]);
	return TRUE;
}

static BOOL WINAPI
wintest_hook_clipempty (void)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPEMPTY]);
	if (!b) return FALSE;
	wintest_hook_write_begin (b);
	b->clip_valid = 0;
	b->clip_hg = 0;		//NOTE: the cached handle is the old contents' now.
	b->clip_seq += 1;
	wintest_hook_write_end_quiet (b);
	return TRUE;
}

//NOTE: the app's handle is locked before the write lock is taken (the copy is
//NOTE of *its* bytes) and the bytes and the header land in one go under it, so
//NOTE a reader snapshotting mid-write cannot catch the new length over the old
//NOTE bytes. Past the cap the data truncates — the truncated length is what the
//NOTE app reads back, never a silent drop. The real API hands back a handle it
//NOTE may have reallocated; the app's own is still the valid one here, so it
//NOTE is the answer.
static HANDLE WINAPI
wintest_hook_clipset (UINT fmt, HANDLE hmem)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPSET]);
	if (!b || !hmem) return NULL;
	if (!wintest_hook_glob_resolve ()) return NULL;
	void* p = wintest_clip_glob.lock (hmem);
	if (!p) return NULL;
	SIZE_T sz = wintest_clip_glob.size (hmem);
	size_t n = sz > (SIZE_T) WINTEST_HOOK_CLIP_CAP ? (SIZE_T) WINTEST_HOOK_CLIP_CAP
		                       : (size_t) sz;
	wintest_hook_write_begin (b);
	b->clip_valid = 1;
	b->clip_fmt = fmt;
	b->clip_len = (uint32_t) n;
	if (n) memcpy (b->clip_data, p, n);
	b->clip_seq += 1;
	b->clip_hg = 0;		//NOTE: the cached handle is the old contents' now.
	wintest_hook_write_end_quiet (b);
	wintest_clip_glob.unlock (hmem);
	return hmem;
}

static HANDLE WINAPI
wintest_hook_clipget (UINT fmt)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPGET]);
	if (!b || !fmt) return NULL;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	//NOTE: a mismatch is the real API's answer — NULL, meaning "no data in that
	//NOTE format" — and emphatically not the real clipboard's data: this app's
	//NOTE clipboard is the block's, and only the block's.
	if (!snap.clip_valid || snap.clip_fmt != fmt) return NULL;
	//NOTE: the cached handle, when the contents it was built from are still the
	//NOTE contents: the sequence match *is* the contents match (see above).
	if (wintest_clip_hg && wintest_clip_hg_seq == snap.clip_seq)
		return (HANDLE) wintest_clip_hg;
	if (!wintest_hook_glob_resolve ()) return NULL;
	//NOTE: the bytes leave the mapping under the plain lock, and the handle is
	//NOTE built after it is back: GlobalAlloc is no place to hold a spinlock
	//NOTE other processes' stubs spin on. The handle is tagged with the
	//NOTE sequence the bytes were read at, so a write that landed meanwhile
	//NOTE mismatches on the next read and rebuilds — the stale handle is never
	//NOTE handed out.
	wintest_hook_read_lock (b);
	uint32_t cvalid = b->clip_valid;
	uint32_t cfmt = b->clip_fmt;
	uint32_t clen = b->clip_len;
	uint32_t cseq = b->clip_seq;
	if (clen > (uint32_t) WINTEST_HOOK_CLIP_CAP) clen = (uint32_t) WINTEST_HOOK_CLIP_CAP;
	if (clen) memcpy (wintest_clip_scratch, b->clip_data, clen);
	wintest_hook_read_unlock (b);
	if (!cvalid || cfmt != fmt) return NULL;
	HGLOBAL old = wintest_clip_hg;
	HGLOBAL hg = wintest_clip_glob.alloc (GMEM_MOVEABLE, clen ? clen : 1);
	if (!hg) return NULL;
	void* p = wintest_clip_glob.lock (hg);
	if (!p) {
		wintest_clip_glob.free (hg);
		return NULL;
	}
	if (clen) memcpy (p, wintest_clip_scratch, clen);
	wintest_clip_glob.unlock (hg);
	wintest_clip_hg = hg;
	wintest_clip_hg_seq = cseq;
	wintest_hook_read_lock (b);
	if (b->clip_seq == cseq) b->clip_hg = (uintptr_t) hg;
	wintest_hook_read_unlock (b);
	if (old) wintest_clip_glob.free (old);
	//NOTE: the clipboard owns the handle, as the real API's contract goes: the
	//NOTE app locks and reads it and must not free it. An app that does breaks
	//NOTE the contract the real clipboard states the same way.
	return (HANDLE) hg;
}

static UINT WINAPI
wintest_hook_clipenum (UINT fmt)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPENUM]);
	if (!b) return 0;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	//NOTE: the single-format walk the real API's loop expects: the stored format
	//NOTE first, then the end. There is nothing else to enumerate — one format
	//NOTE is stored at a time, and the last write wins.
	if (!snap.clip_valid) return 0;
	if (!fmt) return snap.clip_fmt;
	if (fmt == snap.clip_fmt) return 0;
	return 0;
}

static BOOL WINAPI
wintest_hook_clipavail (UINT fmt)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPAVAIL]);
	if (!b) return FALSE;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	return (snap.clip_valid && snap.clip_fmt == fmt) ? TRUE : FALSE;
}

static DWORD WINAPI
wintest_hook_clipseq (void)
{
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_CLIPSEQ]);
	if (!b) return 0;
	struct wintest_hook_abi snap;
	uint32_t seq;
	wintest_hook_snap (&snap, &seq);
	return snap.clip_seq;
}

// Shell_NotifyIcon (shell32): the tray icon an app would add to the taskbar's
// notification area. That area is session state on the interactive desktop — the
// shell's, not this app's — so calling the real API from a hooked app would put
// the icon on the user's taskbar, from across desktops. The stub never calls the
// real API, so the icon goes nowhere. It answers success, the way a successful add
// would, so the app's own bookkeeping — its idea of which icons it has added —
// stays coherent; the icon simply never appears, here or on the user's machine.
static BOOL WINAPI
wintest_hook_notifyicon (DWORD dwMessage, const void* lpnidd)
{
	(void) dwMessage;
	(void) lpnidd;
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_blk;
	if (b) InterlockedIncrement ((LONG*) &b->counts[WINTEST_HOOK_NOTIFYICON]);
	return TRUE;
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
		//NOTE: a hotkey fire is the same shape as a raw feed: wintest's
		//NOTE matcher set the index under the lock, the pump posts it once and
		//NOTE clears it — and only if it is still the same index, so a chord
		//NOTE that landed while the post was in flight is not lost. The post
		//NOTE goes to the window the app registered, as the real one does.
		if (snap.hotkey_fire) {
			struct wintest_hook_abi* rb = (struct wintest_hook_abi*) wintest_blk;
			uint32_t idx = snap.hotkey_fire - 1;
			if (idx < WINTEST_HOOK_HOTKEY_MAX && snap.hotkey_hwnd[idx])
				PostMessageW ((HWND) (uintptr_t) snap.hotkey_hwnd[idx], WM_HOTKEY,
					      (WPARAM) snap.hotkey_id[idx],
					      (LPARAM) (INT_PTR) snap.hotkey_vk[idx]);
			wintest_hook_write_begin (rb);
			if (rb->hotkey_fire == snap.hotkey_fire) rb->hotkey_fire = 0;
			wintest_hook_write_end_quiet (rb);
		}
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

// The stub for a hooked API. A switch rather than a chain of ternaries: the
// chain had grown to the point where the last arm was "whatever is left", which
// is how a new API would have been patched with the wrong stub. The name comes
// along for the one API whose spellings need different stubs (see MONINFO).
static void*
wintest_hook_stub (int id, const char* name)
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
	case WINTEST_HOOK_GETCURSORPOS:		return (void*) wintest_hook_getcursorpos;
	case WINTEST_HOOK_GETCLIPCURSOR:	return (void*) wintest_hook_getclipcursor;
	case WINTEST_HOOK_GETKBSTATE:		return (void*) wintest_hook_getkbstate;
	case WINTEST_HOOK_SETKBSTATE:		return (void*) wintest_hook_setkbstate;
	case WINTEST_HOOK_SYSMETRICS:		return (void*) wintest_hook_sysmetrics;
	case WINTEST_HOOK_SPI:			return (void*) wintest_hook_spi;
	case WINTEST_HOOK_ENUMMON:		return (void*) wintest_hook_enummon;
	case WINTEST_HOOK_MONINFO:
		//NOTE: the A and W spellings share the counter but not the stub: each
		//NOTE writes the EX buffer's device name in its own characters.
		return strcmp (name, "GetMonitorInfoW") == 0 ? (void*) wintest_hook_moninfo_w
							     : (void*) wintest_hook_moninfo_a;
	case WINTEST_HOOK_QDC:			return (void*) wintest_hook_qdc;
	case WINTEST_HOOK_CHANGEDISP:		return (void*) wintest_hook_changedisp;
	case WINTEST_HOOK_SETDC:		return (void*) wintest_hook_setdc;
	case WINTEST_HOOK_REGHOTKEY:		return (void*) wintest_hook_reghotkey;
	case WINTEST_HOOK_UNREGHOTKEY:	return (void*) wintest_hook_unreghotkey;
	case WINTEST_HOOK_CLIPOPEN:		return (void*) wintest_hook_clipopen;
	case WINTEST_HOOK_CLIPCLOSE:		return (void*) wintest_hook_clipclose;
	case WINTEST_HOOK_CLIPEMPTY:		return (void*) wintest_hook_clipempty;
	case WINTEST_HOOK_CLIPSET:		return (void*) wintest_hook_clipset;
	case WINTEST_HOOK_CLIPGET:		return (void*) wintest_hook_clipget;
	case WINTEST_HOOK_CLIPENUM:		return (void*) wintest_hook_clipenum;
	case WINTEST_HOOK_CLIPAVAIL:		return (void*) wintest_hook_clipavail;
	case WINTEST_HOOK_CLIPSEQ:		return (void*) wintest_hook_clipseq;
	case WINTEST_HOOK_NOTIFYICON:	return (void*) wintest_hook_notifyicon;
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
	void* stub = wintest_hook_stub (id, func);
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
	*slot = stub;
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
