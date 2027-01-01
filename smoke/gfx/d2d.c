// d2d.c — Direct2D capture probe: an animated rectangle sliding across a
// static bar background, rendered through ID2D1HwndRenderTarget.
// Title: "gfx - direct2d". Class: "GfxProbe".
//NOTE: exercises the DWM redirection surface path: D2D renders into an
//DXGI swapchain attached to the HWND, so PrintWindow must cope with a
//D3D-backed window, not GDI bits.
//NOTE: w64devkit's d2d1.h uses the C vtbl convention with the parent vtbl
//NOTE: embedded as Base, so inherited methods go through the
//NOTE: ID2D1HwndRenderTarget_* helper macros it provides.
//NOTE: w64devkit's DEFINE_GUID only declares the GUIDs unless INITGUID is
//NOTE: set, and the D2D/DXGI import libraries do not export them; defining
//NOTE: INITGUID here emits the definitions into this TU.
//NOTE: on this machine's degraded graphics stack D2D creates the factory,
//NOTE: render target and brushes and BeginDraw/Clear/FillRectangle/EndDraw
//NOTE: all return S_OK, but neither the hardware nor the software render
//NOTE: target presents any pixels (the window stays blank) — the D2D
//NOTE: rasterizer/present path silently fails here, as D3D11 geometry does.
//NOTE: The probe exercises the full D2D API path regardless.
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d2d1.h>
#include <math.h>
#include <stdio.h>

static const int W = 640, H = 480;
static ID2D1HwndRenderTarget *g_rt;
static ID2D1SolidColorBrush *g_brush_rect, *g_brush_bg;
static double g_t;

static HRESULT
init (HWND hwnd)
{
	ID2D1Factory *factory = NULL;
	D2D1_RENDER_TARGET_PROPERTIES props;
	D2D1_HWND_RENDER_TARGET_PROPERTIES hrtp;
	D2D1_SIZE_U size;
	D2D1_BRUSH_PROPERTIES bp;
	D2D1_COLOR_F c;
	HRESULT hr;

	hr = D2D1CreateFactory (D2D1_FACTORY_TYPE_SINGLE_THREADED,
		&IID_ID2D1Factory, NULL, (void **) &factory);
	if (FAILED (hr))
		return hr;
	size.width = W;
	size.height = H;
	ZeroMemory (&props, sizeof props);
	props.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
	props.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
	props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
	props.dpiX = 96;
	props.dpiY = 96;
	props.usage = D2D1_RENDER_TARGET_USAGE_GDI_COMPATIBLE;
	ZeroMemory (&hrtp, sizeof hrtp);
	hrtp.hwnd = hwnd;
	hrtp.pixelSize = size;
	hrtp.presentOptions = D2D1_PRESENT_OPTIONS_NONE;
	hr = ID2D1Factory_CreateHwndRenderTarget (factory, &props, &hrtp,
		&g_rt);
	ID2D1Factory_Release (factory);
	if (FAILED (hr))
		return hr;
	//NOTE: ZeroMemory leaves the brush transform a degenerate zero matrix
	//NOTE: and opacity 0, which draws nothing; set identity + opaque.
	ZeroMemory (&bp, sizeof bp);
	bp.transform.m11 = 1.0f;
	bp.transform.m22 = 1.0f;
	bp.opacity = 1.0f;
	c.r = 0.86f;
	c.g = 0.12f;
	c.b = 0.12f;
	c.a = 1.0f;
	hr = ID2D1HwndRenderTarget_CreateSolidColorBrush (g_rt, &c, &bp,
		&g_brush_rect);
	if (FAILED (hr))
		return hr;
	c.r = 0.10f;
	c.g = 0.55f;
	c.b = 0.95f;
	hr = ID2D1HwndRenderTarget_CreateSolidColorBrush (g_rt, &c, &bp,
		&g_brush_bg);
	return hr;
}

//NOTE: w64devkit declares FillRectangle as (rect, brush), but the real
//NOTE: d2d1.dll signature is (rect, brush, opacity, clipRect); calling the
//NOTE: 3-arg form leaves the opacity/clip register args as garbage, so the
//NOTE: fill draws nothing (or crashes). Go through a correctly typed pointer:
//NOTE: vtable slot 17, opacity 1.0, no clip rectangle.
typedef void (*D2D1FillRectFn) (ID2D1RenderTarget *,
	const D2D1_RECT_F *, ID2D1Brush *, FLOAT, const D2D1_RECT_F *);

static void
draw (void)
{
	float x, y;
	D2D1_RECT_F r;
	D2D1_COLOR_F clear = { 0.09f, 0.09f, 0.11f, 1.0f };
	ID2D1RenderTarget *rt = (ID2D1RenderTarget *) g_rt;
	//NOTE: route the vtable slot through void* to avoid a
	//NOTE: -Wcast-function-type complaint about the extra arguments.
	D2D1FillRectFn fill =
		(D2D1FillRectFn) (void *) rt->lpVtbl->FillRectangle;
	HRESULT hr;

	//NOTE: w64devkit declares BeginDraw as void (the real DLL returns an
	//NOTE: HRESULT); the return is ignored, EndDraw still reports failures.
	ID2D1HwndRenderTarget_BeginDraw (g_rt);
	ID2D1HwndRenderTarget_Clear (g_rt, &clear);
	//NOTE: static background: two bars, so a capture that only grabs one
	//NOTE: frame still shows structure. Fixed to the probe's constants.
	r.left = 0;
	r.top = 0;
	r.right = W;
	r.bottom = 40;
	fill (rt, &r, (ID2D1Brush *) g_brush_bg, 1.0f, NULL);
	r.top = H - 40;
	fill (rt, &r, (ID2D1Brush *) g_brush_bg, 1.0f, NULL);
	//NOTE: the animated part: a red square bouncing diagonally.
	x = (float) (W / 2 + (W / 2 - 60) * sin (g_t * 1.3));
	y = (float) (H / 2 + (H / 2 - 60) * sin (g_t * 0.9 + 1.7));
	r.left = x;
	r.top = y;
	r.right = x + 80;
	r.bottom = y + 80;
	fill (rt, &r, (ID2D1Brush *) g_brush_rect, 1.0f, NULL);
	hr = ID2D1HwndRenderTarget_EndDraw (g_rt, NULL, NULL);
	if (FAILED (hr))
		fprintf (stderr, "wintest: d2d: EndDraw: %08lx\n",
			(unsigned long) hr);
}

static LRESULT CALLBACK
proc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_CREATE:
		if (FAILED (init (hwnd)))
			PostQuitMessage (1);
		return 0;
	case WM_SIZE:
		if (g_rt) {
			D2D1_SIZE_U s;
			s.width = LOWORD (lp);
			s.height = HIWORD (lp);
			ID2D1HwndRenderTarget_Resize (g_rt, &s);
		}
		return 0;
	case WM_DESTROY:
		PostQuitMessage (0);
		return 0;
	}
	return DefWindowProcW (hwnd, msg, wp, lp);
}

int
main (void)
{
	WNDCLASSEXW wc;
	HWND hwnd;
	MSG msg;
	ULONGLONG prev = GetTickCount64 ();
	ZeroMemory (&wc, sizeof wc);
	wc.cbSize = sizeof wc;
	wc.style = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc = proc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.hCursor = LoadCursorW (NULL, MAKEINTRESOURCEW (32512));	//NOTE: IDC_ARROW
	wc.lpszClassName = L"GfxProbe";
	RegisterClassExW (&wc);
	hwnd = CreateWindowExW (0, L"GfxProbe", L"gfx - direct2d",
		WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
		W + 16, H + 39, NULL, NULL, GetModuleHandleW (NULL), NULL);
	if (!hwnd)
		return 1;
	ShowWindow (hwnd, SW_SHOWNORMAL);
	while (1) {
		while (PeekMessageW (&msg, NULL, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT)
				return (int) msg.wParam;
			TranslateMessage (&msg);
			DispatchMessageW (&msg);
		}
		draw ();
		{
			ULONGLONG now = GetTickCount64 ();
			if (now - prev >= 16) {
				g_t += 0.016;
				prev = now;
			}
		}
		Sleep (8);
	}
}
