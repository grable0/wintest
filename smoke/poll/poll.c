// poll.c — the input probe the hook leg drives.
//
// A window that takes its input the two ways a posted window message cannot
// reach, and nothing else:
//
//   raw input — RegisterRawInputDevices for the mouse, and the deltas read with
//   GetRawInputData turn a crosshair;
//   polling — GetAsyncKeyState for W/A/S/D walks a marker while the key is held.
//
// It handles no WM_KEYDOWN, WM_KEYUP, WM_MOUSEMOVE or WM_MOUSEWHEEL at all: those
// fall to DefWindowProc and do nothing. So a posted message cannot move anything
// here, which makes every pixel change in this window evidence that the input
// came through the hook — a negative control built into the probe rather than
// assumed.
//
// --log=PATH writes one line per input event it took, so the driver can check the
// hook was called even when nothing visible moved.
//
// Win32 only, no SDL: the SDL input leg (smoke/gfx/sdlinput.c, make smoke-input)
// stays what it was.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>

#include <getopt.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define POLL_CLASS	L"PollProbe"
#define POLL_TITLE	L"poll - input probe"
#define POLL_W		320
#define POLL_H		240

// One poll per frame: fast enough that a 400 ms hold spans several of them.
#define POLL_FRAME_MS	16

static FILE* logf;			// --log=PATH, or NULL
static HWND hwnd_main;
static HMODULE hinst;

// What the probe has taken, and what it is drawing from.
static int cross_x;			// the crosshair, turned by raw deltas
static int cross_y;
static int marker_x;			// the marker, walked by the polled keys
static int marker_y;
static unsigned long long raw_count;	// raw mouse reports consumed
static unsigned long long poll_frames;	// frames polled


static void
logline (const char* fmt, ...) __attribute__ ((format (printf, 1, 2)));

static void
logline (const char* fmt, ...)
{
	va_list ap;
	if (!logf) return;
	fprintf (logf, "poll: ");
	va_start (ap, fmt);
	vfprintf (logf, fmt, ap);
	va_end (ap);
	fputc ('\n', logf);
	fflush (logf);
}

// The raw reports for this window: one per WM_INPUT, each consumed with
// GetRawInputData exactly as an app in relative mouse mode does.
static void
poll_raw (HRAWINPUT h)
{
	//NOTE: the sizing call first, the way every raw-input reader does it. What it
	//NOTE answers in is *size, not the return value: the two idioms in the wild
	//NOTE disagree about it (some samples bail on a nonzero return, which is the
	//NOTE size), and reading the out-parameter works either way.
	UINT size = 0;
	GetRawInputData (h, RID_INPUT, NULL, &size, sizeof (RAWINPUTHEADER));
	if (size == 0 || size > sizeof (RAWINPUT)) return;
	RAWINPUT ri;
	UINT got = sizeof ri;
	if (GetRawInputData (h, RID_INPUT, &ri, &got, sizeof (RAWINPUTHEADER)) == 0 && !got)
		return;
	if (ri.header.dwType != RIM_TYPEMOUSE) return;
	raw_count++;
	//NOTE: one line per report the app acted on: this is the evidence the leg
	//NOTE reads, that a delta reached the app and it consumed it.
	logline ("raw dx=%ld dy=%ld buttons=0x%04x", (long) ri.data.mouse.lLastX,
		 (long) ri.data.mouse.lLastY, (unsigned) ri.data.mouse.usButtonFlags);
	//NOTE: and the cursor's own state, read from inside the app: the position the
	//NOTE virtual cursor sits at, in screen and in client coordinates (the client
	//NOTE one is the assertion that needs no frame arithmetic — "inside the client
	//NOTE area" is what a coherent cursor means to the app), and what clip is in
	//NOTE force. The hook answers all of it from the block: the session's clip is
	//NOTE not this app's to see, and GetCursorPos on a desktop with no cursor of
	//NOTE its own answers 0,0 — outside every window (measured 2026-12-29).
	{
		RECT cr;
		RECT crc;
		POINT p = { 0, 0 };
		GetCursorPos (&p);
		POINT c = p;
		ScreenToClient (hwnd_main, &c);
		GetClientRect (hwnd_main, &crc);
		int in = PtInRect (&crc, c);
		if (GetClipCursor (&cr))
			logline ("cursor %ld,%ld client=%ld,%ld inclient=%d clip=%ld,%ld-%ld,%ld",
				 (long) p.x, (long) p.y, (long) c.x, (long) c.y, in,
				 (long) cr.left, (long) cr.top, (long) cr.right, (long) cr.bottom);
		else
			logline ("cursor %ld,%ld client=%ld,%ld inclient=%d clip=none",
				 (long) p.x, (long) p.y, (long) c.x, (long) c.y, in);
	}
	//NOTE: the app's own clip, set once on the first report and read straight back:
	//NOTE what ClipCursor sets is virtual-cursor state, so the round trip has to
	//NOTE return what was set — the leg's proof that the app's clip neither leaks
	//NOTE to the session nor vanishes. The rectangle is the window's own, so the
	//NOTE positions wintest publishes stay inside it and the cursor stays coherent.
	{
		static int clipped;
		if (!clipped) {
			clipped = 1;
			RECT set;
			GetWindowRect (hwnd_main, &set);
			ClipCursor (&set);
			RECT got;
			if (GetClipCursor (&got))
				logline ("vclip set=%ld,%ld-%ld,%ld got=%ld,%ld-%ld,%ld ok=%d",
					 (long) set.left, (long) set.top,
					 (long) set.right, (long) set.bottom,
					 (long) got.left, (long) got.top,
					 (long) got.right, (long) got.bottom,
					 (int) (got.left == set.left && got.top == set.top
						&& got.right == set.right && got.bottom == set.bottom));
			else
				logline ("vclip set=%ld,%ld-%ld,%ld got=none ok=0",
					 (long) set.left, (long) set.top,
					 (long) set.right, (long) set.bottom);
		}
	}
	cross_x += ri.data.mouse.lLastX;
	cross_y += ri.data.mouse.lLastY;
	if (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL)
		logline ("raw wheel=%d", (int) (short) ri.data.mouse.usButtonData);
	//NOTE: the crosshair stays inside the window: a delta that threw it off the
	//NOTE edge would be a delta the driver can prove, and this is about pixels.
	if (cross_x < 8) cross_x = 8;
	if (cross_y < 8) cross_y = 8;
	if (cross_x > POLL_W - 8) cross_x = POLL_W - 8;
	if (cross_y > POLL_H - 8) cross_y = POLL_H - 8;
}

// The desktop's foreground window, once per frame and logged the first time it is
// one. On the agent desktop there is none (NULL, measured), and an app that gates
// its input on it — SDL's raw mouse motion does — then reads nothing at all; the
// hook answers the call with this window, which is what makes that gate pass.
static void
poll_foreground (void)
{
	static int said = 0;
	if (said) return;
	HWND fg = GetForegroundWindow ();
	if (!fg) return;
	said = 1;
	logline ("foreground=%p is ours=%d", (void*) fg, (int) (fg == hwnd_main));
}

// The global hotkey the hook leg checks: registered the first time a polled key
// proves the hook's key path is alive — so an unhooked run, where no key ever
// reads down, never reaches the real API — and fired by the driver's chord.
// F13 with ctrl+shift is obscure enough that even a real registration would
// collide with nothing, and the exit path gives it back regardless.
#define POLL_HOTKEY_ID		1
#define POLL_HOTKEY_MODS	(MOD_CONTROL | MOD_SHIFT)
#define POLL_HOTKEY_VK	VK_F13
static int hotkey_reg;

// The clipboard half's state: how many WM_CLIPBOARDUPDATE the app has heard.
static unsigned clip_updates;

//NOTE: read the clipboard's CF_UNICODETEXT as it stands and log it — the way an
//NOTE app pasting would. Through the hook this answers from the app's block and
//NOTE the machine's clipboard is never read; the driver only asks for the writes
//NOTE once the hook is known alive, so an unhooked run never gets here.
static void
poll_clip_read (const char* tag)
{
	if (!OpenClipboard (NULL)) {
		logline ("%s open failed err=%lu", tag, GetLastError ());
		return;
	}
	if (IsClipboardFormatAvailable (CF_UNICODETEXT)) {
		HANDLE h = GetClipboardData (CF_UNICODETEXT);
		if (h) {
			void* p = GlobalLock (h);
			if (p) {
				char utf8[256];
				int n = WideCharToMultiByte (CP_UTF8, 0, (LPCWSTR) p, -1,
							     utf8, (int) sizeof utf8,
							     NULL, NULL);
				if (n <= 0) n = 0;
				if (n >= (int) sizeof utf8) n = (int) sizeof utf8 - 1;
				utf8[n] = '\0';
				logline ("clipget text=%s", utf8);
				GlobalUnlock (h);
			}
		}
	} else
		logline ("clipget none");
	CloseClipboard ();
}

// The round trip the way an app writes: empty, set a marker, read it back, and
// the answers the format questions give. Through the hook this lands entirely in
// the app's block — the machine's clipboard never hears of it — and the marker is
// what the driver then reads back through the set_clipboard tool.
static void
poll_clip_rt (void)
{
	if (!OpenClipboard (NULL)) {
		logline ("clip rt open failed err=%lu", GetLastError ());
		return;
	}
	int empty = EmptyClipboard () ? 1 : 0;
	const wchar_t marker[] = L"poll-marker";
	int set = 0;
	HGLOBAL hg = GlobalAlloc (GMEM_MOVEABLE, sizeof marker);
	if (hg) {
		void* p = GlobalLock (hg);
		if (p) {
			memcpy (p, marker, sizeof marker);
			GlobalUnlock (hg);
		}
		set = SetClipboardData (CF_UNICODETEXT, hg) ? 1 : 0;
	}
	int avail = IsClipboardFormatAvailable (CF_UNICODETEXT) ? 1 : 0;
	int enumc = 0;
	{
		UINT fmt = 0;
		while ((fmt = EnumClipboardFormats (fmt)) && enumc < 8) enumc++;
	}
	int get = 0;
	char text[64] = "?";
	if (avail) {
		HANDLE h = GetClipboardData (CF_UNICODETEXT);
		if (h) {
			void* p = GlobalLock (h);
			if (p) {
				int n = WideCharToMultiByte (CP_UTF8, 0, (LPCWSTR) p, -1,
							     text, (int) sizeof text,
							     NULL, NULL);
				if (n <= 0) n = 0;
				if (n >= (int) sizeof text) n = (int) sizeof text - 1;
				text[n] = '\0';
				get = 1;
				GlobalUnlock (h);
			}
		}
	}
	CloseClipboard ();
	logline ("clip rt set=%d get=%d text=%s empty=%d avail=%d enum=%d",
		 set, get, text, empty, avail, enumc);
}

// The display half: what the app's screen looks like to it, read the way an app
// reads it — GetSystemMetrics, SPI_GETWORKAREA, EnumDisplayMonitors with
// GetMonitorInfo — and the refusal a ChangeDisplaySettingsEx gets. Logged when the
// driver asks (WM_APP+2, once the hook is known alive) and re-logged on every
// WM_DISPLAYCHANGE, so the driver can see the metrics follow the profile, that a
// mid-session change re-reads them, and that clearing the profile falls back to
// the machine's own.
static unsigned display_changes;

struct poll_mon_acc {
	int w;
	int h;
	int primary;
};

static BOOL CALLBACK
poll_mon_cb (HMONITOR hmon, HDC hdc, LPRECT lprc, LPARAM lp)
{
	(void) hdc;
	(void) lprc;
	MONITORINFO mi = { 0 };
	mi.cbSize = sizeof mi;
	if (!GetMonitorInfoW (hmon, &mi)) return TRUE;
	struct poll_mon_acc* a = (struct poll_mon_acc*) lp;
	a->w = mi.rcMonitor.right - mi.rcMonitor.left;
	a->h = mi.rcMonitor.bottom - mi.rcMonitor.top;
	a->primary = (mi.dwFlags & MONITORINFOF_PRIMARY) ? 1 : 0;
	return TRUE;	// keep enumerating: there is one monitor to see
}

static void
poll_display (const char* tag)
{
	int cx = GetSystemMetrics (SM_CXSCREEN);
	int cy = GetSystemMetrics (SM_CYSCREEN);
	int cmon = GetSystemMetrics (SM_CMONITORS);
	RECT wa = { 0 };
	SystemParametersInfoW (SPI_GETWORKAREA, 0, &wa, 0);
	logline ("metrics%s cx=%d cy=%d work=%ld,%ld-%ld,%ld cmonitors=%d",
		 tag, cx, cy, (long) wa.left, (long) wa.top, (long) wa.right,
		 (long) wa.bottom, cmon);
	struct poll_mon_acc acc = { 0, 0, 0 };
	EnumDisplayMonitors (NULL, NULL, poll_mon_cb, (LPARAM) &acc);
	logline ("mon%s %dx%d primary=%d", tag, acc.w, acc.h, acc.primary);
	//NOTE: the refusal, asked for the safe way (CDS_TEST validates, never applies):
	//NOTE through the hook it comes back refused whatever was asked, so the user's
	//NOTE resolution is safe whatever an app attempts; unhooked, CDS_TEST is a
	//NOTE no-op validation.
	{
		DEVMODEW dm = { 0 };
		dm.dmSize = sizeof dm;
		LONG cd = ChangeDisplaySettingsExW (NULL, &dm, NULL, CDS_TEST, NULL);
		logline ("chgdisp%s=%ld", tag, (long) cd);
	}
}

// The polled keys: one GetAsyncKeyState per key per frame, and the marker moves
// while one is down. No message is involved anywhere in this. The idiom is the
// documented one — bit 0x8000, "down" — which is what the hook's per-API mapping
// now answers (the old inverted mapping read a released key as down forever, and
// a probe polling the other bit passed over it). W's own level transitions are
// logged too, so the leg can see the key read *up* after the hold, not only down
// during it.
static void
poll_keys (void)
{
	poll_frames++;
	int moved = 0;
	int wdown = (GetAsyncKeyState ('W') & 0x8000) != 0;
	{
		static int was_down;
		if (wdown != was_down) {
			was_down = wdown;
			logline ("key W %s", wdown ? "down" : "up");
			//NOTE: the first key-down through the stub is the proof the hook
			//NOTE is in: register the hotkey now, through the patched API, so
			//NOTE the registration lands in the block's table for the DLL's
			//NOTE pump to fire.
			if (wdown && !hotkey_reg) {
				hotkey_reg = RegisterHotKey (hwnd_main, POLL_HOTKEY_ID,
							     POLL_HOTKEY_MODS, POLL_HOTKEY_VK);
				logline ("hotkey reg=%d id=%d", (int) hotkey_reg,
					 POLL_HOTKEY_ID);
			}
		}
	}
	if (wdown) { marker_y -= 4; moved = 1; }
	if (GetAsyncKeyState ('S') & 0x8000) { marker_y += 4; moved = 1; }
	if (GetAsyncKeyState ('A') & 0x8000) { marker_x -= 4; moved = 1; }
	if (GetAsyncKeyState ('D') & 0x8000) { marker_x += 4; moved = 1; }
	if (moved) {
		if (marker_x < 8) marker_x = 8;
		if (marker_y < 8) marker_y = 8;
		if (marker_x > POLL_W - 8) marker_x = POLL_W - 8;
		if (marker_y > POLL_H - 8) marker_y = POLL_H - 8;
		logline ("walked to %d,%d", marker_x, marker_y);
	}
}

static void
poll_draw (HWND hwnd)
{
	RECT rc;
	GetClientRect (hwnd, &rc);
	HDC dc = GetDC (hwnd);
	HBRUSH bg = CreateSolidBrush (RGB (24, 24, 28));
	FillRect (dc, &rc, bg);
	DeleteObject (bg);

	//NOTE: the crosshair is the raw-input half: it sits where the deltas put it,
	//NOTE and a posted WM_MOUSEMOVE has no way to move it.
	HBRUSH cross = CreateSolidBrush (RGB (80, 200, 120));
	RECT r = (RECT) { cross_x - 24, cross_y - 2, cross_x + 24, cross_y + 2 };
	FillRect (dc, &r, cross);
	r = (RECT) { cross_x - 2, cross_y - 24, cross_x + 2, cross_y + 24 };
	FillRect (dc, &r, cross);
	DeleteObject (cross);

	//NOTE: the marker is the polled half: it walks while a key's *state* is down.
	HBRUSH mark = CreateSolidBrush (RGB (230, 180, 60));
	r = (RECT) { marker_x - 6, marker_y - 6, marker_x + 6, marker_y + 6 };
	FillRect (dc, &r, mark);
	DeleteObject (mark);

	ReleaseDC (hwnd, dc);
}

static LRESULT CALLBACK
poll_proc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_INPUT:
		//NOTE: the only message this probe acts on, and it is the one a posted
		//NOTE message cannot imitate: WM_INPUT arrives because the app
		//NOTE registered for raw input, and its payload is a device delta.
		poll_raw ((HRAWINPUT) lp);
		return 0;
	case WM_HOTKEY:
		//NOTE: the driver's chord, delivered by the DLL's pump for the fire
		//NOTE signal the matcher set: the hook's whole hotkey path in one
		//NOTE line. wParam is the id, lParam the key, as the stubs' table
		//NOTE says they are.
		logline ("hotkey id=%d vk=%d", (int) wp, (int) lp);
		return 0;
	case WM_CLIPBOARDUPDATE:
		//NOTE: what the set_clipboard tool posts at the app's windows after
		//NOTE a write: the app hears the change the way a listener hears it,
		//NOTE and reads the text back through the stubs — the agent's bytes,
		//NOTE from the app's own block.
		clip_updates++;
		logline ("clipupdate n=%u", clip_updates);
		poll_clip_read ("clipget");
		return 0;
	case WM_APP + 1:
		//NOTE: the driver's ask for the round trip, sent only once describe_window
		//NOTE has said the hook is alive — see poll_clip_rt.
		poll_clip_rt ();
		return 0;
	case WM_APP + 2:
		//NOTE: the driver's ask for the display reading, sent once the hook is
		//NOTE known alive: a first-frame read would land before the injection and
		//NOTE answer from the real API, so the reading is taken on demand instead.
		poll_display (" (asked)");
		return 0;
	case WM_APP + 3:
		//NOTE: the driver's ask for the tray-icon stub, sent only once the hook is
		//NOTE known alive — a call before injection would reach the real shell32, and
		//NOTE the notification area is session state on the interactive desktop, so the
		//NOTE icon would land on the user's taskbar. The stub never calls the real API,
		//NOTE so neither call puts an icon anywhere; the NIM_DELETE right after is
		//NOTE belt-and-braces and proves the stub answers both messages.
		{
			NOTIFYICONDATAW nid = { 0 };
			nid.cbSize = sizeof nid;
			nid.hWnd = hwnd;
			nid.uID = 0x7777;
			nid.uFlags = NIF_MESSAGE;
			nid.uCallbackMessage = WM_APP + 100;
			BOOL add = Shell_NotifyIconW (NIM_ADD, &nid);
			BOOL del = Shell_NotifyIconW (NIM_DELETE, &nid);
			logline ("notifyicon add=%d del=%d", (int) add, (int) del);
		}
		return 0;
	case WM_DISPLAYCHANGE:
		//NOTE: a mid-session screen change: the app re-queries and re-logs, so the
		//NOTE driver can see the metrics follow the new profile and that the
		//NOTE notification and the stubs agree.
		display_changes++;
		logline ("displaychange n=%u", display_changes);
		poll_display (" (after change)");
		return 0;
	case WM_KEYDOWN:
	case WM_KEYUP:
	case WM_CHAR:
	case WM_MOUSEMOVE:
	case WM_LBUTTONDOWN:
	case WM_MOUSEWHEEL:
		//NOTE: deliberately ignored. A posted message lands here and does
		//NOTE nothing, which is what makes this probe a control: if the pixels
		//NOTE move, the input came through the hook.
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		BeginPaint (hwnd, &ps);
		poll_draw (hwnd);
		EndPaint (hwnd, &ps);
		return 0;
	}
	case WM_DESTROY:
		PostQuitMessage (0);
		return 0;
	}
	return DefWindowProcW (hwnd, msg, wp, lp);
}

int
main (int argc, char** argv)
{
	const char* logpath = NULL;
	static struct option longopts[] = {
		{ "log",  required_argument, NULL, 1000 },
		{ "help", no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	int c;
	while ((c = getopt_long (argc, argv, "-h", longopts, NULL)) != -1) {
		switch (c) {
		case 1000: logpath = optarg; break;
		case 'h':
			printf ("usage: poll [--log=PATH]\n");
			return 0;
		default:
			fprintf (stderr, "poll: bad option\n");
			return 2;
		}
	}
	if (logpath) {
		logf = fopen (logpath, "w");
		if (!logf) {
			fprintf (stderr, "poll: cannot open %s\n", logpath);
			return 1;
		}
	}

	hinst = GetModuleHandleW (NULL);
	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = poll_proc;
	wc.hInstance = hinst;
	wc.lpszClassName = POLL_CLASS;
	if (!RegisterClassW (&wc)) {
		fprintf (stderr, "poll: RegisterClass failed (err %lu)\n",
			 (unsigned long) GetLastError ());
		return 1;
	}

	//NOTE: raw input for the mouse, the same registration an SDL window in
	//NOTE relative mouse mode makes (usagePage 1, usage 2). Without it the hook
	//NOTE has nothing to hand a delta to, and the crosshair would never move.
	RAWINPUTDEVICE rid;
	rid.usUsagePage = 0x01;
	rid.usUsage = 0x02;
	rid.dwFlags = RIDEV_INPUTSINK;
	rid.hwndTarget = NULL;	//NOTE: set once the window exists, below.
	hwnd_main = CreateWindowExW (0, POLL_CLASS, POLL_TITLE, WS_OVERLAPPEDWINDOW,
				     CW_USEDEFAULT, CW_USEDEFAULT, POLL_W, POLL_H,
				     NULL, NULL, hinst, NULL);
	if (!hwnd_main) {
		fprintf (stderr, "poll: CreateWindow failed (err %lu)\n",
			 (unsigned long) GetLastError ());
		return 1;
	}
	rid.hwndTarget = hwnd_main;
	if (!RegisterRawInputDevices (&rid, 1, sizeof rid))
		fprintf (stderr, "poll: RegisterRawInputDevices failed (err %lu)\n",
			 (unsigned long) GetLastError ());

	//NOTE: a frame loop rather than a message-only wait: the polled keys are read
	//NOTE per frame, and a window that only wakes on messages would not see a key
	//NOTE whose state went down and up between two of them.
	ShowWindow (hwnd_main, SW_SHOWNORMAL);
	UpdateWindow (hwnd_main);
	cross_x = POLL_W / 2;
	cross_y = POLL_H / 2;
	marker_x = 24;
	marker_y = POLL_H - 24;

	MSG m;
	ULONGLONG next = GetTickCount64 () + POLL_FRAME_MS;
	while (1) {
		while (PeekMessageW (&m, NULL, 0, 0, PM_REMOVE)) {
			if (m.message == WM_QUIT) goto done;
			TranslateMessage (&m);
			DispatchMessageW (&m);
		}
		if (GetTickCount64 () >= next) {
			next = GetTickCount64 () + POLL_FRAME_MS;
			poll_keys ();
			poll_foreground ();
			poll_draw (hwnd_main);
		} else {
			Sleep (4);
		}
	}
done:
	//NOTE: give the registration back whatever happened. An unhooked run never
	//NOTE registers, so this is normally a no-op against the real API; a run
	//NOTE that did register through the hook but lost the block afterwards
	//NOTE would otherwise leave an entry standing.
	if (hotkey_reg) UnregisterHotKey (hwnd_main, POLL_HOTKEY_ID);
	logline ("exited after %llu frames, %llu raw reports", poll_frames, raw_count);
	if (logf) fclose (logf);
	UnregisterClassW (POLL_CLASS, hinst);
	return 0;
}
