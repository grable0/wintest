//
//	hangwin — a window whose thread stops pumping, to see what wintest does to
//	a target that never answers.
//
//	It shows a window, then hangs its own thread forever: no GetMessage, no
//	DefWindowProc, nothing. The window stays on the desktop, IsWindow says it is
//	alive, and every message sent to it from outside goes nowhere.
//
//	What this is for: PrintWindow and the UI Automation client both wait for an
//	answer a stopped thread never gives, and a call that never returns takes the
//	agent thread — and with it the whole server — down with it. Measured
//	2026-12-23 before the fix: a screenshot of this window never came back, and
//	every later tool call queued behind it.
//
//	What wintest does with it now (all verified against this window):
//
//	  screenshot / get_pixel   the grab runs on a thread of its own and is
//				   abandoned after WINTEST_CAPTURE_DEADLINE_MS; the tool
//				   says the window's thread did not answer
//	  describe_window          the UIA peek is skipped when WM_NULL goes unanswered
//	  uia_tree / uia_action    refused outright, rather than waited on
//	  set_window_rect          SetWindowPos blocks; the job outlives
//				   WINTEST_JOB_DEADLINE_MS, the agent thread is retired
//				   and a replacement takes the queue — the next call works
//	  (idle)                   left alone for WINTEST_IDLE_MS it is closed with
//				   WM_CLOSE, and terminated when it does not go
//
//	Note what it is NOT: it never touches the user's desktop, sends no input,
//	and dies with the session like any launched app.
//
//	usage: hangwin.exe
//

#ifndef UNICODE
	#define UNICODE
#endif
#ifndef _UNICODE
	#define _UNICODE
#endif

#include <windows.h>

static LRESULT CALLBACK
hangwin_proc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_DESTROY) {
		PostQuitMessage (0);
		return 0;
	}
	return DefWindowProcW (hwnd, msg, wp, lp);
}

int
main (void)
{
	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = hangwin_proc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.hCursor = LoadCursor (NULL, IDC_ARROW);
	wc.lpszClassName = L"hangwin";
	RegisterClassW (&wc);

	HWND hwnd = CreateWindowExW (0, L"hangwin", L"hangwin — a window that never answers",
				     WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
				     320, 200, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd) return 1;
	ShowWindow (hwnd, SW_SHOW);
	UpdateWindow (hwnd);

	//NOTE: the hang: the thread stops pumping. Everything that sends this window
	//NOTE a message from outside is now waiting for an answer that never comes.
	//NOTE A window message that would close it (WM_CLOSE) is queued and never
	//NOTE looked at, which is why wintest has to terminate it.
	for (;;) Sleep (1000);
	return 0;
}
