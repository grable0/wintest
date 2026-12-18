// pad.c — a small SDL2 game used to verify wintest against a real app:
// steer a red square with the keyboard or a gamepad, collect six yellow
// balls, score in the upper-left corner.
//
// The layout is fully deterministic (fixed ball positions, no RNG) so an
// MCP client can plan a keyboard route: every keydown edge also applies a
// fixed 16 px impulse, since wintest has no key-hold primitive — a
// press-and-release still moves the square. Holding a key (SDL key state)
// moves continuously while it is down.
//
// Build: see the `pad` target in the Makefile (SDL2 + SDL2_ttf from ~/usr;
// SDL2.dll and SDL2_ttf.dll must sit next to the exe).

#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#define WIN_W 800
#define WIN_H 600
#define PLAYER 32			// red square side, px
#define BALL_R 10			// yellow ball radius, px
#define NBALLS 6
#define SPEED 240.0			// continuous movement, px/s
#define IMPULSE 16.0			// per keydown edge, px
#define FRAME_MS (1000 / 60)
#define DEADZONE 8000			// stick deadzone, raw /32767 units

#define TITLE_PLAY "pad - SDL2 gamepad test"
#define TITLE_WON "pad - WON"

static double
clampd (double v, double lo, double hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

// Fixed ball centers, chosen so a keyboard route is short and planable:
// a hexagon around the start position with ~120 px between neighbours.
static const int ball_xy[NBALLS][2] = {
	{ 400, 180 }, { 504, 240 }, { 504, 360 },
	{ 400, 420 }, { 296, 360 }, { 296, 240 },
};

//NOTE: fallback "font": 5x7 bitmaps for exactly the glyphs the score line
//NOTE: needs, drawn as 4x-scaled fill rects when TTF/arial is unavailable.
enum { FB_S, FB_C, FB_O, FB_R, FB_E, FB_SLASH, FB_0, FB_1, FB_2, FB_3, FB_4,
	FB_5, FB_6, FB_7, FB_8, FB_9, FB_N };
static const uint8_t fb_glyphs[FB_N][7] = {
	{ 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E },	// S
	{ 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E },	// C
	{ 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E },	// O
	{ 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 },	// R
	{ 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F },	// E
	{ 0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10 },	// /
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
};

struct game {
	SDL_Window *win;
	SDL_Renderer *ren;
	TTF_Font *font;
	double px, py;			// player top-left, px
	int taken[NBALLS];
	int score;
	Uint32 won_at;			// 0 until all balls are collected
	SDL_GameController *gc;
};

static int
fb_index (char c)
{
	switch (c) {
	case 'S': return FB_S;
	case 'C': return FB_C;
	case 'O': return FB_O;
	case 'R': return FB_R;
	case 'E': return FB_E;
	case '/': return FB_SLASH;
	case '0': return FB_0;
	case '1': return FB_1;
	case '2': return FB_2;
	case '3': return FB_3;
	case '4': return FB_4;
	case '5': return FB_5;
	case '6': return FB_6;
	case '7': return FB_7;
	case '8': return FB_8;
	case '9': return FB_9;
	}
	return -1;
}

//NOTE: draw the score line with the built-in bitmaps: 4x scale, 1 px gap.
static void
draw_score_fb (struct game *g, char *buf)
{
	int x = 8, y = 8;
	for (char *p = buf; *p; p++) {
		int gi = fb_index (*p);
		if (*p != ' ' && gi >= 0) {
			for (int row = 0; row < 7; row++) {
				for (int col = 0; col < 5; col++) {
					if (fb_glyphs[gi][row] & (0x10 >> col)) {
						SDL_Rect r = { x + col * 4, y + row * 4, 4, 4 };
						SDL_SetRenderDrawColor (g->ren, 255, 255, 255, 255);
						SDL_RenderFillRect (g->ren, &r);
					}
				}
			}
		}
		x += 24;
	}
}

static void
draw_score (struct game *g)
{
	char buf[32];
	snprintf (buf, sizeof buf, "SCORE %d/%d", g->score, NBALLS);
	if (g->font) {
		SDL_Color white = { 255, 255, 255, 255 };
		SDL_Surface *s = TTF_RenderText_Solid (g->font, buf, white);
		if (s) {
			SDL_Texture *t = SDL_CreateTextureFromSurface (g->ren, s);
			SDL_FreeSurface (s);
			if (t) {
				int w, h;
				SDL_QueryTexture (t, NULL, NULL, &w, &h);
				SDL_RenderCopy (g->ren, t, NULL, &(SDL_Rect) { 8, 8, w, h });
				SDL_DestroyTexture (t);
				return;
			}
		}
	}
	draw_score_fb (g, buf);
}

static void
fill_circle (struct game *g, int cx, int cy, int r, Uint8 rr, Uint8 gg,
	     Uint8 bb)
{
	SDL_SetRenderDrawColor (g->ren, rr, gg, bb, 255);
	for (int dy = -r; dy <= r; dy++) {
		int hw = (int) round (sqrt ((double) r * r - (double) dy * dy));
		SDL_RenderDrawLine (g->ren, cx - hw, cy + dy, cx + hw, cy + dy);
	}
}

//NOTE: ball collected when its center lies within BALL_R of the square.
static int
hits_ball (struct game *g, int i)
{
	double cx = clampd (ball_xy[i][0], g->px, g->px + PLAYER);
	double cy = clampd (ball_xy[i][1], g->py, g->py + PLAYER);
	double dx = ball_xy[i][0] - cx, dy = ball_xy[i][1] - cy;
	return dx * dx + dy * dy <= (double) BALL_R * BALL_R;
}

static void
open_controllers (struct game *g)
{
	if (g->gc)
		return;
	for (int i = 0; i < SDL_NumJoysticks (); i++) {
		if (SDL_IsGameController (i)) {
			g->gc = SDL_GameControllerOpen (i);
			if (g->gc)
				printf ("controller: %s\n",
					SDL_GameControllerName (g->gc));
			return;
		}
	}
}

int
main (int argc, char **argv)
{
	(void) argc; (void) argv;
	struct game g = { .px = (WIN_W - PLAYER) / 2.0,
			  .py = (WIN_H - PLAYER) / 2.0 };
	if (SDL_Init (SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER)
	    != 0) {
		fprintf (stderr, "SDL_Init: %s\n", SDL_GetError ());
		return 1;
	}
	g.win = SDL_CreateWindow (TITLE_PLAY, SDL_WINDOWPOS_CENTERED,
				  SDL_WINDOWPOS_CENTERED, WIN_W, WIN_H,
				  SDL_WINDOW_SHOWN);
	if (!g.win) {
		fprintf (stderr, "CreateWindow: %s\n", SDL_GetError ());
		return 1;
	}
	g.ren = SDL_CreateRenderer (g.win, -1, SDL_RENDERER_ACCELERATED);
	if (!g.ren)
		g.ren = SDL_CreateRenderer (g.win, -1, SDL_RENDERER_SOFTWARE);
	if (!g.ren) {
		fprintf (stderr, "CreateRenderer: %s\n", SDL_GetError ());
		return 1;
	}
	if (TTF_Init () == 0)
		g.font = TTF_OpenFont ("C:/Windows/Fonts/arial.ttf", 28);
	open_controllers (&g);
	{
		SDL_RendererInfo ri;
		SDL_GetRendererInfo (g.ren, &ri);
		printf ("ready: %dx%d renderer=%s font=%s controllers=%d\n",
			WIN_W, WIN_H, ri.name, g.font ? "arial" : "builtin",
			SDL_NumJoysticks ());
	}
	fflush (stdout);

	const Uint32 start = SDL_GetTicks ();
	Uint32 next = start;
	int running = 1;
	while (running) {
		// -- events ------------------------------------------------------
		SDL_Event ev;
		while (SDL_PollEvent (&ev)) {
			switch (ev.type) {
			case SDL_QUIT:
				running = 0;
				break;
			case SDL_WINDOWEVENT:
				if (ev.window.event == SDL_WINDOWEVENT_CLOSE)
					running = 0;
				break;
			case SDL_KEYDOWN:
				//NOTE: fixed impulse per edge; auto-repeat events
				//NOTE: (ev.key.repeat) are left to the key state.
				if (!ev.key.repeat && ev.key.keysym.scancode
				    != SDL_SCANCODE_UNKNOWN) {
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
					g.px = clampd (g.px + dx, 0,
						       WIN_W - PLAYER);
					g.py = clampd (g.py + dy, 0,
						       WIN_H - PLAYER);
				}
				break;
			case SDL_CONTROLLERDEVICEADDED:
				open_controllers (&g);
				break;
			default:
				break;
			}
		}

		// -- update ------------------------------------------------------
		double dt = 1.0 / 60.0;	// fixed step: throttled loop below
		double ax = 0, ay = 0;
		const Uint8 *ks = SDL_GetKeyboardState (NULL);
		if (ks[SDL_SCANCODE_RIGHT] || ks[SDL_SCANCODE_D]) ax += 1;
		if (ks[SDL_SCANCODE_LEFT] || ks[SDL_SCANCODE_A]) ax -= 1;
		if (ks[SDL_SCANCODE_DOWN] || ks[SDL_SCANCODE_S]) ay += 1;
		if (ks[SDL_SCANCODE_UP] || ks[SDL_SCANCODE_W]) ay -= 1;
		if (g.gc) {
			int lx = SDL_GameControllerGetAxis (g.gc,
							    SDL_CONTROLLER_AXIS_LEFTX);
			int ly = SDL_GameControllerGetAxis (g.gc,
							    SDL_CONTROLLER_AXIS_LEFTY);
			if (lx > DEADZONE || lx < -DEADZONE)
				ax += (double) lx / 32767.0;
			if (ly > DEADZONE || ly < -DEADZONE)
				ay += (double) ly / 32767.0;
			ax += SDL_GameControllerGetButton (g.gc,
							   SDL_CONTROLLER_BUTTON_DPAD_RIGHT)
			      - SDL_GameControllerGetButton (g.gc,
							     SDL_CONTROLLER_BUTTON_DPAD_LEFT);
			ay += SDL_GameControllerGetButton (g.gc,
							   SDL_CONTROLLER_BUTTON_DPAD_DOWN)
			      - SDL_GameControllerGetButton (g.gc,
							     SDL_CONTROLLER_BUTTON_DPAD_UP);
		}
		if (ax != 0 || ay != 0) {
			double m = sqrt (ax * ax + ay * ay);
			g.px = clampd (g.px + ax / m * SPEED * dt, 0,
				       WIN_W - PLAYER);
			g.py = clampd (g.py + ay / m * SPEED * dt, 0,
				       WIN_H - PLAYER);
		}
		for (int i = 0; i < NBALLS; i++) {
			if (!g.taken[i] && hits_ball (&g, i)) {
				g.taken[i] = 1;
				g.score++;
				printf ("SCORE %d/%d\n", g.score, NBALLS);
				fflush (stdout);
				if (g.score == NBALLS && !g.won_at) {
					g.won_at = SDL_GetTicks ();
					SDL_SetWindowTitle (g.win, TITLE_WON);
					printf ("WON\n");
					fflush (stdout);
				}
			}
		}

		// -- render ------------------------------------------------------
		Uint8 bg_r = 24, bg_g = 24, bg_b = 28;
		if (g.won_at && SDL_GetTicks () - g.won_at < 350) {
			bg_r = 0; bg_g = 200; bg_b = 0;	// flash once on win
		}
		SDL_SetRenderDrawColor (g.ren, bg_r, bg_g, bg_b, 255);
		SDL_RenderClear (g.ren);
		for (int i = 0; i < NBALLS; i++)
			if (!g.taken[i])
				fill_circle (&g, ball_xy[i][0], ball_xy[i][1],
					     BALL_R, 255, 220, 0);
		SDL_SetRenderDrawColor (g.ren, 220, 30, 30, 255);
		SDL_RenderFillRect (g.ren, &(SDL_Rect) { (int) g.px, (int) g.py,
							  PLAYER, PLAYER });
		draw_score (&g);
		SDL_RenderPresent (g.ren);

		// -- throttle to ~60 fps -----------------------------------------
		next += FRAME_MS;
		while (!SDL_TICKS_PASSED (SDL_GetTicks (), next))
			SDL_Delay (1);
	}

	SDL_Quit ();
	return 0;
}
