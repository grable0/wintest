// sdlinput.c — SDL2 input probe: a window whose drawing is driven by keyboard
// and mouse input, and which logs every message it receives, so an outside
// driver can tell "the message never arrived" from "SDL dropped it" from
// "the app ignored it".
//
// What it draws (all deterministic, no RNG, so a driver can predict the result
// of a known input sequence):
//   - a red marker moved by arrow/WASD key edges (a fixed impulse per edge,
//     since wintest has no key-hold primitive — see smoke/pad.c);
//   - a yellow dot at every click point;
//   - a status line "KEYS n CLICKS n CHARS n WHEEL n" in a 5x7 bitmap font.
//
// Every raw Win32 message (through a subclass chained onto SDL's own window
// proc) and every SDL event goes to --log=PATH and to stdout.
// Title: "gfx - sdl input". Class: SDL_app (SDL window).
//NOTE: needs SDL2 from $(PNGROOT) (~/usr); SDL2.dll must sit next to the exe.
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <SDL2/SDL_syswm.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MARKER 24				// red marker side, px
#define DOT_R 6				// click dot radius, px
#define NDOTS 32				// how many click dots are kept
#define IMPULSE 16				// px per keydown edge
#define WIN_W 640
#define WIN_H 480

static FILE* g_log;
static WNDPROC g_sdl_proc;			//NOTE: SDL's own window proc
static SDL_Renderer* g_ren;

struct click { int x, y; };
static struct click g_dots[NDOTS];
static int g_ndots;

static int g_keys;				// keydown edges seen
static int g_chars;				// characters typed
static int g_wheel;				// wheel notches

static void
sdl_logf (const char* fmt, ...) __attribute__ ((format (printf, 1, 2)));

//NOTE: not named logf: that is math.h's float logf(float).
static void
sdl_logf (const char* fmt, ...)
{
	va_list ap;
	fprintf (stdout, "wintest: sdlinput: ");
	va_start (ap, fmt);
	vfprintf (stdout, fmt, ap);
	va_end (ap);
	fputc ('\n', stdout);
	if (g_log) {
		fputs ("sdl: ", g_log);
		va_start (ap, fmt);
		vfprintf (g_log, fmt, ap);
		va_end (ap);
		fputc ('\n', g_log);
		fflush (g_log);
	}
	fflush (stdout);
}

#define logf sdl_logf

//NOTE: the raw-message log: what the window proc was handed, before SDL sees
//NOTE it. This is the half that separates a broken input path from an app that
//NOTE ignores its input.
static void
rawlog (UINT msg, WPARAM w, LPARAM l)
{
	const char* name = NULL;
	switch (msg) {
	case WM_KEYDOWN: name = "WM_KEYDOWN"; break;
	case WM_KEYUP: name = "WM_KEYUP"; break;
	case WM_SYSKEYDOWN: name = "WM_SYSKEYDOWN"; break;
	case WM_SYSKEYUP: name = "WM_SYSKEYUP"; break;
	case WM_CHAR: name = "WM_CHAR"; break;
	case WM_SYSCHAR: name = "WM_SYSCHAR"; break;
	case WM_MOUSEMOVE: name = "WM_MOUSEMOVE"; break;
	case WM_LBUTTONDOWN: name = "WM_LBUTTONDOWN"; break;
	case WM_LBUTTONUP: name = "WM_LBUTTONUP"; break;
	case WM_RBUTTONDOWN: name = "WM_RBUTTONDOWN"; break;
	case WM_RBUTTONUP: name = "WM_RBUTTONUP"; break;
	case WM_MBUTTONDOWN: name = "WM_MBUTTONDOWN"; break;
	case WM_MBUTTONUP: name = "WM_MBUTTONUP"; break;
	case WM_MOUSEWHEEL: name = "WM_MOUSEWHEEL"; break;
	case WM_CONTEXTMENU: name = "WM_CONTEXTMENU"; break;
	case WM_SETFOCUS: name = "WM_SETFOCUS"; break;
	case WM_KILLFOCUS: name = "WM_KILLFOCUS"; break;
	case WM_ACTIVATE: name = "WM_ACTIVATE"; break;
	case WM_INPUT: name = "WM_INPUT"; break;
	case WM_NCLBUTTONDOWN: name = "WM_NCLBUTTONDOWN"; break;
	case WM_NCRBUTTONDOWN: name = "WM_NCRBUTTONDOWN"; break;
	case WM_CLOSE: name = "WM_CLOSE"; break;
	case WM_DESTROY: name = "WM_DESTROY"; break;
	default: return;			//NOTE: the chatter (paint, cursor, pos) is noise.
	}
	if (g_log) {
		fprintf (g_log, "win32: %s w=0x%llx l=0x%08llx\n", name,
			 (unsigned long long) w, (unsigned long long) l);
		fflush (g_log);
	}
	//NOTE: echoed too, so a run without --log= still shows what arrived.
	printf ("wintest: sdlinput: win32 %s w=0x%llx l=0x%08llx\n", name,
		(unsigned long long) w, (unsigned long long) l);
	fflush (stdout);
}

static LRESULT CALLBACK
proc (HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
	rawlog (msg, w, l);
	//NOTE: hand it to SDL's window proc, which is the one we replaced: without
	//NOTE this the probe would log messages and never act on them.
	if (g_sdl_proc)
		return CallWindowProcW (g_sdl_proc, hwnd, msg, w, l);
	return DefWindowProcW (hwnd, msg, w, l);
}

//
//	font: 5x7 bitmaps for exactly the glyphs the status line needs
//	(the same trick smoke/pad.c uses, so the probe needs no TTF).
//
enum { F_K, F_E, F_Y, F_S, F_C, F_L, F_I, F_H, F_N, F_W, F_0, F_1, F_2, F_3,
	F_4, F_5, F_6, F_7, F_8, F_9, F_SL };
static const uint8_t glyphs[21][7] = {
	{ 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 },	// K
	{ 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F },	// E
	{ 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 },	// Y
	{ 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E },	// S
	{ 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E },	// C
	{ 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F },	// L
	{ 0x04, 0x00, 0x04, 0x04, 0x04, 0x04, 0x04 },	// I
	{ 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },	// H
	{ 0x11, 0x19, 0x15, 0x15, 0x13, 0x11, 0x11 },	// N
	{ 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 },	// W
	{ 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E },	// 0
	{ 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E },	// 1
	{ 0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F },	// 2
	{ 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E },	// 3
	{ 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 },	// 4
	{ 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E },	// 5
	{ 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E },	// 6
	{ 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },	// 7
	{ 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E },	// 8
	{ 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C },	// 9
	{ 0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10 },	// /
};

static int
glyph_index (char c)
{
	switch (c) {
	case 'K': return F_K;
	case 'E': return F_E;
	case 'Y': return F_Y;
	case 'S': return F_S;
	case 'C': return F_C;
	case 'L': return F_L;
	case 'I': return F_I;
	case 'H': return F_H;
	case 'N': return F_N;
	case 'W': return F_W;
	case '0': return F_0;
	case '1': return F_1;
	case '2': return F_2;
	case '3': return F_3;
	case '4': return F_4;
	case '5': return F_5;
	case '6': return F_6;
	case '7': return F_7;
	case '8': return F_8;
	case '9': return F_9;
	case '/': return F_SL;
	}
	return -1;
}

static void
draw_text (const char* s, int x, int y)
{
	for (; *s; s++) {
		int gi = glyph_index (*s);
		if (*s != ' ' && gi >= 0) {
			for (int row = 0; row < 7; row++) {
				for (int col = 0; col < 5; col++) {
					if (glyphs[gi][row] & (0x10 >> col)) {
						SDL_Rect r = { x + col * 3,
								  y + row * 3, 3, 3 };
						SDL_SetRenderDrawColor (g_ren,
								      255, 255,
								      255, 255);
						SDL_RenderFillRect (g_ren, &r);
					}
				}
			}
		}
		x += 18;
	}
}

//NOTE: where the marker is, in client pixels (top-left of the square).
static double g_mx, g_my;

static void
draw (int cw, int ch)
{
	(void) cw; (void) ch;	//NOTE: the marker is clamped when it moves.
	SDL_SetRenderDrawColor (g_ren, 24, 24, 28, 255);
	SDL_RenderClear (g_ren);
	for (int i = 0; i < g_ndots; i++) {
		SDL_SetRenderDrawColor (g_ren, 255, 220, 0, 255);
		for (int dy = -DOT_R; dy <= DOT_R; dy++) {
			int hw = (int) round (sqrt ((double) DOT_R * DOT_R
						    - (double) dy * dy));
			SDL_RenderDrawLine (g_ren, g_dots[i].x - hw,
					    g_dots[i].y + dy,
					    g_dots[i].x + hw, g_dots[i].y + dy);
		}
	}
	SDL_SetRenderDrawColor (g_ren, 220, 30, 30, 255);
	SDL_RenderFillRect (g_ren, &(SDL_Rect) { (int) g_mx, (int) g_my,
						  MARKER, MARKER });
	char buf[64];
	snprintf (buf, sizeof buf, "KEYS %d CLICKS %d CHARS %d WHEEL %d",
		  g_keys, g_ndots, g_chars, g_wheel);
	draw_text (buf, 8, 8);
	SDL_RenderPresent (g_ren);
}

static void
add_dot (int x, int y)
{
	if (g_ndots < NDOTS) {
		g_dots[g_ndots].x = x;
		g_dots[g_ndots].y = y;
		g_ndots++;
		return;
	}
	//NOTE: full: the oldest dot goes, so a long run keeps the recent ones.
	for (int i = 1; i < NDOTS; i++)
		g_dots[i - 1] = g_dots[i];
	g_dots[NDOTS - 1].x = x;
	g_dots[NDOTS - 1].y = y;
}

static void
clamp_marker (int cw, int ch)
{
	if (g_mx < 0) g_mx = 0;
	if (g_my < 0) g_my = 0;
	if (g_mx > cw - MARKER) g_mx = cw - MARKER;
	if (g_my > ch - MARKER) g_my = ch - MARKER;
}

int
main (int argc, char** argv)
{
	const char* logpath = NULL;
	int w = WIN_W, h = WIN_H;
	for (int i = 1; i < argc; i++) {
		if (!strncmp (argv[i], "--log=", 6))
			logpath = argv[i] + 6;
		else if (!strncmp (argv[i], "--size=", 7)) {
			int sw = 0, sh = 0;
			if (sscanf (argv[i] + 7, "%dx%d", &sw, &sh) == 2
			    && sw > 64 && sh > 64) {
				w = sw;
				h = sh;
			}
		}
	}
	if (logpath) {
		g_log = fopen (logpath, "w");
		if (!g_log)
			fprintf (stderr, "wintest: sdlinput: cannot open %s (err %lu)\n",
				 logpath, (unsigned long) GetLastError ());
	}
	logf ("start, SDL %u.%u.%u pid=%lu", SDL_MAJOR_VERSION,
	      SDL_MINOR_VERSION, SDL_PATCHLEVEL,
	      (unsigned long) GetCurrentProcessId ());

	if (SDL_Init (SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
		logf ("SDL_Init FAILED: %s", SDL_GetError ());
		return 1;
	}
	SDL_Window* win = SDL_CreateWindow ("gfx - sdl input",
					    SDL_WINDOWPOS_CENTERED,
					    SDL_WINDOWPOS_CENTERED, w, h,
					    SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
	if (!win) {
		logf ("SDL_CreateWindow FAILED: %s", SDL_GetError ());
		return 1;
	}
	g_ren = SDL_CreateRenderer (win, -1, SDL_RENDERER_SOFTWARE);
	if (!g_ren)
		g_ren = SDL_CreateRenderer (win, -1, 0);
	if (!g_ren) {
		logf ("SDL_CreateRenderer FAILED: %s", SDL_GetError ());
		return 1;
	}
	{
		SDL_RendererInfo ri;
		SDL_GetRendererInfo (g_ren, &ri);
		logf ("renderer=%s", ri.name ? ri.name : "?");
	}
	//NOTE: subclass SDL's own window proc so the raw messages are logged on
	//NOTE their way in — and passed on, or the probe would see nothing.
	{
		SDL_SysWMinfo wm;
		SDL_VERSION (&wm.version);
		if (SDL_GetWindowWMInfo (win, &wm)) {
			HWND hwnd = wm.info.win.window;
			g_sdl_proc = (WNDPROC) GetWindowLongPtrW (hwnd,
								  GWLP_WNDPROC);
			SetWindowLongPtrW (hwnd, GWLP_WNDPROC,
					   (LONG_PTR) proc);
			wchar_t wcls[64];
			char cls[256] = { 0 };
			int ncls = GetClassNameW (hwnd, wcls,
						  (int) (sizeof wcls / sizeof wcls[0] - 1));
			WideCharToMultiByte (CP_UTF8, 0, wcls, ncls, cls,
					    (int) sizeof cls, NULL, NULL);
			logf ("hwnd=%p class=%s", (void*) hwnd, cls);
		} else {
			logf ("SDL_GetWindowWMInfo FAILED: %s", SDL_GetError ());
		}
	}
	g_mx = (w - MARKER) / 2.0;
	g_my = (h - MARKER) / 2.0;
	logf ("ready: %dx%d", w, h);

	int cw = w, ch = h;
	SDL_Event ev;
	while (1) {
		while (SDL_PollEvent (&ev)) {
			switch (ev.type) {
			case SDL_QUIT:
				goto done;
			case SDL_WINDOWEVENT:
				if (ev.window.event == SDL_WINDOWEVENT_CLOSE)
					goto done;
				if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED
				    || ev.window.event == SDL_WINDOWEVENT_RESIZED) {
					cw = ev.window.data1;
					ch = ev.window.data2;
					clamp_marker (cw, ch);
				}
				logf ("windowevent %d (%dx%d)",
				      (int) ev.window.event, cw, ch);
				break;
			case SDL_KEYDOWN:
				logf ("key down scancode=%d sym=0x%x repeat=%d",
				      (int) ev.key.keysym.scancode,
				      (unsigned) ev.key.keysym.sym,
				      (int) ev.key.repeat);
				//NOTE: an impulse per edge, like smoke/pad.c: wintest
				//NOTE posts a press and a release, so a held key never
				//NOTE lasts a frame. Auto-repeat edges do not move it.
				if (!ev.key.repeat) {
					double dx = 0, dy = 0;
					switch (ev.key.keysym.scancode) {
					case SDL_SCANCODE_LEFT:
					case SDL_SCANCODE_A: dx = -IMPULSE; break;
					case SDL_SCANCODE_RIGHT:
					case SDL_SCANCODE_D: dx = IMPULSE; break;
					case SDL_SCANCODE_UP:
					case SDL_SCANCODE_W: dy = -IMPULSE; break;
					case SDL_SCANCODE_DOWN:
					case SDL_SCANCODE_S: dy = IMPULSE; break;
					default: break;
					}
					if (dx || dy) {
						g_mx += dx;
						g_my += dy;
						clamp_marker (cw, ch);
						g_keys++;
					}
				}
				break;
			case SDL_KEYUP:
				logf ("key up scancode=%d",
				      (int) ev.key.keysym.scancode);
				break;
			case SDL_TEXTINPUT:
				g_chars += (int) strlen (ev.text.text);
				logf ("textinput \"%s\" (chars=%d)",
				      ev.text.text, g_chars);
				break;
			case SDL_MOUSEMOTION:
				logf ("mouse motion %d,%d", (int) ev.motion.x,
				      (int) ev.motion.y);
				break;
			case SDL_MOUSEBUTTONDOWN:
			case SDL_MOUSEBUTTONUP:
				logf ("mouse button %s %d,%d button=%d",
				      ev.type == SDL_MOUSEBUTTONDOWN ? "down"
								     : "up",
				      (int) ev.button.x, (int) ev.button.y,
				      (int) ev.button.button);
				if (ev.type == SDL_MOUSEBUTTONDOWN)
					add_dot ((int) ev.button.x,
						 (int) ev.button.y);
				break;
			case SDL_MOUSEWHEEL:
				g_wheel += ev.wheel.y;
				logf ("wheel %d (notches=%d)", (int) ev.wheel.y,
				      g_wheel);
				break;
			default:
				logf ("event %d", (int) ev.type);
				break;
			}
		}
		draw (cw, ch);
		SDL_Delay (16);
	}
done:
	logf ("quit: keys=%d clicks=%d chars=%d wheel=%d", g_keys, g_ndots,
	      g_chars, g_wheel);
	if (g_log)
		fclose (g_log);
	SDL_Quit ();
	return 0;
}
