// gl.c — OpenGL capture probe: a plain Win32 window with a raw WGL context
// and immediate-mode rendering; two squares bounce at different frequencies
// over a static clear color, so wintest can see real motion in captures.
// Title: "gfx - opengl". Class: GfxProbe.
#include <windows.h>
#include <GL/gl.h>
#include <math.h>
#include <stdio.h>

static const int CW = 640, CH = 480;
static HWND g_hwnd;
static HDC g_dc;
static HGLRC g_rc;
static double g_t;

static void
draw_square (float x, float y, float r, float g, float b)
{
	const float S = 40;
	glColor3f (r, g, b);
	glBegin (GL_QUADS);
	glVertex2f (x, y);
	glVertex2f (x + S, y);
	glVertex2f (x + S, y + S);
	glVertex2f (x, y + S);
	glEnd ();
}

static void
render (void)
{
	RECT rc;
	int w, h;
	float x1, y1, x2, y2;

	GetClientRect (g_hwnd, &rc);
	w = rc.right;
	h = rc.bottom;
	glViewport (0, 0, w, h);
	glMatrixMode (GL_PROJECTION);
	glLoadIdentity ();
	glOrtho (0, w, 0, h, -1, 1);
	glMatrixMode (GL_MODELVIEW);
	glLoadIdentity ();

	glClearColor (0.09f, 0.09f, 0.11f, 1.0f);
	glClear (GL_COLOR_BUFFER_BIT);

	//NOTE: two squares on incommensurate sine paths: horizontal and
	//NOTE: vertical motion, so any capture pair differs somewhere.
	x1 = (sin (g_t * 1.1) * 0.5 + 0.5) * (w - 40);
	y1 = (sin (g_t * 0.7) * 0.5 + 0.5) * (h - 40);
	draw_square (x1, y1, 1.0f, 0.86f, 0.0f);
	x2 = (sin (g_t * 0.9 + 2.0) * 0.5 + 0.5) * (w - 40);
	y2 = (sin (g_t * 1.3 + 1.0) * 0.5 + 0.5) * (h - 40);
	draw_square (x2, y2, 0.0f, 0.8f, 1.0f);

	SwapBuffers (g_dc);
	g_t += 0.016;
}

static LRESULT CALLBACK
WndProc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_PAINT:
		//NOTE: render() does the drawing; just validate to avoid the
		//NOTE: default "invalid update rect" flood.
		ValidateRect (hwnd, NULL);
		return 0;
	case WM_SIZE:
		if (g_rc)
			wglMakeCurrent (g_dc, g_rc), render ();
		return 0;
	case WM_DESTROY:
		PostQuitMessage (0);
		return 0;
	}
	return DefWindowProcW (hwnd, msg, wp, lp);
}

int
main (int argc, char **argv)
{
	WNDCLASSW wc;
	PIXELFORMATDESCRIPTOR pfd;
	int pf;
	RECT rc;
	MSG msg;
	const char *renderer, *vendor, *version;

	ZeroMemory (&wc, sizeof wc);
	wc.lpfnWndProc = WndProc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.lpszClassName = L"GfxProbe";
	wc.hCursor = LoadCursorW (NULL, MAKEINTRESOURCEW (32512));	//NOTE: IDC_ARROW
	wc.style = CS_HREDRAW | CS_VREDRAW;
	RegisterClassW (&wc);

	SetRect (&rc, 0, 0, CW, CH);
	AdjustWindowRect (&rc, WS_OVERLAPPEDWINDOW, FALSE);
	HWND hwnd = CreateWindowExW (0, wc.lpszClassName, L"gfx - opengl",
		WS_OVERLAPPEDWINDOW, CW, CW, rc.right - rc.left,
		rc.bottom - rc.top, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd) {
		fprintf (stderr, "wintest: gl: CreateWindow: %lu\n",
			(unsigned long) GetLastError ());
		return 1;
	}
	g_hwnd = hwnd;
	g_dc = GetDC (hwnd);
	ZeroMemory (&pfd, sizeof pfd);
	pfd.nSize = sizeof pfd;
	pfd.nVersion = 1;
	pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL
		| PFD_DOUBLEBUFFER;
	pfd.iPixelType = PFD_TYPE_RGBA;
	pfd.cColorBits = 32;
	pfd.cDepthBits = 24;
	pfd.iLayerType = PFD_MAIN_PLANE;
	pf = ChoosePixelFormat (g_dc, &pfd);
	if (!pf) {
		fprintf (stderr, "wintest: gl: ChoosePixelFormat: %lu\n",
			(unsigned long) GetLastError ());
		return 1;
	}
	SetPixelFormat (g_dc, pf, &pfd);
	g_rc = wglCreateContext (g_dc);
	if (!g_rc || !wglMakeCurrent (g_dc, g_rc)) {
		fprintf (stderr, "wintest: gl: wglCreateContext: %lu\n",
			(unsigned long) GetLastError ());
		return 1;
	}

	renderer = (const char *) glGetString (GL_RENDERER);
	vendor = (const char *) glGetString (GL_VENDOR);
	version = (const char *) glGetString (GL_VERSION);
	printf ("wintest: gl: %s | %s | %s\n", vendor ? vendor : "?",
		renderer ? renderer : "?", version ? version : "?");

	ShowWindow (hwnd, SW_SHOW);
	UpdateWindow (hwnd);

	while (1) {
		while (PeekMessageW (&msg, NULL, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT)
				goto done;
			TranslateMessage (&msg);
			DispatchMessageW (&msg);
		}
		render ();
		Sleep (16);
	}
done:
	wglMakeCurrent (NULL, NULL);
	if (g_rc)
		wglDeleteContext (g_rc);
	ReleaseDC (hwnd, g_dc);
	(void) argc;
	(void) argv;
	return 0;
}
