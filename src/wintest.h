// wintest — drive Windows applications on a private desktop.
//
// One header for the whole application: session state and the agent-thread job
// queue (desktop.c), window operations (winops.c), input synthesis (input.c),
// coordinate scaling (scale.c), capture and PNG encoding (capture.c), text
// extraction (text.c) and the MCP tool layer (tools.c).

#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>

#include <stddef.h>
#include <stdint.h>

//NOTE: identical to mcpc's MCPC_C23PTCH_KW1 shims, so whichever header lands
//NOTE: first in a TU the redefinitions are benign; <stdbool.h> itself would
//NOTE: clash with mcpc's.
#define bool _Bool
#define true (1)
#define false (0)

//NOTE: w64devkit's headers lack this one; 0x001F01FF is the documented
//NOTE: DESKTOP_ALL_ACCESS (STANDARD_RIGHTS_REQUIRED | SYNCHRONIZE | 0x01FF).
#ifndef DESKTOP_ALL_ACCESS
	#define DESKTOP_ALL_ACCESS 0x001F01FF
#endif

struct mcpc_server;		// mcpc_server_t; tools.c includes the real header


//
//	config
//

#ifndef WINTEST_DESKTOP_NAME
	#define WINTEST_DESKTOP_NAME	L"wintest"
#endif

#ifndef WINTEST_MAX_WINDOWS
	#define WINTEST_MAX_WINDOWS		256
#endif

#ifndef WINTEST_MAX_PROCS
	#define WINTEST_MAX_PROCS		64
#endif

#ifndef WINTEST_CAPTURE_MAX_DIM
	#define WINTEST_CAPTURE_MAX_DIM		8192
#endif

#ifndef WINTEST_CAPTURE_MAX_BYTES
	#define WINTEST_CAPTURE_MAX_BYTES	(4u << 20)	// slideshow payload cap
#endif

#ifndef WINTEST_CAPTURE_FPS_CAP
	#define WINTEST_CAPTURE_FPS_CAP		10
#endif

#ifndef WINTEST_CAPTURE_FRAMES_CAP
	#define WINTEST_CAPTURE_FRAMES_CAP	20
#endif


//
//	session state (desktop.c)
//

extern HDESK wintest_desktop;		// the agent desktop, open for the process lifetime
extern double wintest_scale;		// session coordinate scale, (0, 1]; 1.0 = real pixels


//
//	bitmap
//

struct wintest_bmp {
	size_t w;
	size_t h;
	uint8_t* px;			// 32bpp BGRA, top-down, stride == w * 4
};


//
//	window info
//

struct wintest_window {
	HWND hwnd;
	DWORD pid;
	char title[512];
	char cls[256];
	RECT rect;			// real screen pixels on the agent desktop
	bool minimized;
	bool front;			// frontmost of its set: the desktop's active window
};


//
//	agent thread and job queue (desktop.c)
//

// A job runs on the agent thread, whose current desktop is the agent desktop.
// Returns the job's status: 0 success, negative failure.
typedef int (*wintest_jobfn) (void* arg);

// Start the agent thread on wintest_desktop. 0 success, negative failure.
extern int wintest_agent_start (void);

// Post fn/arg to the agent thread and block until it finished; returns its
// status. Only the server thread calls this (mcpc serves one request at a
// time), so the queue is a single slot.
extern int wintest_agent_run (wintest_jobfn fn, void* arg);

// Drain pending window messages (foreground changes settle while a job waits).
extern void wintest_pump (void);


//
//	desktop lifecycle, launch, enumeration (desktop.c)
//

// Create (or reopen a leftover) agent desktop and register launched pids.
// 0 success, negative failure.
extern int wintest_desktop_init (void);

// WM_CLOSE every launched app's windows, wait briefly, terminate survivors,
// close the desktop. Idempotent.
extern void wintest_desktop_cleanup (void);

// Set by main.c to a function that stops the mcpc server. The agent thread
// calls it when a watched launched app exits or crashes, so the session ends
// with its app; the kill-on-close job makes the server's death end the app.
extern void (*wintest_session_exit) (void);

// The agent desktop's name: WINTEST_DESKTOP_NAME unless --desktop= overrode
// it. A name another security context already owns cannot be opened (err 5),
// so a second server can pick its own. Wide, like the Win32 desktop API.
extern const wchar_t* wintest_desktop_name;

// True when hwnd is a top-level window of the agent desktop.
extern bool wintest_window_on_desktop (HWND hwnd);

// Visible, not a tool window, not cloaked, not zero-size — what counts as a
// window the agent may see and address.
extern bool wintest_window_shows (HWND hwnd);

// Launch path (with args and optional cwd) from the agent thread so the child
// inherits the desktop, then poll up to wait_ms for its first visible window
// (the process exiting first ends the wait early). On success *pid_out gets
// the child pid; 0 = window found, 1 = timed out (the app may simply be slow
// or spawn its window in another process), 2 = the process exited without
// ever showing a window, negative = -Win32Error from CreateProcess.
extern int wintest_launch (const char* path, const char* const* args, size_t nargs,
			   const char* cwd, int wait_ms, DWORD* pid_out);

// Same, for callers already running on the agent thread (no job post).
extern int wintest_launch_agent (const char* path, const char* const* args, size_t nargs,
				 const char* cwd, int wait_ms, DWORD* pid_out);

// Collect top-level windows of the agent desktop into out (at most cap).
// Returns the count, or -1 on failure.
extern ssize_t wintest_list_windows (struct wintest_window* out, size_t cap);


//
//	window operations (winops.c)
//

// Attach our input state to the window's input thread and make it foreground on
// the agent desktop. Returns the attached thread id, or 0 when nothing was
// attached (pass the result to wintest_detach).
extern DWORD wintest_attach_foreground (HWND hwnd);
extern void wintest_detach (DWORD tid);

extern int wintest_window_move (HWND hwnd, int x, int y);	// real pixels
extern int wintest_window_resize (HWND hwnd, int w, int h);	// real pixels
extern int wintest_window_minimize (HWND hwnd);
extern int wintest_window_maximize (HWND hwnd);
extern int wintest_window_restore (HWND hwnd);
extern int wintest_window_bring_to_front (HWND hwnd);
// WM_CLOSE, wait up to timeout_ms, terminate the process if still alive.
extern int wintest_window_close (HWND hwnd, int timeout_ms);
extern int wintest_kill_pid (DWORD pid);
// Poll until a window matches (any of pid / title_contains / class given),
// timeout_ms budget; 0 success with out filled, -1 timeout/failure.
extern int wintest_wait_for_window (DWORD pid, const char* title_contains, const char* cls,
				    int timeout_ms, struct wintest_window* out);


//
//	input synthesis (input.c) — coordinates are screenshot-pixel-space image points
//	(0,0 = top-left of the window's delivered image; see input.c)
//

extern int wintest_input_move (HWND hwnd, int x, int y);
extern int wintest_input_click (HWND hwnd, int x, int y, const char* button, int clicks);
extern int wintest_input_drag (HWND hwnd, int x1, int y1, int x2, int y2,
			       const char* button, int duration_ms);
extern int wintest_input_scroll (HWND hwnd, int delta);	// positive = up, in wheel notches
extern int wintest_input_type_text (HWND hwnd, const char* text);	// UTF-8
// Chord: press all keys in order, release in reverse. Key names: modifier and
// special names (ctrl, alt, shift, win, enter, esc, tab, space, backspace,
// delete, insert, home, end, pgup, pgdn, arrows, f1..f24) or single letters
// and digits.
extern int wintest_input_press_keys (HWND hwnd, const char* const* keys, size_t nkeys);

// Key name to virtual-key code; *unicode gets true for letters/digits typed
// via WM_CHAR. 0 when the name is unknown. For tests.
extern WORD wintest_key_lookup (const char* name, bool* unicode);


//
//	coordinate scaling (scale.c)
//

// Scaled-space coordinate to real pixels (session scale).
extern int wintest_real_coord (double scaled);
// Real pixels to scaled-space coordinate/extent.
extern int wintest_scaled_coord (int real);
// Box-average downscale of bmp by factor (0, 1); >= 1.0 is a no-op.
extern int wintest_bmp_scale (struct wintest_bmp* bmp, double factor);


//
//	capture (capture.c)
//

// Grab hwnd's full frame (DWM extended bounds) at real pixels.
extern int wintest_capture_window (HWND hwnd, struct wintest_bmp* out);
// Encode bmp as PNG into a malloc'd buffer; 0 success, negative failure.
extern int wintest_bmp_png (const struct wintest_bmp* bmp, uint8_t** png_out, size_t* len_out);


//
//	text extraction (text.c)
//

// Window title plus child-control texts (WM_GETTEXT) plus a UIA peek, formatted
// as a text block into out; 0 success, negative failure.
extern int wintest_get_text (HWND hwnd, char* out, size_t cap, size_t* len_out);


//
//	MCP tool layer (tools.c)
//

// Register every wintest tool on the mcpc server. 0 success, negative failure.
extern int wintest_tools_register (struct mcpc_server* sv);
