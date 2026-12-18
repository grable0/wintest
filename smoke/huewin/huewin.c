//
//	huewin — tiny win32 toy: a trackbar recolors the window, a button pops a message.
//

#ifndef UNICODE
	#define UNICODE
#endif
#ifndef _UNICODE
	#define _UNICODE
#endif

#include <windows.h>
#include <commctrl.h>
#include <stdint.h>

//NOTE: no comctl32 v6 manifest; the plain v5 trackbar is plenty for this toy.
enum {
	HUEWIN_ID_BUTTON		= 100,
	HUEWIN_ID_SLIDER		= 101,
};

static COLORREF huewin_bg;			// current window background color

// hue in [0,360) -> fully saturated rgb color (rainbow sweep)
static COLORREF huewin_hue_rgb( int hue)
{
	int sector = hue / 60;			// 0..5 rainbow band
	int rem = hue % 60;
	int v = 255;
	int q = v * (255 - rem) / 255;
	int t = v * rem / 255;
	uint8_t r, g, b;

	switch (sector) {
	case 0:		r = v; g = t; b = 0;	break;
	case 1:		r = q; g = v; b = 0;	break;
	case 2:		r = 0; g = v; b = t;	break;
	case 3:		r = 0; g = q; b = v;	break;
	case 4:		r = t; g = 0; b = v;	break;
	default:	r = v; g = 0; b = q;	break;
	}

	return RGB( r, g, b);
}

// pull the slider position and repaint the window in that hue
static void huewin_recolor( HWND hwnd)
{
	int hue = (int)SendDlgItemMessageW( hwnd, HUEWIN_ID_SLIDER, TBM_GETPOS, 0, 0);
	huewin_bg = huewin_hue_rgb( hue);
	InvalidateRect( hwnd, NULL, FALSE);
}


static LRESULT CALLBACK huewin_wndproc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	switch (msg) {
	case WM_CREATE: {
		RECT rc;
		GetClientRect( hwnd, &rc);

		CreateWindowW( L"BUTTON", L"&Hello!",
			WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
			(rc.right - 120) / 2, 40, 120, 32,
			hwnd, (HMENU)(intptr_t)HUEWIN_ID_BUTTON, GetModuleHandleW( NULL), NULL);

		CreateWindowExW( 0, TRACKBAR_CLASSW, NULL,
			WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_BOTTOM | TBS_AUTOTICKS | TBS_TOOLTIPS,
			16, 110, rc.right - 32, 70,
			hwnd, (HMENU)(intptr_t)HUEWIN_ID_SLIDER, GetModuleHandleW( NULL), NULL);

		SendDlgItemMessageW( hwnd, HUEWIN_ID_SLIDER, TBM_SETRANGE, TRUE, MAKELPARAM( 0, 359));
		SendDlgItemMessageW( hwnd, HUEWIN_ID_SLIDER, TBM_SETPOS, TRUE, 0);
		huewin_recolor( hwnd);
		return 0;
	}

	case WM_HSCROLL:
		huewin_recolor( hwnd);
		return 0;

	case WM_COMMAND:
		if (LOWORD( wparam) == HUEWIN_ID_BUTTON)
			MessageBoxW( hwnd, L"Hello from huewin! Drag the slider to paint the window.",
				L"huewin", MB_OK | MB_ICONINFORMATION);
		return 0;

	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC hdc = BeginPaint( hwnd, &ps);
		HBRUSH brush = CreateSolidBrush( huewin_bg);
		FillRect( hdc, &ps.rcPaint, brush);
		DeleteObject( brush);
		EndPaint( hwnd, &ps);
		return 0;
	}

	case WM_DESTROY:
		PostQuitMessage( 0);
		return 0;

	default:
		return DefWindowProcW( hwnd, msg, wparam, lparam);
	}
}


int main( void)
{
	INITCOMMONCONTROLSEX icc = {
		.dwSize = sizeof icc,
		.dwICC = ICC_BAR_CLASSES,
	};
	WNDCLASSEXW wc = { 0 };
	HWND hwnd;
	MSG msg;

	InitCommonControlsEx( &icc);

	wc.cbSize = sizeof wc;
	wc.lpfnWndProc = huewin_wndproc;
	wc.hInstance = GetModuleHandleW( NULL);
	wc.hCursor = LoadCursorW( NULL, IDC_ARROW);
	wc.lpszClassName = L"huewin";
	RegisterClassExW( &wc);

	hwnd = CreateWindowExW( 0, wc.lpszClassName, L"huewin — the slider paints the window",
		WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX),
		CW_USEDEFAULT, CW_USEDEFAULT, 380, 280,
		NULL, NULL, wc.hInstance, NULL);
	if (!hwnd) return 1;

	ShowWindow( hwnd, SW_SHOW);
	UpdateWindow( hwnd);

	while (GetMessageW( &msg, NULL, 0, 0) > 0) {
		TranslateMessage( &msg);
		DispatchMessageW( &msg);
	}

	return (int)msg.wParam;
}
