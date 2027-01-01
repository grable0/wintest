// anim.c — a small animating test target for wintest's manual verification.
//
// A plain Win32 window whose timer bounces a red rectangle at 20 fps, so
// wintest's `capture` slideshow returns frames that genuinely differ — the
// point is to prove the slideshow captures real-time changes, not just that
// the PNG pipeline works. Built by `make anim`; launch it through wintest
// like any other app (the smoke driver takes it via -a).

#include <windows.h>
#include <stdio.h>

#define ID_TIMER	1
#define APP_W		480
#define APP_H		320
#define BALL		40

static int ball_x = 20, ball_y = 20;
static int vx = 3, vy = 2;
//NOTE: verification aid: a second owned window pops at t=1s, so a driver can
//NOTE: check the app-scoped window set (both returned, one [front]) and the
//NOTE: front-change activation path.
static HWND second = NULL;
static ULONGLONG t0 = 0;

static LRESULT CALLBACK
wndproc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	//NOTE: verification aid: log activation and focus changes, so a driver can
	//NOTE: prove wintest's keep-focus invariant really reaches the app.
	switch (msg) {
	case WM_NCACTIVATE:
	case WM_ACTIVATE:
	case WM_SETFOCUS:
	case WM_KILLFOCUS:
		fprintf (stderr, "anim: t=%llu msg %u wp %lu\n",
			 (unsigned long long) GetTickCount64 (), (unsigned) msg, (unsigned long) wp);
		break;
	}
	switch (msg) {
	case WM_CREATE:
		SetTimer (hwnd, ID_TIMER, 50, NULL);
		t0 = GetTickCount64 ();
		return 0;

	case WM_TIMER: {
		//NOTE: pop the second owned window once, 1 s in.
		if (!second && GetTickCount64 () - t0 >= 1000) {
			second = CreateWindowExW (0, L"wintest.anim", L"wintest anim child",
						  WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
						  CW_USEDEFAULT, 240, 160, hwnd, NULL,
						  GetModuleHandleW (NULL), NULL);
			if (second) {
				ShowWindow (second, SW_SHOW);
				UpdateWindow (second);
			}
		}
		RECT rc;
		GetClientRect (hwnd, &rc);
		ball_x += vx;
		ball_y += vy;
		if (ball_x <= 0 || ball_x + BALL >= rc.right)
			vx = -vx;
		if (ball_y <= 0 || ball_y + BALL >= rc.bottom)
			vy = -vy;
		InvalidateRect (hwnd, NULL, FALSE);
		return 0;
	}

	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC hdc = BeginPaint (hwnd, &ps);
		HBRUSH red = CreateSolidBrush (RGB (200, 60, 60));
		HBRUSH old = (HBRUSH) SelectObject (hdc, red);
		RECT r = { ball_x, ball_y, ball_x + BALL, ball_y + BALL };
		FillRect (hdc, &r, red);
		SelectObject (hdc, old);
		DeleteObject (red);
		EndPaint (hwnd, &ps);
		return 0;
	}

	case WM_DESTROY:
		KillTimer (hwnd, ID_TIMER);
		PostQuitMessage (0);
		return 0;
	}
	//NOTE: DefWindowProcW spelled out: the bare name is the *ANSI* entry point
	//NOTE in this build, and an ANSI proc answering CreateWindowExW's WM_SETTEXT
	//NOTE with a wide lParam stores the title as its first character only.
	return DefWindowProcW (hwnd, msg, wp, lp);
}

int
main (void)
{
	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = wndproc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.lpszClassName = L"wintest.anim";
	wc.hCursor = LoadCursorW (NULL, MAKEINTRESOURCEW (32512));	//NOTE: IDC_ARROW
	wc.hbrBackground = (HBRUSH) (COLOR_WINDOW + 1);
	if (!RegisterClassW (&wc))
		return 1;

	HWND hwnd = CreateWindowExW (0, wc.lpszClassName, L"wintest anim",
				     WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
				     APP_W, APP_H, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd)
		return 1;

	ShowWindow (hwnd, SW_SHOW);
	UpdateWindow (hwnd);

	MSG m;
	while (GetMessage (&m, NULL, 0, 0) > 0) {
		TranslateMessage (&m);
		DispatchMessage (&m);
	}
	return 0;
}
