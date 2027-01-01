// d3d11.c — Direct3D 11 capture probe: a DXGI flip-model swapchain cleared
// to an animated hue every frame. No shaders and no geometry: on this
// machine's WARP (Microsoft Basic Render Driver) the rasterizer corrupts
// the render target on Draw and scissored clears paint nothing, so the
// probe exercises only the D3D11/DXGI clear+present path — which renders
// and captures cleanly under PrintWindow.
// Title: "gfx - direct3d11". Class: "GfxProbe".
//NOTE: INITGUID so the D3D11/DXGI IID definitions land in this TU (the
//NOTE: w64devkit import libraries do not export them).
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <math.h>

static const int W = 640, H = 480;
static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static IDXGISwapChain *g_sc;
static ID3D11RenderTargetView *g_rtv;
static double g_t;

static void
hsv (double h, double *r, double *g, double *b)
{
	//NOTE: h in [0,1); full saturation, full value; the classic ramp.
	int i = (int) (h * 6) % 6;
	double f = h * 6 - floor (h * 6);
	double q = 1 - f, t = f;
	switch (i) {
	case 0: *r = 1; *g = t; *b = 0; break;
	case 1: *r = q; *g = 1; *b = 0; break;
	case 2: *r = 0; *g = 1; *b = t; break;
	case 3: *r = 0; *g = q; *b = 1; break;
	case 4: *r = t; *g = 0; *b = 1; break;
	default: *r = 1; *g = 0; *b = q; break;
	}
}

static HRESULT
make_rtv (void)
{
	ID3D11Texture2D *bb = NULL;
	HRESULT hr = g_sc->lpVtbl->GetBuffer (g_sc, 0,
		&IID_ID3D11Texture2D, (void **) &bb);
	if (FAILED (hr))
		return hr;
	hr = g_dev->lpVtbl->CreateRenderTargetView (g_dev,
		(ID3D11Resource *) bb, NULL, &g_rtv);
	bb->lpVtbl->Release (bb);
	return hr;
}

static HRESULT
init (HWND hwnd)
{
	IDXGIFactory *factory = NULL;
	DXGI_SWAP_CHAIN_DESC scd;
	HRESULT hr;

	//NOTE: D3D11CreateDevice rejects a NULL feature-level list on this
	//machine's stack (E_INVALIDARG); pass an explicit one. The NULL
	//adapter + HARDWARE request lands on the Basic Render Driver (WARP)
	//fallback here — there is no usable GPU device on this machine.
	{
		const D3D_FEATURE_LEVEL fls[] = {
			D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1,
			D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
		hr = D3D11CreateDevice (NULL, D3D_DRIVER_TYPE_HARDWARE,
			NULL, 0, fls, 4, D3D11_SDK_VERSION, &g_dev, NULL,
			&g_ctx);
	}
	if (FAILED (hr))
		return hr;
	//NOTE: the device's IDXGIDevice::GetParent does NOT expose
	//IID_IDXGIFactory on this machine (E_NOINTERFACE), so get the
	//factory the direct way instead.
	hr = CreateDXGIFactory1 (&IID_IDXGIFactory, (void **)
		&factory);
	if (FAILED (hr))
		return hr;
	ZeroMemory (&scd, sizeof scd);
	scd.BufferDesc.Width = W;
	scd.BufferDesc.Height = H;
	scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	scd.BufferDesc.RefreshRate.Numerator = 60;
	scd.BufferDesc.RefreshRate.Denominator = 1;
	scd.BufferDesc.ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
	scd.BufferDesc.Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
	scd.SampleDesc.Count = 1;
	scd.SampleDesc.Quality = 0;
	scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scd.BufferCount = 2;
	scd.OutputWindow = hwnd;
	scd.Windowed = TRUE;
	scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	//NOTE: w64devkit's DXGI_SWAP_CHAIN_DESC predates the AlphaMode field;
	//NOTE: the default (ignore) is what we want anyway.
	scd.Flags = 0;
	hr = factory->lpVtbl->CreateSwapChain (factory,
		(IUnknown *) g_dev, &scd, &g_sc);
	factory->lpVtbl->Release (factory);
	if (FAILED (hr))
		return hr;
	return make_rtv ();
}

static void
resize (UINT w, UINT h)
{
	if (!g_sc || w == 0 || h == 0)
		return;
	g_rtv->lpVtbl->Release (g_rtv);
	g_rtv = NULL;
	if (SUCCEEDED (g_sc->lpVtbl->ResizeBuffers (g_sc, 0, w, h,
		DXGI_FORMAT_B8G8R8A8_UNORM, 0)))
		make_rtv ();
}

static void
draw (void)
{
	float bg[4];
	double r, g, b;
	D3D11_VIEWPORT vp;

	hsv (fmod (g_t * 0.15, 1.0), &r, &g, &b);
	bg[0] = (float) r;
	bg[1] = (float) g;
	bg[2] = (float) b;
	bg[3] = 1.0f;

	vp.TopLeftX = 0;
	vp.TopLeftY = 0;
	vp.Width = (float) W;
	vp.Height = (float) H;
	vp.MinDepth = 0;
	vp.MaxDepth = 1;
	g_ctx->lpVtbl->RSSetViewports (g_ctx, 1, &vp);
	g_ctx->lpVtbl->OMSetRenderTargets (g_ctx, 1, &g_rtv, NULL);
	g_ctx->lpVtbl->ClearRenderTargetView (g_ctx, g_rtv, bg);
	g_sc->lpVtbl->Present (g_sc, 1, 0);
	g_t += 0.016;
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
		resize (LOWORD (lp), HIWORD (lp));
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
	RECT rc;
	ZeroMemory (&wc, sizeof wc);
	wc.cbSize = sizeof wc;
	wc.style = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc = proc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.hCursor = LoadCursorW (NULL, MAKEINTRESOURCEW (32512));	//NOTE: IDC_ARROW
	wc.lpszClassName = L"GfxProbe";
	RegisterClassExW (&wc);
	SetRect (&rc, 0, 0, W, H);
	AdjustWindowRect (&rc, WS_OVERLAPPEDWINDOW, FALSE);
	hwnd = CreateWindowExW (0, L"GfxProbe", L"gfx - direct3d11",
		WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
		rc.right - rc.left, rc.bottom - rc.top,
		NULL, NULL, GetModuleHandleW (NULL), NULL);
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
		Sleep (16);
	}
}
