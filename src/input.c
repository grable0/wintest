// wintest input synthesis: the agent desktop is a hidden desktop, and a
// hidden desktop is not the session's input desktop, so SendInput fails
// closed there with ERROR_ACCESS_DENIED (win32k only injects into the input
// desktop; confirmed by an MS engineer in 2003 and still true on Win11).
// Switching the agent desktop to the input desktop would hijack the user's
// screen, which wintest must never do.
//
// So input is synthesized by posting window messages on the agent desktop:
// WM_CHAR/WM_KEYDOWN/WM_KEYUP for the keyboard, WM_MOUSE* for the pointer.
// Same-desktop messaging needs no foreground window and never reaches the
// user's desktop.
//
// LIMITATION: apps that read raw input (GetAsyncKeyState, DirectInput,
// games) or system-wide hotkeys do not see message-synthesized input.
// Standard controls (edits, combos, buttons, lists, dialogs) work.
//
// Coordinates arrive in screenshot-pixel space: (0,0) is the top-left of the
// window's delivered image (its DWM frame bounds, downscaled by the session
// scale). They are converted to real screen pixels here through the same frame
// rect the capture grabs, so a click at an image point lands on whatever is
// drawn at that pixel — title bar, borders and client area alike.

#include "wintest.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define countof(a) (sizeof(a) / sizeof *(a))


//
//	key name table
//

struct wintest_keyent {
	const char* name;
	WORD vk;
};

static const struct wintest_keyent wintest_keys[] = {
	{ "ctrl",	  VK_CONTROL },	{ "control", VK_CONTROL },
	{ "alt",	  VK_MENU },		{ "menu", VK_MENU },
	{ "shift",	  VK_SHIFT },
	{ "win",	  VK_LWIN },		{ "meta", VK_LWIN },	{ "super", VK_LWIN },
	{ "enter",	  VK_RETURN },	{ "return", VK_RETURN },
	{ "esc",	  VK_ESCAPE },	{ "escape", VK_ESCAPE },
	{ "tab",	  VK_TAB },
	{ "space",	  VK_SPACE },
	{ "backspace", VK_BACK },	{ "bs", VK_BACK },
	{ "delete",	  VK_DELETE },	{ "del", VK_DELETE },
	{ "insert",	  VK_INSERT },	{ "ins", VK_INSERT },
	{ "home",	  VK_HOME },
	{ "end",	  VK_END },
	{ "pgup",	  VK_PRIOR },	{ "pageup", VK_PRIOR },
	{ "pgdn",	  VK_NEXT },		{ "pagedown", VK_NEXT },
	{ "left",	  VK_LEFT },
	{ "right",	  VK_RIGHT },
	{ "up",	  VK_UP },
	{ "down",	  VK_DOWN },
	{ "f1",	  VK_F1 },		{ "f2", VK_F2 },		{ "f3", VK_F3 },
	{ "f4",	  VK_F4 },		{ "f5", VK_F5 },		{ "f6", VK_F6 },
	{ "f7",	  VK_F7 },		{ "f8", VK_F8 },		{ "f9", VK_F9 },
	{ "f10",	  VK_F10 },		{ "f11", VK_F11 },	{ "f12", VK_F12 },
	{ "f13",	  VK_F13 },		{ "f14", VK_F14 },	{ "f15", VK_F15 },
	{ "f16",	  VK_F16 },		{ "f17", VK_F17 },	{ "f18", VK_F18 },
	{ "f19",	  VK_F19 },		{ "f20", VK_F20 },	{ "f21", VK_F21 },
	{ "f22",	  VK_F22 },		{ "f23", VK_F23 },	{ "f24", VK_F24 },
};


WORD
wintest_key_lookup (const char* name, bool* unicode)
{
	if (unicode) *unicode = false;
	if (!name || !*name) return 0;
	// Single letters and digits go through WM_CHAR so layout and shift state
	// cannot corrupt them.
	if (!name[1]) {
		char c = (char) tolower ((unsigned char) name[0]);
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			if (unicode) *unicode = true;
			return (WORD) c;
		}
		return 0;
	}
	for (size_t i = 0; i < countof (wintest_keys); i++)
		if (strcmp (wintest_keys[i].name, name) == 0)
			return wintest_keys[i].vk;
	return 0;
}


//
//	injection helpers (message-based; see the file header)
//

static int
wintest_post (HWND target, UINT msg, WPARAM w, LPARAM l, const char* what)
{
	if (!PostMessage (target, msg, w, l)) {
		//NOTE: input can destroy its own target: Enter on a dialog's default
		//NOTE: button, a click on Close. The messages already delivered had
		//NOTE: their effect, so a vanished target is success, not failure —
		//NOTE: reporting failure would make callers retry and double-fire.
		//NOTE: The job validated the window before its first post; only a
		//NOTE: vanishing race reaches here with nothing delivered, and for
		//NOTE: that sliver a false "delivered" beats a false "failed".
		if (!IsWindow (target))
			return 0;
		fprintf (stderr, "wintest: PostMessage(%s, 0x%04x) failed (err %lu)\n",
			 what, msg, (unsigned long) GetLastError ());
		return -1;
	}
	return 0;
}

// The window's frame rect: the exact bounds capture.c grabs as an image (DWM
// extended frame bounds, GetWindowRect fallback). Image point (0,0) is the
// frame's top-left, so input must map through the same rect or clicks land
// offset by the title bar and borders.
static bool
wintest_frame_rect (HWND hwnd, RECT* out)
{
	if (DwmGetWindowAttribute (hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, out, sizeof *out))
		return GetWindowRect (hwnd, out) != FALSE;
	return true;
}

// Screenshot-pixel-space point of `hwnd` (image space: 0,0 = top-left of the
// delivered PNG) to real screen pixels.
static bool
wintest_image_to_screen (HWND hwnd, int x, int y, POINT* out)
{
	RECT rc;
	if (!wintest_frame_rect (hwnd, &rc)) return false;
	out->x = rc.left + wintest_real_coord (x);
	out->y = rc.top + wintest_real_coord (y);
	return true;
}


// The window keyboard messages should go to: the focused control in the
// target's thread when there is one, else the child the agent last operated
// on in this window, else the first editable-looking child, else the window
// itself. On a desktop where nothing was ever activated no control may hold
// focus; the agent's own clicks then say which control it meant.
struct wintest_focusent {
	HWND top;
	HWND child;
};

#define WINTEST_FOCUS_SLOTS 16
static struct wintest_focusent wintest_focus_table[WINTEST_FOCUS_SLOTS];
static size_t wintest_focus_n;

static void
wintest_note_interaction (HWND top, HWND child)
{
	//NOTE: only children of the operated window are meaningful key targets.
	if (!child || child == top || !IsWindow (child)) return;
	for (size_t i = 0; i < wintest_focus_n; i++) {
		if (wintest_focus_table[i].top == top) {
			wintest_focus_table[i].child = child;
			return;
		}
	}
	if (wintest_focus_n < WINTEST_FOCUS_SLOTS) {
		wintest_focus_table[wintest_focus_n].top = top;
		wintest_focus_table[wintest_focus_n].child = child;
		wintest_focus_n++;
	}
}

static HWND
wintest_focus_lookup (HWND top)
{
	for (size_t i = 0; i < wintest_focus_n; i++)
		if (wintest_focus_table[i].top == top)
			return wintest_focus_table[i].child;
	return NULL;
}

static bool
wintest_is_descendant (HWND child, HWND top)
{
	HWND p;
	while ((p = GetParent (child)) != NULL)
		if (p == top) return true;
	return false;
}

static BOOL CALLBACK
wintest_find_edit_cb (HWND h, LPARAM arg)
{
	HWND* out = (HWND*) arg;
	wchar_t cls[64];
	cls[0] = 0;
	GetClassNameW (h, cls, (int) (countof (cls) - 1));
	if (!wcscmp (cls, L"Edit") || !wcscmp (cls, L"ComboBox")
	    || !wcscmp (cls, L"RichEdit20W") || !wcscmp (cls, L"RICHEDIT50W")
	    || !wcscmp (cls, L"DirectTextboxNotifyW")) {
		*out = h;
		return FALSE;	// stop: first match wins
	}
	return TRUE;
}

static HWND
wintest_key_target (HWND hwnd)
{
	GUITHREADINFO gi;
	DWORD tid = GetWindowThreadProcessId (hwnd, NULL);
	memset (&gi, 0, sizeof gi);
	gi.cbSize = sizeof gi;
	if (tid && GetGUIThreadInfo (tid, &gi)
	    && gi.hwndFocus && gi.hwndFocus != hwnd && IsWindow (gi.hwndFocus))
		return gi.hwndFocus;

	//NOTE: no focused child reported: the child the agent last operated on,
	//NOTE: if it is still a descendant of this window (handles get reused).
	HWND last = wintest_focus_lookup (hwnd);
	if (last && IsWindow (last) && wintest_is_descendant (last, hwnd))
		return last;

	HWND edit = NULL;
	EnumChildWindows (hwnd, wintest_find_edit_cb, (LPARAM) &edit);
	return edit ? edit : hwnd;
}


// lParam for WM_KEYDOWN/WM_KEYUP: repeat count, scan code, the extended bit
// for the right-side and navigation keys, and the transition bits on up.
static LONG
wintest_key_lparam (WORD vk, bool up)
{
	LONG scan = (LONG) MapVirtualKey (vk, MAPVK_VK_TO_VSC);
	LONG lp = 1 | (scan << 16);
	switch (vk) {
	case VK_RCONTROL: case VK_RMENU:
	case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
	case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
	case VK_INSERT: case VK_DELETE: case VK_NUMLOCK: case VK_DIVIDE:
	case VK_LWIN: case VK_RWIN: case VK_APPS:
		lp |= 0x01000000;
		break;
	default:
		break;
	}
	if (up) lp |= (LONG) 0xC0000000;	//NOTE: key-up transition state bits.
	return lp;
}

static int
wintest_post_char (HWND target, wchar_t ch)
{
	return wintest_post (target, WM_CHAR, (WPARAM) ch, 1, "WM_CHAR");
}

static int
wintest_post_key (HWND target, WORD vk, bool down)
{
	return wintest_post (target, down ? WM_KEYDOWN : WM_KEYUP,
			     (WPARAM) vk, wintest_key_lparam (vk, !down),
			     down ? "WM_KEYDOWN" : "WM_KEYUP");
}


//
//	mouse
//

struct wintest_mouseent {
	const char* name;
	UINT down_msg;
	UINT up_msg;
	WPARAM mk;
};

static const struct wintest_mouseent wintest_mice[] = {
	{ "left",	  WM_LBUTTONDOWN, WM_LBUTTONUP, MK_LBUTTON },
	{ "right",	  WM_RBUTTONDOWN, WM_RBUTTONUP, MK_RBUTTON },
	{ "middle",	  WM_MBUTTONDOWN, WM_MBUTTONUP, MK_MBUTTON },
};

static const struct wintest_mouseent*
wintest_mouse_lookup (const char* button)
{
	if (!button || !*button || strcmp (button, "left") == 0) return &wintest_mice[0];
	for (size_t i = 1; i < countof (wintest_mice); i++)
		if (strcmp (wintest_mice[i].name, button) == 0)
			return &wintest_mice[i];
	return NULL;
}

// The child under a screen point, with the point converted to that child's
// client space; the top-level window itself when no child covers the point.
static HWND
wintest_child_at (HWND hwnd, POINT screen, POINT* client)
{
	POINT p = screen;
	ScreenToClient (hwnd, &p);
	HWND child = ChildWindowFromPointEx (hwnd, p,
					     CWP_SKIPINVISIBLE | CWP_SKIPDISABLED
					     | CWP_SKIPTRANSPARENT);
	if (!child || child == hwnd || !IsWindow (child)) {
		*client = p;
		return hwnd;
	}
	POINT c = screen;
	ScreenToClient (child, &c);
	*client = c;
	return child;
}

// Exported for the hit_test tool: the same mapping a click would go through,
// so the report says where a click at this image point would actually land.
HWND
wintest_hit_test (HWND hwnd, int x, int y, POINT* client_out, RECT* frame_out)
{
	RECT frame;
	if (!wintest_frame_rect (hwnd, &frame)) return NULL;
	if (frame_out) *frame_out = frame;
	POINT screen = { frame.left + wintest_real_coord (x), frame.top + wintest_real_coord (y) };
	POINT client;
	HWND r = wintest_child_at (hwnd, screen, &client);
	if (client_out) *client_out = client;
	return r;
}

//NOTE: where the wheel message lands; the agent desktop has no cursor of its
//NOTE: own, so remember the last point the agent touched in this window.
static POINT wintest_last_client = { 0, 0 };
static HWND wintest_last_hwnd;

static void
wintest_note_point (HWND hwnd, POINT client)
{
	wintest_last_hwnd = hwnd;
	wintest_last_client = client;
}


int
wintest_input_move (HWND hwnd, int x, int y)
{
	POINT screen;
	if (!wintest_image_to_screen (hwnd, x, y, &screen)) return -1;
	POINT client;
	HWND t = wintest_child_at (hwnd, screen, &client);
	wintest_note_point (hwnd, client);
	return wintest_post (t, WM_MOUSEMOVE, 0,
			     MAKELPARAM (client.x, client.y), "WM_MOUSEMOVE");
}


int
wintest_input_click (HWND hwnd, int x, int y, const char* button, int clicks)
{
	const struct wintest_mouseent* m = wintest_mouse_lookup (button);
	if (!m) return -1;
	if (clicks < 1) clicks = 1;
	if (clicks > 4) clicks = 4;

	POINT screen;
	if (!wintest_image_to_screen (hwnd, x, y, &screen)) return -1;
	POINT client;
	HWND t = wintest_child_at (hwnd, screen, &client);
	wintest_note_point (hwnd, client);
	//NOTE: a click says which control the agent meant: remember it so the
	//NOTE: keys that follow go there even when the app reports no focus.
	wintest_note_interaction (hwnd, t);
	LPARAM lp = MAKELPARAM (client.x, client.y);

	for (int i = 0; i < clicks; i++) {
		int rc = wintest_post (t, WM_MOUSEMOVE, 0, lp, "WM_MOUSEMOVE");
		if (rc) return rc;
		if ((rc = wintest_post (t, m->down_msg, m->mk, lp, "mouse down"))) return rc;
		Sleep (30);
		if ((rc = wintest_post (t, m->up_msg, 0, lp, "mouse up"))) return rc;
		if (i + 1 < clicks) Sleep (40);
	}
	//NOTE: a right click also asks for the context menu; apps that draw one
	//NOTE: themselves ignore WM_CONTEXTMENU, the rest get it for free.
	if (m->mk == MK_RBUTTON)
		wintest_post (t, WM_CONTEXTMENU, 0,
			      MAKELPARAM (screen.x, screen.y), "WM_CONTEXTMENU");
	return 0;
}


struct wintest_drag_args {
	HWND hwnd;
	POINT from_screen;
	POINT to_screen;
	const struct wintest_mouseent* m;
	int duration_ms;
};

static int
wintest_drag_act (void* arg)
{
	struct wintest_drag_args* a = (struct wintest_drag_args*) arg;
	POINT from_client;
	HWND src = wintest_child_at (a->hwnd, a->from_screen, &from_client);
	LPARAM flp = MAKELPARAM (from_client.x, from_client.y);

	int rc = wintest_post (src, WM_MOUSEMOVE, 0, flp, "WM_MOUSEMOVE");
	if (rc) return rc;
	if ((rc = wintest_post (src, a->m->down_msg, a->m->mk, flp, "mouse down")))
		return rc;
	Sleep (30);

	//NOTE: capture semantics: once pressed, the gesture belongs to the child
	//NOTE: that took the press, exactly like SetCapture in a real drag. Every
	//NOTE: move and the release go to that child, in its client space, even
	//NOTE: when the path passes over other children or leaves the window: a
	//NOTE: control that grabbed the thumb then always sees the release, at
	//NOTE: the release point.
	int steps = a->duration_ms / 16;
	if (steps < 4) steps = 4;
	if (steps > 64) steps = 64;
	for (int i = 1; i <= steps && !rc; i++) {
		POINT screen;
		screen.x = a->from_screen.x + (a->to_screen.x - a->from_screen.x) * i / steps;
		screen.y = a->from_screen.y + (a->to_screen.y - a->from_screen.y) * i / steps;
		ScreenToClient (src, &screen);
		rc = wintest_post (src, WM_MOUSEMOVE, a->m->mk,
				   MAKELPARAM (screen.x, screen.y), "WM_MOUSEMOVE");
		Sleep (16);
	}
	if (rc) return rc;
	Sleep (30);

	POINT end = a->to_screen;
	ScreenToClient (src, &end);
	rc = wintest_post (src, a->m->up_msg, 0,
			   MAKELPARAM (end.x, end.y), "mouse up");
	if (a->m->mk == MK_RBUTTON && !rc)
		rc = wintest_post (src, WM_CONTEXTMENU, 0,
				   MAKELPARAM (a->to_screen.x, a->to_screen.y),
				   "WM_CONTEXTMENU");
	return rc;
}

int
wintest_input_drag (HWND hwnd, int x1, int y1, int x2, int y2, const char* button,
		    int duration_ms)
{
	const struct wintest_mouseent* m = wintest_mouse_lookup (button);
	if (!m) return -1;
	if (duration_ms < 32) duration_ms = 32;
	if (duration_ms > 5000) duration_ms = 5000;
	struct wintest_drag_args a = { hwnd, { 0 }, { 0 }, m, duration_ms };
	if (!wintest_image_to_screen (hwnd, x1, y1, &a.from_screen)) return -1;
	if (!wintest_image_to_screen (hwnd, x2, y2, &a.to_screen)) return -1;

	POINT from_client;
	HWND src = wintest_child_at (hwnd, a.from_screen, &from_client);
	wintest_note_point (hwnd, from_client);
	//NOTE: the press point's child is what the agent grabbed: remember it for
	//NOTE: the keys that may follow (see wintest_note_interaction).
	wintest_note_interaction (hwnd, src);
	return wintest_drag_act (&a);
}


int
wintest_input_scroll (HWND hwnd, int delta)
{
	if (!delta) return 0;
	// The wheel lands on the named window, at the last point the agent
	// touched there (or the origin) — the agent desktop has no cursor.
	POINT pt = { 0, 0 };
	if (wintest_last_hwnd == hwnd) pt = wintest_last_client;
	DWORD data = (DWORD) ((INT) delta * WHEEL_DELTA);
	return wintest_post (hwnd, WM_MOUSEWHEEL,
			     (WPARAM) (data << 16),
			     MAKELPARAM (pt.x, pt.y), "WM_MOUSEWHEEL");
}


int
wintest_input_type_text (HWND hwnd, const char* text)
{
	if (!text || !*text) return 0;
	wchar_t wbuf[4096];
	int wn = MultiByteToWideChar (CP_UTF8, 0, text, -1, wbuf,
				      (int) sizeof wbuf / sizeof *wbuf - 1);
	if (wn <= 0) return -1;
	HWND target = wintest_key_target (hwnd);
	for (int i = 0; i < wn; i++) {
		int rc = wintest_post_char (target, wbuf[i]);
		if (rc) return rc;
		Sleep (5);	//NOTE: let text controls interleave naturally.
	}
	return 0;
}


struct wintest_keys_args { WORD vk[32]; bool unicode[32]; size_t n; };

static int
wintest_keys_act (HWND target, const struct wintest_keys_args* a)
{
	int rc = 0;
	for (size_t i = 0; i < a->n && !rc; i++) {		// press in order
		if (a->unicode[i])
			rc = wintest_post_char (target, (wchar_t) a->vk[i]);
		else
			rc = wintest_post_key (target, a->vk[i], true);
	}
	Sleep (20);
	for (ssize_t i = (ssize_t) a->n - 1; i >= 0 && !rc; i--) {	// release in reverse
		if (!a->unicode[i])
			rc = wintest_post_key (target, a->vk[i], false);
	}
	return rc;
}

int
wintest_input_press_keys (HWND hwnd, const char* const* keys, size_t nkeys)
{
	if (!keys || !nkeys) return -1;
	if (nkeys > 32) nkeys = 32;
	struct wintest_keys_args a = { { 0 }, { false }, 0 };
	for (size_t i = 0; i < nkeys; i++) {
		bool unicode = false;
		WORD vk = wintest_key_lookup (keys[i], &unicode);
		if (!vk) return -1;
		a.vk[a.n] = vk;
		a.unicode[a.n] = unicode;
		a.n++;
	}
	return wintest_keys_act (wintest_key_target (hwnd), &a);
}
