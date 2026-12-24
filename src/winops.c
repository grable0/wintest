// wintest window operations: geometry, show state, foreground, close/kill,
// wait-for-window, the inspection read (describe_window), the process-name
// read (wintest_proc_name) and raw send_message. All run as jobs on the
// agent thread (callers go through wintest_agent_run in tools.c);
// coordinates are real pixels here — the tool layer converts from scaled
// space.

#include "wintest.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


int
wintest_window_move (HWND hwnd, int x, int y)
{
	return SetWindowPos (hwnd, NULL, x, y, 0, 0,
			     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) ? 0 : -1;
}


int
wintest_window_resize (HWND hwnd, int w, int h)
{
	return SetWindowPos (hwnd, NULL, 0, 0, w, h,
			     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE) ? 0 : -1;
}


int
wintest_window_minimize (HWND hwnd)
{
	return ShowWindow (hwnd, SW_MINIMIZE) ? 0 : -1;
}


int
wintest_window_maximize (HWND hwnd)
{
	return ShowWindow (hwnd, SW_MAXIMIZE) ? 0 : -1;
}


int
wintest_window_restore (HWND hwnd)
{
	return ShowWindow (hwnd, SW_RESTORE) ? 0 : -1;
}


// Attach our input state to the window's input thread without changing
// foreground. Returns the attached thread id, or 0 when nothing was attached
// (pass the result to wintest_detach).
DWORD
wintest_attach_input (HWND hwnd)
{
	DWORD tid = GetWindowThreadProcessId (hwnd, NULL);
	if (!tid || tid == GetCurrentThreadId ()) return 0;
	return AttachThreadInput (GetCurrentThreadId (), tid, TRUE) ? tid : 0;
}


// Attach our input state to the window's input thread and make it foreground on
// the agent desktop. Returns the attached thread id, or 0 when nothing was
// attached (pass the result to wintest_detach).
DWORD
wintest_attach_foreground (HWND hwnd)
{
	DWORD tid = wintest_attach_input (hwnd);
	SetForegroundWindow (hwnd);
	return tid;
}


void
wintest_detach (DWORD tid)
{
	if (tid && tid != GetCurrentThreadId ())
		AttachThreadInput (GetCurrentThreadId (), tid, FALSE);
}


int
wintest_window_bring_to_front (HWND hwnd)
{
	//NOTE: the agent desktop has its own foreground state (foreground is
	//NOTE: per-desktop), but it cannot be read back from this thread, so this
	//NOTE: is best-effort: reorder to the top of the agent desktop's z-order
	//NOTE: and try the foreground attach anyway.
	//NOTE: verified 2026-12-17 (probe17): on the private desktop the z-order
	//NOTE: reorder does not commit when the caller is not the window's owning
	//NOTE: thread - BringWindowToTop and SetWindowPos(HWND_TOP) both return
	//NOTE: success and the z-order chain is unchanged - so in practice this
	//NOTE: only switches which window the desktop keeps active. Nothing in
	//NOTE: the product may depend on the reorder: input is addressed by hwnd
	//NOTE: and capture is PrintWindow, both independent of z-order.
	DWORD tid = wintest_attach_foreground (hwnd);
	BringWindowToTop (hwnd);
	wintest_detach (tid);
	return 0;
}


// Terminate a process and wait for it to actually go.
//
//NOTE: 0 = it is gone, -1 = it could not be signalled at all (no such process
//NOTE: or access denied), WINTEST_KILL_SURVIVED = TerminateProcess went through
//NOTE: but the process is still alive after the grace period. Not a hypothetical:
//NOTE: an app the kernel cannot finish off survives the signal, and a caller
//NOTE: told "killed" would go on believing a window that is still there.

int
wintest_kill_pid (DWORD pid)
{
	HANDLE proc = OpenProcess (PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
	if (!proc) return -1;
	//NOTE: checked, because a failure here leaves the process running and the
	//NOTE: caller reporting a kill that never happened.
	bool ok = TerminateProcess (proc, 1) != FALSE;
	DWORD wait = ok ? WaitForSingleObject (proc, WINTEST_KILL_WAIT_MS) : WAIT_FAILED;
	CloseHandle (proc);
	if (!ok) return -1;
	//NOTE: WAIT_OBJECT_0 is the process handle signalled at exit; a timeout
	//NOTE means it is still running, WAIT_FAILED that the wait itself broke.
	return wait == WAIT_OBJECT_0 ? 0 : WINTEST_KILL_SURVIVED;
}


int
wintest_window_close (HWND hwnd, int timeout_ms)
{
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	//NOTE: the W entry point, like every other post in this tree: the bare one is
	//NOTE the ANSI entry point, which narrows a character message's wParam.
	PostMessageW (hwnd, WM_CLOSE, 0, 0);

	ULONGLONG deadline = GetTickCount64 () + (ULONGLONG) timeout_ms;
	while (GetTickCount64 () < deadline) {
		if (!IsWindow (hwnd)) return 0;
		Sleep (50);
		wintest_pump ();
	}
	//NOTE: stubborn app: terminate its process rather than leave it behind.
	return pid ? wintest_kill_pid (pid) : -1;
}


struct wintest_wait_ctx {
	DWORD pid;
	const char* title_contains;
	const char* cls;
	struct wintest_window found;
	bool have;
};


static BOOL CALLBACK
wintest_wait_cb (HWND hwnd, LPARAM lp)
{
	struct wintest_wait_ctx* ctx = (struct wintest_wait_ctx*) lp;
	if (!wintest_window_shows (hwnd)) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	if (ctx->pid && pid != ctx->pid) return TRUE;
	if (ctx->title_contains) {
		char title[WINTEST_TITLE_CAP] = { 0 };
		GetWindowTextA (hwnd, title, (int) sizeof title);
		if (!strstr (title, ctx->title_contains)) return TRUE;
	}
	if (ctx->cls) {
		char cls[WINTEST_CLASS_CAP] = { 0 };
		if (!GetClassNameA (hwnd, cls, (int) sizeof cls)) return TRUE;
		if (strcmp (cls, ctx->cls) != 0) return TRUE;
	}
	ctx->found.hwnd = hwnd;
	ctx->found.pid = pid;
	ctx->found.title[0] = ctx->found.cls[0] = '\0';
	GetWindowTextA (hwnd, ctx->found.title, (int) sizeof ctx->found.title);
	GetClassNameA (hwnd, ctx->found.cls, (int) sizeof ctx->found.cls);
	GetWindowRect (hwnd, &ctx->found.rect);
	ctx->found.minimized = IsIconic (hwnd);
	ctx->have = true;
	return FALSE;
}


int
wintest_wait_for_window (DWORD pid, const char* title_contains, const char* cls, int timeout_ms,
			 struct wintest_window* out)
{
	struct wintest_wait_ctx ctx = { pid, title_contains, cls, { 0 }, false };
	ULONGLONG deadline = GetTickCount64 () + (ULONGLONG) timeout_ms;
	do {
		EnumDesktopWindows (wintest_desktop, wintest_wait_cb, (LPARAM) &ctx);
		if (ctx.have) {
			if (out) *out = ctx.found;
			return 0;
		}
		Sleep (100);
		wintest_pump ();
	} while (GetTickCount64 () < deadline);
	return -1;
}


//
//	inspection: describe_window
//

// Bounded append, same contract as text.c's (a second copy so the inspection
// reads do not have to reach into the text TU's statics).
static size_t
wintest_apf (char* out, size_t cap, size_t n, const char* fmt, ...)
{
	if (n >= cap - 1) return n;
	va_list ap;
	va_start (ap, fmt);
	int k = vsnprintf (out + n, cap - n, fmt, ap);
	va_end (ap);
	if (k < 0) return n;
	return n + (size_t) k < cap - 1 ? n + (size_t) k : cap - 1;
}

// One rect line, dual geometry like fmt_window: scaled-space first, real
// pixels in parentheses below scale 1.0.
static size_t
wintest_apf_rect (char* out, size_t cap, size_t n, const char* label, const RECT* r)
{
	int w = (int) (r->right - r->left);
	int h = (int) (r->bottom - r->top);
	if (wintest_scale >= 1.0)
		return wintest_apf (out, cap, n, "%s=%d,%d %dx%d\n", label, (int) r->left,
				    (int) r->top, w, h);
	return wintest_apf (out, cap, n, "%s=%d,%d %dx%d (real %d,%d %dx%d)\n", label,
			    wintest_scaled_coord (r->left), wintest_scaled_coord (r->top),
			    wintest_scaled_coord (w), wintest_scaled_coord (h),
			    (int) r->left, (int) r->top, w, h);
}

// One window's class/title as "class \"title\"", bounded, into buf.
static void
wintest_id_of (HWND hwnd, char* buf, size_t cap)
{
	char cls[WINTEST_CLASS_CAP] = { 0 };
	char title[WINTEST_TITLE_CAP] = { 0 };
	GetClassNameA (hwnd, cls, (int) sizeof cls);
	GetWindowTextA (hwnd, title, (int) sizeof title);
	snprintf (buf, cap, "%s \"%s\"", cls, title);
}


// z-order index: 1 = topmost, counting every top-level window of this desktop
// above it (the GW_HWNDPREV chain walks the z-order, invisible and tool
// windows included — they occupy slots a real user would see around).
static int
wintest_z_index (HWND hwnd)
{
	int idx = 1;
	HWND w;
	for (int k = 0; k < 512 && (w = GetWindow (hwnd, GW_HWNDPREV)) != NULL; k++)
		idx++;
	return idx;
}


// Does the window's UI thread answer a message?
//
//NOTE: UI Automation asks the app for its tree over COM, and an app that has
//stopped pumping never answers: the call blocks for as long as the caller is
//willing to wait, which is forever (measured 2026-12-23 — describe_window with
//texts=1 on a window whose thread had stopped pumping never returned). Every
//UIA entry point asks this first, so a hung app is refused instead of waited on.
bool
wintest_thread_answers (HWND hwnd)
{
	if (!hwnd || !IsWindow (hwnd)) return false;
	DWORD_PTR res = 0;
	return SendMessageTimeoutW (hwnd, WM_NULL, 0, 0,
				    SMTO_ABORTIFHUNG | SMTO_BLOCK, WINTEST_ANSWER_PROBE_MS, &res) != 0;
}


int
wintest_describe_window (HWND hwnd, char* out, size_t cap, size_t* len_out)
{
	if (!out || cap < 2) return -1;
	size_t n = 0;

	DWORD pid = 0;
	DWORD tid = GetWindowThreadProcessId (hwnd, &pid);
	char title[WINTEST_TITLE_CAP] = { 0 };
	char cls[WINTEST_CLASS_CAP] = { 0 };
	GetWindowTextA (hwnd, title, (int) sizeof title);
	GetClassNameA (hwnd, cls, (int) sizeof cls);

	n = wintest_apf (out, cap, n, "hwnd=%llu pid=%u tid=%u\n",
			 (unsigned long long) (intptr_t) hwnd, (unsigned) pid, (unsigned) tid);
	n = wintest_apf (out, cap, n, "title=\"%s\" class=%s\n", title, cls);

	LONG style = GetWindowLongA (hwnd, GWL_STYLE);
	LONG exstyle = GetWindowLongA (hwnd, GWL_EXSTYLE);
	n = wintest_apf (out, cap, n, "style=0x%08lx exstyle=0x%08lx\n",
			 (unsigned long) style, (unsigned long) exstyle);

	HWND owner = GetWindow (hwnd, GW_OWNER);
	HWND parent = GetParent (hwnd);
	char oname[768] = { 0 };
	char pname[768] = { 0 };
	if (owner) wintest_id_of (owner, oname, sizeof oname);
	if (parent) wintest_id_of (parent, pname, sizeof pname);
	n = wintest_apf (out, cap, n, "owner=%s parent=%s\n",
			 owner ? oname : "-", parent ? pname : "-");

	// Frame rect: the exact bounds capture grabs; the client rect follows it.
	RECT frame;
	if (DwmGetWindowAttribute (hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof frame))
		GetWindowRect (hwnd, &frame);
	n = wintest_apf_rect (out, cap, n, "frame", &frame);
	RECT client = { 0 };
	GetClientRect (hwnd, &client);
	POINT org = { 0, 0 };
	MapWindowPoints (hwnd, NULL, &org, 1);
	client.left = org.x;
	client.top = org.y;
	client.right += org.x;
	client.bottom += org.y;
	n = wintest_apf_rect (out, cap, n, "client", &client);

	n = wintest_apf (out, cap, n, "z-index=%d (1 = topmost of the desktop's top-level windows)\n",
			 wintest_z_index (hwnd));

	BOOL cloaked = FALSE;
	if (FAILED (DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked, sizeof cloaked)))
		cloaked = FALSE;
	n = wintest_apf (out, cap, n,
			 "visible=%d minimized=%d zoomed=%d cloaked=%d\n",
			 (int) IsWindowVisible (hwnd), (int) IsIconic (hwnd),
			 (int) IsZoomed (hwnd), (int) cloaked);

	// Thread responsiveness: a WM_NULL that a hung UI thread never answers.
	DWORD_PTR nul = 0;
	DWORD_PTR sr = SendMessageTimeoutW (hwnd, WM_NULL, 0, 0,
					    SMTO_ABORTIFHUNG | SMTO_BLOCK, WINTEST_ANSWER_PROBE_MS, &nul);
	if (sr)
		n = wintest_apf (out, cap, n, "thread: responsive (WM_NULL answered)\n");
	else
		n = wintest_apf (out, cap, n, "thread: NO ANSWER to WM_NULL within %d ms "
				 "(hung or blocked)\n", WINTEST_ANSWER_PROBE_MS);

	// Focus chain: the thread's own active/focused windows, and the capture.
	GUITHREADINFO gi = { 0 };
	gi.cbSize = sizeof gi;
	if (tid && GetGUIThreadInfo (tid, &gi)) {
		char fbuf[768] = { 0 };
		char abuf[768] = { 0 };
		if (gi.hwndFocus) wintest_id_of (gi.hwndFocus, fbuf, sizeof fbuf);
		if (gi.hwndActive) wintest_id_of (gi.hwndActive, abuf, sizeof abuf);
		n = wintest_apf (out, cap, n, "focus hwnd=%llu %s\n",
				 gi.hwndFocus ? (unsigned long long) (intptr_t) gi.hwndFocus : 0ull,
				 gi.hwndFocus ? fbuf : "(none)");
		n = wintest_apf (out, cap, n, "active hwnd=%llu %s\n",
				 gi.hwndActive ? (unsigned long long) (intptr_t) gi.hwndActive : 0ull,
				 gi.hwndActive ? abuf : "(none)");
	} else {
		n = wintest_apf (out, cap, n, "focus: thread state unreadable\n");
	}
	HWND grab = GetCapture ();
	if (grab) {
		char cbuf[768] = { 0 };
		wintest_id_of (grab, cbuf, sizeof cbuf);
		n = wintest_apf (out, cap, n, "capture hwnd=%llu %s\n",
				 (unsigned long long) (intptr_t) grab, cbuf);
	} else {
		n = wintest_apf (out, cap, n, "capture: none\n");
	}

	if (len_out) *len_out = n;
	return 0;
}


//
//	inspection: process name
//

#ifndef PROCESS_QUERY_LIMITED_INFORMATION
	#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#endif

// The image base name of pid into buf, or "" when it cannot be read (exited,
// access denied, or a protected process).
void
wintest_proc_name (DWORD pid, char* buf, size_t cap)
{
	buf[0] = '\0';
	HANDLE h = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!h) return;
	wchar_t path[MAX_PATH] = { 0 };
	DWORD len = (DWORD) (sizeof path / sizeof *path);
	if (QueryFullProcessImageNameW (h, 0, path, &len)) {
		const wchar_t* base = wcsrchr (path, L'\\');
		base = base ? base + 1 : path;
		WideCharToMultiByte (CP_UTF8, 0, base, -1, buf, (int) cap - 1, NULL, NULL);
	}
	CloseHandle (h);
}


//
//	manipulation: send_message
//

int
wintest_send_message (HWND hwnd, UINT msg, ULONGLONG wp, ULONGLONG lp, const char* text,
		      int timeout_ms, ULONGLONG* ret_out, bool* timed_out)
{
	wchar_t* wtext = NULL;
	if (text && *text) {
		//NOTE: -1 makes MultiByteToWideChar include the terminator, so the
		//NOTE: buffer a WM_SETTEXT-style consumer reads is properly ended.
		int wn = MultiByteToWideChar (CP_UTF8, 0, text, -1, NULL, 0);
		if (wn <= 0) return -1;
		wtext = malloc ((size_t) wn * sizeof (wchar_t));
		if (!wtext) return -1;
		if (MultiByteToWideChar (CP_UTF8, 0, text, -1, wtext, wn) <= 0) {
			free (wtext);
			return -1;
		}
	}
	if (timeout_ms < 0) timeout_ms = 0;
	if (timeout_ms > WINTEST_SEND_TIMEOUT_MS_MAX) timeout_ms = WINTEST_SEND_TIMEOUT_MS_MAX;

	//NOTE: SMTO_BLOCK waits the full timeout instead of returning immediately,
	//NOTE: so "timed out" means the thread really did not answer in time.
	DWORD_PTR res = 0;
	DWORD_PTR sr = SendMessageTimeoutW (hwnd, msg, (WPARAM) wp,
					    wtext ? (DWORD_PTR) wtext : (DWORD_PTR) (intptr_t) lp,
					    SMTO_ABORTIFHUNG | SMTO_BLOCK, (UINT) timeout_ms, &res);
	free (wtext);

	if (ret_out) *ret_out = (ULONGLONG) (uintptr_t) res;
	if (timed_out) *timed_out = false;
	if (sr) return 0;	//NOTE: the message went out; res is the app's own result.
	DWORD err = GetLastError ();
	//NOTE: a timeout is a result, not a failure: the call completed with an
	//NOTE: answer that never came. Only a send that never went out fails.
	if (err == ERROR_TIMEOUT) {
		if (timed_out) *timed_out = true;
		return 0;
	}
	fprintf (stderr, "wintest: SendMessageTimeout (msg 0x%04x) failed (err %lu)\n",
		 msg, (unsigned long) err);
	return -1;
}
