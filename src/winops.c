// wintest window operations: geometry, show state, foreground, close/kill and
// wait-for-window. All run as jobs on the agent thread (callers go through
// wintest_agent_run in tools.c); coordinates are real pixels here — the tool
// layer converts from scaled space.

#include "wintest.h"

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


int
wintest_kill_pid (DWORD pid)
{
	HANDLE proc = OpenProcess (PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
	if (!proc) return -1;
	TerminateProcess (proc, 1);
	WaitForSingleObject (proc, 2000);
	CloseHandle (proc);
	return 0;
}


int
wintest_window_close (HWND hwnd, int timeout_ms)
{
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	PostMessage (hwnd, WM_CLOSE, 0, 0);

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
		char title[512] = { 0 };
		GetWindowTextA (hwnd, title, (int) sizeof title);
		if (!strstr (title, ctx->title_contains)) return TRUE;
	}
	if (ctx->cls) {
		char cls[256] = { 0 };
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
