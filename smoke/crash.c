//
//	crash — the backtrace probe: a window that crashes on purpose, deep
//	inside a call chain, so the debug tool's backtrace/frame/print actions
//	have something real to walk after the SIGSEGV stop.
//
//usage: crash [-d MS | --delay MS]
//
//	The window comes up, the message pump runs for MS milliseconds
//	(default 5000), then the crash chain runs on the main thread:
//	main -> crash_l1 -> crash_l2 -> crash_l3 -> crash_l4 -> crash_boom.
//	Every level carries its own distinctive locals (`value`, `tag`) so a
//	selected frame's `print` shows something unique. Built -O0 -g (see the
//	Makefile rule) so every frame and every local survives for gdb.
//

#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APP_W		480
#define APP_H		320
#define DEFAULT_DELAY	5000

//NOTE: the chain runs bottom-up in the file (boom first, main last calls it
//NOTE through the levels), -O0 so no level is ever inlined into its caller:
//NOTE each one keeps a real frame and its locals stay on the stack, printable
//NOTE with `frame N` + `print value` / `print tag`.

static void
crash_boom (void)
{
	//NOTE: the crash itself: a null write is an access violation (0xC0000005),
	//NOTE which gdb reports as SIGSEGV and stops on — the state the backtrace
	//NOTE test walks. volatile so no optimization can elide the write.
	volatile int* p = NULL;
	int boom_value = 0xdead;
	const char* from = "crash_l4";

	printf ("crash: boom: about to write to NULL (from %s)\n", from);
	fflush (stdout);
	*p = boom_value;
}

static void
crash_l4 (void)
{
	int value = 4;
	//NOTE: the char array is there for `print tag` to find — but on this box
	//NOTE gdb's iconv cannot do the CP65001<->UTF-32 conversion printing a
	//NOTE char array needs (the same gap as the startup "could not convert
	//NOTE 'main'" warning), so it answers "Converting character sets: Invalid
	//NOTE argument". Int and pointer locals (value, boom_value, p) print fine;
	//NOTE raw `x/16cb tag` shows the bytes.
	char tag[16] = "level-4";

	printf ("crash: entering level 4\n");
	fflush (stdout);
	crash_boom ();
	//NOTE: unreachable — crash_boom does not return — but the touch keeps the
	//NOTE locals live even if this file is ever built with optimization.
	if (value < 0)
		printf ("crash: %s value=%d\n", tag, value);
}

static void
crash_l3 (void)
{
	int value = 3;
	char tag[16] = "level-3";

	printf ("crash: entering level 3\n");
	fflush (stdout);
	crash_l4 ();
	if (value < 0)
		printf ("crash: %s value=%d\n", tag, value);
}

static void
crash_l2 (void)
{
	int value = 2;
	char tag[16] = "level-2";

	printf ("crash: entering level 2\n");
	fflush (stdout);
	crash_l3 ();
	if (value < 0)
		printf ("crash: %s value=%d\n", tag, value);
}

static void
crash_l1 (void)
{
	int value = 1;
	char tag[16] = "level-1";

	printf ("crash: entering level 1\n");
	fflush (stdout);
	crash_l2 ();
	if (value < 0)
		printf ("crash: %s value=%d\n", tag, value);
}

static LRESULT CALLBACK
wndproc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_CLOSE:
		//NOTE: swallowed on purpose: the window is a prop for the launch flow,
		//NOTE the crash is the point — closing it must not end the session
		//NOTE early. The pump below is time-bounded, not message-bounded.
		return 0;
	}
	//NOTE: W spelled out: the bare DefWindowProc is the *ANSI* entry point
	//NOTE in this build, and an ANSI proc answering the WM_SETTEXT that
	//NOTE CreateWindowExW sends with a wide lParam stores the title as the
	//NOTE first character before its first null byte — "w", measured.
	return DefWindowProcW (hwnd, msg, wp, lp);
}

int
main (int argc, char** argv)
{
	//NOTE: binary mode so the bytes that reach wintest's pipe are exactly the
	//NOTE bytes written here (house rule, same as echo.c).
	_setmode (_fileno (stdout), _O_BINARY);
	_setmode (_fileno (stderr), _O_BINARY);

	unsigned delay_ms = DEFAULT_DELAY;
	for (int i = 1; i < argc; i++) {
		if (strcmp (argv[i], "-d") && strcmp (argv[i], "--delay")) {
			fprintf (stderr, "crash: unknown argument '%s'\n", argv[i]);
			return 2;
		}
		if (i + 1 >= argc) {
			fprintf (stderr, "crash: %s needs a number of milliseconds\n", argv[i]);
			return 2;
		}
		delay_ms = (unsigned) strtoul (argv[++i], NULL, 10);
	}

	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = wndproc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.lpszClassName = L"wintest.crash";
	wc.hCursor = LoadCursorW (NULL, MAKEINTRESOURCEW (32512));	//NOTE: IDC_ARROW
	wc.hbrBackground = (HBRUSH) (COLOR_WINDOW + 1);
	if (!RegisterClassW (&wc))
		return 1;

	HWND hwnd = CreateWindowExW (0, wc.lpszClassName, L"wintest crash",
				     WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
				     APP_W, APP_H, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd)
		return 1;
	ShowWindow (hwnd, SW_SHOW);
	UpdateWindow (hwnd);

	//NOTE: flushed line by line on purpose: pipe stdout is block-buffered,
	//NOTE and a crashing process never flushes its buffer on exit — without
	//NOTE the fflush the progress lines would die in the buffer with the
	//NOTE process and get_output would see nothing.
	printf ("crash: window up, crashing in %u ms\n", delay_ms);
	fflush (stdout);

	//NOTE: time-bounded pump: the window stays responsive (and the launch
	//NOTE flow's window wait, hook injection and the gdb attach all get their
	//NOTE time — attach measured ~1-2 s, hence the 5 s default) until the
	//NOTE deadline, then the crash chain runs directly on this thread, so the
	//NOTE backtrace is the pure app chain, not message-dispatch frames.
	ULONGLONG deadline = GetTickCount64 () + delay_ms;
	while (GetTickCount64 () < deadline) {
		MSG m;
		while (PeekMessage (&m, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage (&m);
			DispatchMessage (&m);
		}
		Sleep (10);
	}

	crash_l1 ();
	return 0;
}
