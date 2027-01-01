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
//
// A point outside the client area goes as the non-client messages it is
// (WM_NCLBUTTONDOWN & friends, with the window's own WM_NCHITTEST code), so the
// caption, the minimize/maximize/close buttons and the system menu behave; a
// point inside it goes as the client messages it is, to the child under it.

#include "wintest.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>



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
		//NOTE: the case is kept: "A" types A. Recognising a letter whatever its
		//NOTE: case needs only the tolower test below, not lowering the value.
		char c = name[0];
		char lo = (char) tolower ((unsigned char) c);
		if ((lo >= 'a' && lo <= 'z') || (lo >= '0' && lo <= '9')) {
			if (unicode) *unicode = true;
			return (WORD) c;
		}
		return 0;
	}
	for (size_t i = 0; i < WINTEST_COUNTOF (wintest_keys); i++)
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
	//NOTE: PostMessageW spelled out: the build does not define UNICODE, so the
	//NOTE: bare PostMessage is the *ANSI* entry point and narrows the wParam of a
	//NOTE: character message to one byte (WM_CHAR 0x4E2D arrived as 0x002D). Every
	//NOTE: other id and lParam come through whole — only typed text above U+00FF
	//NOTE: was hit.
	if (!PostMessageW (target, msg, w, l)) {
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
	//NOTE: when it was last used: the table is full before a long session ends,
	//NOTE and the oldest entry is the one worth giving up (see
	//NOTE wintest_note_interaction).
	ULONGLONG stamp;
};

#define WINTEST_FOCUS_SLOTS 16
static struct wintest_focusent wintest_focus_table[WINTEST_FOCUS_SLOTS];
static size_t wintest_focus_n;

static void
wintest_note_interaction (HWND top, HWND child)
{
	//NOTE: only children of the operated window are meaningful key targets.
	if (!child || child == top || !IsWindow (child)) return;
	ULONGLONG now = GetTickCount64 ();
	for (size_t i = 0; i < wintest_focus_n; i++) {
		if (wintest_focus_table[i].top == top) {
			wintest_focus_table[i].child = child;
			wintest_focus_table[i].stamp = now;
			return;
		}
	}
	if (wintest_focus_n < WINTEST_FOCUS_SLOTS) {
		wintest_focus_table[wintest_focus_n].top = top;
		wintest_focus_table[wintest_focus_n].child = child;
		wintest_focus_table[wintest_focus_n].stamp = now;
		wintest_focus_n++;
		return;
	}
	//NOTE: full. A slot whose window is gone is the cheapest to give up; failing
	//NOTE that, the least recently used one goes, so the next window's child is
	//NOTE remembered instead of every later window being silently forgotten.
	size_t victim = 0;
	bool dead = false;
	for (size_t i = 0; i < wintest_focus_n; i++) {
		if (!IsWindow (wintest_focus_table[i].child)) {
			victim = i;
			dead = true;
			break;
		}
	}
	if (!dead) {
		for (size_t i = 1; i < wintest_focus_n; i++)
			if (wintest_focus_table[i].stamp < wintest_focus_table[victim].stamp)
				victim = i;
	}
	wintest_focus_table[victim].top = top;
	wintest_focus_table[victim].child = child;
	wintest_focus_table[victim].stamp = now;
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
	//NOTE: every hop must advance, and the hops must be bounded: re-asking
	//NOTE: GetParent of one window (an earlier version did) spun forever on a
	//NOTE: focus nested below a direct child — the agent thread wedged until
	//NOTE: the job deadline — and a SetParent cycle would spin it too.
	for (int hop = 0; hop < 256 && (p = GetParent (child)) != NULL; hop++) {
		if (p == top) return true;
		child = p;
	}
	return false;
}

static BOOL CALLBACK
wintest_find_edit_cb (HWND h, LPARAM arg)
{
	HWND* out = (HWND*) arg;
	wchar_t cls[64];
	cls[0] = 0;
	GetClassNameW (h, cls, (int) (WINTEST_COUNTOF (cls) - 1));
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
	//NOTE: the focused control, but only when it belongs to the window the agent
	//NOTE named: GetGUIThreadInfo reports what that thread holds focus, which is
	//NOTE not necessarily a descendant of this window (a modal child of another
	//NOTE top-level window, a recycled handle). Without the check a key could go
	//NOTE to a window outside the target — the same reason the remembered child
	//NOTE below is checked.
	if (tid && GetGUIThreadInfo (tid, &gi)
	    && gi.hwndFocus && gi.hwndFocus != hwnd && IsWindow (gi.hwndFocus)
	    && wintest_is_descendant (gi.hwndFocus, hwnd))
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
	//NOTE: the lParam a TranslateMessage-produced WM_CHAR carries: repeat 1 and
	//NOTE: the scan code of the key that made it. Posting lParam 1 left scan 0,
	//NOTE: which an app reading it sees as "no key".
	WORD vk = (WORD) VkKeyScanExW (ch, GetKeyboardLayout (0)) & 0xFF;
	DWORD scan = vk && vk != 0xFF ? MapVirtualKey (vk, MAPVK_VK_TO_VSC) : 0;
	return wintest_post (target, WM_CHAR, (WPARAM) ch,
			     (LPARAM) (1 | (scan << 16)), "WM_CHAR");
}

static int
wintest_post_key (HWND target, WORD vk, bool down)
{
	return wintest_post (target, down ? WM_KEYDOWN : WM_KEYUP,
			     (WPARAM) vk, wintest_key_lparam (vk, !down),
			     down ? "WM_KEYDOWN" : "WM_KEYUP");
}

//NOTE: a typed character is posted as WM_CHAR alone, deliberately: the target
//NOTE: translates its own WM_KEYDOWN, so posting the key too doubles every
//NOTE: character (measured: type_text "ab" put "aabb" in the edit). Keys with no
//NOTE: character — arrows, function keys, Home/End — go as WM_KEYDOWN/UP pairs
//NOTE: through wintest_post_key. What that costs is the key state, which the
//NOTE: file header's LIMITATION covers.


//
//	mouse
//

struct wintest_mouseent {
	const char* name;
	UINT down_msg;
	UINT up_msg;
	WPARAM mk;
	UINT nc_down_msg;	// the same press outside the client area
	UINT nc_up_msg;
};

static const struct wintest_mouseent wintest_mice[] = {
	{ "left",	  WM_LBUTTONDOWN, WM_LBUTTONUP, MK_LBUTTON,
		    WM_NCLBUTTONDOWN, WM_NCLBUTTONUP },
	{ "right",	  WM_RBUTTONDOWN, WM_RBUTTONUP, MK_RBUTTON,
		    WM_NCRBUTTONDOWN, WM_NCRBUTTONUP },
	{ "middle",	  WM_MBUTTONDOWN, WM_MBUTTONUP, MK_MBUTTON,
		    WM_NCMBUTTONDOWN, WM_NCMBUTTONUP },
};

static const struct wintest_mouseent*
wintest_mouse_lookup (const char* button)
{
	if (!button || !*button || strcmp (button, "left") == 0) return &wintest_mice[0];
	for (size_t i = 1; i < WINTEST_COUNTOF (wintest_mice); i++)
		if (strcmp (wintest_mice[i].name, button) == 0)
			return &wintest_mice[i];
	return NULL;
}

// The RI_MOUSE_* edge a press or a release of this button is, for the raw report
// the hook delivers: the same flags a driver puts in usButtonFlags.
static uint8_t
wintest_button_edges (WPARAM mk, bool down)
{
	switch (mk) {
	case MK_LBUTTON:	return down ? WINTEST_HOOK_RB_LEFT_DOWN
					: (uint8_t) WINTEST_HOOK_RB_LEFT_UP;
	case MK_RBUTTON:	return down ? WINTEST_HOOK_RB_RIGHT_DOWN
					: (uint8_t) WINTEST_HOOK_RB_RIGHT_UP;
	case MK_MBUTTON:	return down ? WINTEST_HOOK_RB_MIDDLE_DOWN
					: (uint8_t) WINTEST_HOOK_RB_MIDDLE_UP;
	default:		return 0;
	}
}

// Is (screen) inside hwnd's client area? The frame — title bar, caption
// buttons, borders — is outside it, and those points are not control clicks: a
// client WM_LBUTTONDOWN at negative coordinates is a click on nothing.
//
//NOTE: MapWindowPoints, not ClientToScreen: the latter takes a POINT and would
//convert only the rect's top-left, leaving right/bottom in client coordinates —
//a half-converted rect that put client points on the frame (measured).
static bool
wintest_in_client (HWND hwnd, POINT screen)
{
	RECT rc;
	if (!GetClientRect (hwnd, &rc)) return false;
	MapWindowPoints (hwnd, NULL, (POINT*) &rc, 2);
	return PtInRect (&rc, screen);
}

// The window's own answer to "what is at this screen point": the hit-test code
// a real cursor would get (HTCAPTION, HTCLOSE, HTMINBUTTON, a border, ...).
// Asking the window keeps the codes in step with its frame and with the theme;
// SendMessageTimeout keeps an unresponsive app from hanging the agent thread,
// and 0 (HTNOWHERE) means it could not answer.
static int
wintest_nc_hit (HWND hwnd, POINT screen)
{
	DWORD_PTR res = 0;
	if (!SendMessageTimeoutW (hwnd, WM_NCHITTEST, 0,
				  MAKELPARAM (screen.x, screen.y),
				  SMTO_ABORTIFHUNG | SMTO_BLOCK, WINTEST_HITTEST_TIMEOUT_MS, &res))
		return 0;
	return (int) res;
}

// The frame's buttons are commands, and the command is what the click amounts
// to — so that is what is posted, not a replay of the press.
//
//NOTE: replaying WM_NCLBUTTONDOWN would be the faithful thing and is a trap:
//DefWindowProc's own handling of a non-client press enters a modal loop that
//follows the cursor, and the agent desktop has no cursor of its own — measured
//2026-12-23 (fgprobe2): a posted WM_NCLBUTTONDOWN on the caption left the
//target thread inside that loop, stopped answering messages, and the probe hung
//until it was killed. The window never moved either. So the buttons post their
//command and the gestures are left alone, said out loud rather than half-done.
//
// The names of the hit codes an agent acts on; anything else by number. The
// cases are the SDK's own macros, so the table cannot drift from the codes
// WM_NCHITTEST answers with.
const char*
wintest_hit_name (int code)
{
	switch (code) {
	case HTNOWHERE:	return "HTNOWHERE";
	case HTCLIENT:	return "HTCLIENT";
	case HTCAPTION:	return "HTCAPTION";
	case HTSYSMENU:	return "HTSYSMENU";
	case HTGROWBOX:	return "HTGROWBOX";
	case HTMENU:	return "HTMENU";
	case HTHSCROLL:	return "HTHSCROLL";
	case HTVSCROLL:	return "HTVSCROLL";
	case HTMINBUTTON: return "HTMINBUTTON";
	case HTMAXBUTTON: return "HTMAXBUTTON";
	case HTLEFT:	return "HTLEFT";
	case HTRIGHT:	return "HTRIGHT";
	case HTTOP:	return "HTTOP";
	case HTTOPLEFT:	return "HTTOPLEFT";
	case HTTOPRIGHT: return "HTTOPRIGHT";
	case HTBOTTOM:	return "HTBOTTOM";
	case HTBOTTOMLEFT: return "HTBOTTOMLEFT";
	case HTBOTTOMRIGHT: return "HTBOTTOMRIGHT";
	case HTBORDER:	return "HTBORDER";
	case HTCLOSE:	return "HTCLOSE";
	default: return "an unlisted hit code";
	}
}

// Returns 0 when a command went, 1 when the point is a frame gesture (caption,
// a border, the system menu) that needs a real cursor, -1 when the window would
// not answer WM_NCHITTEST at all. *what is a sentence for the tool's reply: the
// command posted, or why the gesture was left alone.
static int
wintest_nc_click (HWND hwnd, POINT screen, const char** what)
{
	int hit = wintest_nc_hit (hwnd, screen);
	if (!hit) {
		fprintf (stderr, "wintest: WM_NCHITTEST at %ld,%ld went unanswered; "
			 "the frame click was dropped\n",
			 (long) screen.x, (long) screen.y);
		return -1;
	}
	static char phrase[WINTEST_NOTE_LEN];
	switch (hit) {
	case HTCLOSE:
		*what = "posted WM_CLOSE";
		return wintest_post (hwnd, WM_CLOSE, 0, 0, "WM_CLOSE");
	case HTMINBUTTON:
		*what = "posted SC_MINIMIZE";
		return wintest_post (hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0, "SC_MINIMIZE");
	case HTMAXBUTTON: {
		WINDOWPLACEMENT wp = { 0 };
		wp.length = sizeof wp;
		GetWindowPlacement (hwnd, &wp);
		bool maxed = (wp.showCmd == SW_SHOWMAXIMIZED);
		*what = maxed ? "posted SC_RESTORE" : "posted SC_MAXIMIZE";
		return wintest_post (hwnd, WM_SYSCOMMAND,
				     maxed ? SC_RESTORE : SC_MAXIMIZE, 0, *what);
	}
	default:
		//NOTE: HTCAPTION, the borders and HTSYSMENU are gestures: dragging
		//NOTE or resizing follows the cursor, and the system menu is a
		//NOTE popup that would sit on the desktop with no way to dismiss.
		_snprintf (phrase, sizeof phrase / sizeof *phrase,
			   "%s is a gesture, which wintest does not synthesise: the "
			   "agent desktop has no cursor, and replaying the press would "
			   "put the app in a modal loop it cannot leave",
			   wintest_hit_name (hit));
		*what = phrase;
		return 1;
	}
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
// nc_out gets the window's WM_NCHITTEST code when the point is on the frame
// (0 inside the client area), which is what a non-client click is posted with.
HWND
wintest_hit_test (HWND hwnd, int x, int y, POINT* client_out, RECT* frame_out,
		  int* nc_out)
{
	RECT frame;
	if (!wintest_frame_rect (hwnd, &frame)) return NULL;
	if (frame_out) *frame_out = frame;
	POINT screen = { frame.left + wintest_real_coord (x), frame.top + wintest_real_coord (y) };
	if (nc_out) *nc_out = 0;
	if (!wintest_in_client (hwnd, screen)) {
		if (nc_out) *nc_out = wintest_nc_hit (hwnd, screen);
		if (client_out) {
			POINT p = screen;
			ScreenToClient (hwnd, &p);
			*client_out = p;
		}
		return hwnd;
	}
	POINT client;
	HWND r = wintest_child_at (hwnd, screen, &client);
	if (client_out) *client_out = client;
	return r;
}

//NOTE: where the wheel message lands; the agent desktop has no cursor of its
//NOTE: own, so remember the last point the agent touched in this window.
//NOTE: Screen space, not client: the point is converted into whichever window
//NOTE: takes the wheel. Storing the client point of the child the agent clicked
//NOTE: and posting it to the top window put it in the wrong place (measured with
//NOTE: smoke/msglog: a click on the edit at its own (115,13) made the wheel
//NOTE: arrive at the parent's (115,13), which is nowhere near the edit).
static POINT wintest_last_screen;
static HWND wintest_last_hwnd;
static bool wintest_last_valid;

static void
wintest_note_point (HWND hwnd, POINT screen)
{
	wintest_last_hwnd = hwnd;
	wintest_last_screen = screen;
	wintest_last_valid = true;
}

// Forget the remembered point. The session's apps are gone with it, and a
// top-level handle Windows hands to the next window is not the one that was
// touched: aiming the wheel at it would scroll a window the agent never named.
void
wintest_forget_point (void)
{
	wintest_last_hwnd = NULL;
	wintest_last_valid = false;
}

// What the hook needs from a pointer motion: the *delta* from the last point
// wintest posted in this window, which is what an app reading raw input turns
// its view by, and the *position* the app's virtual cursor sits at, which is
// what GetCursorPos answers. Both from the one screen point, so the cursor and
// the posted messages can never disagree; a posted WM_MOUSEMOVE carries an
// absolute position and so says nothing to the raw path, and this is the
// difference the two paths exist for.
static void
wintest_hook_motion (HWND hwnd, int mode, POINT screen)
{
	int dx = 0;
	int dy = 0;
	if (wintest_last_valid && wintest_last_hwnd == hwnd) {
		dx = screen.x - wintest_last_screen.x;
		dy = screen.y - wintest_last_screen.y;
	}
	wintest_hook_feed_motion (hwnd, mode, dx, dy);
	wintest_hook_set_cursor (hwnd, mode, screen);
}


int
wintest_input_move (HWND hwnd, int x, int y, int mode)
{
	POINT screen;
	if (!wintest_image_to_screen (hwnd, x, y, &screen)) return -1;
	POINT client;
	HWND t = wintest_child_at (hwnd, screen, &client);
	//NOTE: the hook needs a *delta*, and the only previous point wintest put in
	//NOTE this window is the one the wheel and the next move are aimed from. An
	//NOTE app in relative mouse mode turns its view by exactly this.
	wintest_hook_motion (hwnd, mode, screen);
	wintest_note_point (hwnd, screen);
	return wintest_post (t, WM_MOUSEMOVE, 0,
			     MAKELPARAM (client.x, client.y), "WM_MOUSEMOVE");
}


int
wintest_input_click (HWND hwnd, int x, int y, const char* button, int clicks, int mode,
		     const char** frame_out)
{
	const struct wintest_mouseent* m = wintest_mouse_lookup (button);
	if (!m) return -1;
	if (clicks < 1) clicks = 1;
	if (clicks > 4) clicks = 4;
	if (frame_out) *frame_out = NULL;

	POINT screen;
	if (!wintest_image_to_screen (hwnd, x, y, &screen)) return -1;
	//NOTE: outside the client area the point belongs to the frame, not to a
	//NOTE: control: the caption, its buttons and the borders are answered by
	//NOTE: the window's own hit test, and a client click there lands on nothing.
	if (!wintest_in_client (hwnd, screen)) {
		const char* what = NULL;
		int rc = wintest_nc_click (hwnd, screen, &what);
		if (frame_out) *frame_out = what;
		return rc;
	}
	POINT client;
	HWND t = wintest_child_at (hwnd, screen, &client);
	wintest_hook_motion (hwnd, mode, screen);
	wintest_note_point (hwnd, screen);
	//NOTE: a click says which control the agent meant: remember it so the
	//NOTE: keys that follow go there even when the app reports no focus.
	wintest_note_interaction (hwnd, t);
	LPARAM lp = MAKELPARAM (client.x, client.y);
	uint8_t edges = wintest_button_edges (m->mk, true);

	for (int i = 0; i < clicks; i++) {
		int rc = wintest_post (t, WM_MOUSEMOVE, 0, lp, "WM_MOUSEMOVE");
		if (rc) return rc;
		wintest_hook_feed_button (hwnd, mode, edges);
		if ((rc = wintest_post (t, m->down_msg, m->mk, lp, "mouse down"))) return rc;
		Sleep (WINTEST_CLICK_DOWN_MS);
		wintest_hook_feed_button (hwnd, mode, wintest_button_edges (m->mk, false));
		if ((rc = wintest_post (t, m->up_msg, 0, lp, "mouse up"))) return rc;
		if (i + 1 < clicks) Sleep (WINTEST_CLICK_GAP_MS);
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
	int mode;
};

static int
wintest_drag_act (void* arg)
{
	struct wintest_drag_args* a = (struct wintest_drag_args*) arg;
	POINT from_client;
	HWND src = wintest_child_at (a->hwnd, a->from_screen, &from_client);
	LPARAM flp = MAKELPARAM (from_client.x, from_client.y);
	//NOTE: the drag is a motion to the press point (fed by the caller) and then
	//NOTE: the gesture itself: the hook gets the same two things.
	wintest_hook_feed_button (a->hwnd, a->mode,
				  wintest_button_edges (a->m->mk, true));

	int rc = wintest_post (src, WM_MOUSEMOVE, 0, flp, "WM_MOUSEMOVE");
	if (rc) return rc;
	if ((rc = wintest_post (src, a->m->down_msg, a->m->mk, flp, "mouse down")))
		return rc;
	Sleep (WINTEST_CLICK_DOWN_MS);

	//NOTE: capture semantics: once pressed, the gesture belongs to the child
	//NOTE: that took the press, exactly like SetCapture in a real drag. Every
	//NOTE: move and the release go to that child, in its client space, even
	//NOTE: when the path passes over other children or leaves the window: a
	//NOTE: control that grabbed the thumb then always sees the release, at
	//NOTE: the release point.
	int steps = a->duration_ms / WINTEST_DRAG_STEP_MS;
	if (steps < 4) steps = 4;
	if (steps > 64) steps = 64;
	POINT prev = a->from_screen;
	for (int i = 1; i <= steps && !rc; i++) {
		POINT screen;
		screen.x = a->from_screen.x + (a->to_screen.x - a->from_screen.x) * i / steps;
		screen.y = a->from_screen.y + (a->to_screen.y - a->from_screen.y) * i / steps;
		ScreenToClient (src, &screen);
		//NOTE: the hook wants the per-step delta, so a drag reads as a drag
		//NOTE and not as one jump to the far end.
		wintest_hook_feed_motion (a->hwnd, a->mode,
					  screen.x - prev.x, screen.y - prev.y);
		prev = screen;
		rc = wintest_post (src, WM_MOUSEMOVE, a->m->mk,
				   MAKELPARAM (screen.x, screen.y), "WM_MOUSEMOVE");
		Sleep (WINTEST_DRAG_STEP_MS);
	}
	if (rc) return rc;
	Sleep (WINTEST_CLICK_DOWN_MS);

	POINT end = a->to_screen;
	ScreenToClient (src, &end);
	wintest_hook_feed_button (a->hwnd, a->mode,
				  wintest_button_edges (a->m->mk, false));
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
		    int duration_ms, int mode)
{
	const struct wintest_mouseent* m = wintest_mouse_lookup (button);
	if (!m) return -1;
	if (duration_ms < 32) duration_ms = 32;
	if (duration_ms > 5000) duration_ms = 5000;
	struct wintest_drag_args a = { hwnd, { 0 }, { 0 }, m, duration_ms, mode };
	if (!wintest_image_to_screen (hwnd, x1, y1, &a.from_screen)) return -1;
	if (!wintest_image_to_screen (hwnd, x2, y2, &a.to_screen)) return -1;

	POINT from_client;
	HWND src = wintest_child_at (hwnd, a.from_screen, &from_client);
	wintest_hook_motion (hwnd, mode, a.from_screen);
	wintest_note_point (hwnd, a.from_screen);
	//NOTE: the press point's child is what the agent grabbed: remember it for
	//NOTE: the keys that may follow (see wintest_note_interaction).
	wintest_note_interaction (hwnd, src);
	return wintest_drag_act (&a);
}


int
wintest_input_scroll (HWND hwnd, int delta, int mode)
{
	if (!delta) return 0;
	// The wheel lands where the pointer would be — the last point the agent
	// touched in this window, or the window itself when it has not touched one —
	// at a point in *that* window's client space. The agent desktop has no
	// cursor, so there is nothing else to ask.
	//
	//NOTE: routed to the child under the point, like a real wheel event: the
	//NOTE: list under the wheel is the thing that scrolls, and a WM_MOUSEWHEEL
	//NOTE: posted to the top window never reaches it.
	RECT rc;
	//NOTE: checked like every other geometry call in this file: an uninitialized
	//NOTE rect would put the wheel message at a point that means nothing.
	if (!GetClientRect (hwnd, &rc)) return -1;
	HWND target = hwnd;
	POINT pt = { rc.right / 2, rc.bottom / 2 };	//NOTE: no pointer: the middle.
	if (wintest_last_valid && wintest_last_hwnd == hwnd) {
		//NOTE: the remembered point has to be inside this window's frame: a
		//NOTE recycled top-level handle at another place on the desktop is a
		//NOTE different window, and its wheel would land nowhere near it.
		RECT fr;
		if (wintest_frame_rect (hwnd, &fr) && PtInRect (&fr, wintest_last_screen)) {
			POINT client;
			HWND t = wintest_child_at (hwnd, wintest_last_screen, &client);
			RECT trc;
			if (t && wintest_is_descendant (t, hwnd)
			    && GetClientRect (t, &trc) && PtInRect (&trc, client)) {
				target = t;
				pt = client;
			}
			//NOTE: a remembered point outside its window's client rect would be
			//NOTE an out-of-spec wheel message, so the middle stands in for it.
		}
	}
	//NOTE: the wheel's delta field is a signed 16-bit word already multiplied by
	//NOTE WHEEL_DELTA, so a notch count past WINTEST_WHEEL_MAX wraps and the
	//NOTE wheel spins the other way. Clamped here and in the tool layer, which
	//NOTE says so, so the schema and the code agree.
	if (delta > WINTEST_WHEEL_MAX) delta = WINTEST_WHEEL_MAX;
	if (delta < -WINTEST_WHEEL_MAX) delta = -WINTEST_WHEEL_MAX;
	wintest_hook_feed_wheel (hwnd, mode, delta);
	DWORD data = (DWORD) ((INT) delta * WHEEL_DELTA);
	return wintest_post (target, WM_MOUSEWHEEL,
			     (WPARAM) (data << 16),
			     MAKELPARAM (pt.x, pt.y), "WM_MOUSEWHEEL");
}


int
wintest_input_type_text (HWND hwnd, const char* text, int mode, bool replace)
{
	if (!text || !*text) return 0;
	wchar_t wbuf[WINTEST_TYPE_CHARS];
	//NOTE: sized first, and a text too long for one call is refused outright.
	//NOTE MultiByteToWideChar does not truncate — it fails when the buffer cannot
	//NOTE hold the whole string — so "type what fits" would mean finding the
	//NOTE prefix by hand, and half of 5000 characters typed into a field the
	//NOTE agent cannot see is worse than a clear "send it in parts". The sizing
	//NOTE call counts the terminator too, so a 4096-character text is the last
	//NOTE one that fits.
	int need = MultiByteToWideChar (CP_UTF8, 0, text, -1, NULL, 0);
	if (need <= 0) return -1;		//NOTE: invalid UTF-8; nothing was typed.
	if (need > (int) WINTEST_COUNTOF (wbuf)) return -2;	//NOTE: too long; nothing typed.
	//NOTE: -1 makes MultiByteToWideChar return the length *with* the terminator,
	//NOTE: so the loop stops at wn - 1: posting the NUL sent a WM_CHAR 0x0000
	//NOTE: after the text (measured with smoke/msglog), which a control that
	//NOTE: appends what it is given puts in the middle of its string.
	int wn = MultiByteToWideChar (CP_UTF8, 0, text, -1, wbuf, (int) WINTEST_COUNTOF (wbuf));
	if (wn <= 0) return -1;
	HWND target = wintest_key_target (hwnd);
	if (replace) {
		//NOTE: select the whole content first so the characters that follow
		//NOTE: replace it instead of appending at the caret. A control that
		//NOTE: validates what it ends up holding (a dialog's numeric field)
		//NOTE: refuses "120" plus a typed "199" — "120199" does not parse —
		//NOTE: and restores the old value, while "199" on its own is fine.
		//NOTE: Only an edit replaces; on any other target this is a no-op.
		wchar_t cls[64];
		bool edit = false;
		if (GetClassNameW (target, cls, (int) WINTEST_COUNTOF (cls)) > 0)
			edit = _wcsicmp (cls, L"EDIT") == 0
			    || _wcsnicmp (cls, L"RICHEDIT", 8) == 0;
		if (edit) SendMessageW (target, EM_SETSEL, (WPARAM) 0, (LPARAM) -1);
	}
	for (int i = 0; i < wn - 1; i++) {
		//NOTE: a character outside the BMP (an emoji, most of CJK extension B)
		//NOTE: is two wchar_t — a high surrogate and a low one — and they go
		//NOTE as the two WM_CHARs, high then low, that the input stack itself
		//NOTE uses for such a character: that is what a control storing UTF-16
		//NOTE combines back into the one character. Packing the pair into a
		//NOTE single 32-bit wParam instead would be a value no app reads, since
		//NOTE WM_CHAR's wParam is a 16-bit character code.
		int rc = wintest_post_char (target, wbuf[i]);
		if (rc) return rc;
		//NOTE: a character stands for the key that made it, so a polling app
		//NOTE sees that key go down and up: without this, type_text is
		//NOTE invisible to anything that reads key state rather than text.
		WORD vk = (WORD) VkKeyScanExW (wbuf[i], GetKeyboardLayout (0)) & 0xFF;
		if (vk && vk != 0xFF) {
			if (vk >= 'a' && vk <= 'z') vk = (WORD) toupper ((int) vk);
			wintest_hook_feed_key (hwnd, mode, vk, true);
			wintest_hook_feed_key (hwnd, mode, vk, false);
		}
		Sleep (WINTEST_CHAR_GAP_MS);	//NOTE: let text controls interleave naturally.
	}
	return 0;
}


struct wintest_keys_args {
	WORD vk[WINTEST_MAX_CHORD_KEYS];
	size_t n;
	HWND target;			// the window the messages go to
};

static int
wintest_keys_act (HWND hwnd, const struct wintest_keys_args* a, int hold_ms, int mode)
{
	int rc = 0;
	//NOTE: every key goes as a key — WM_KEYDOWN, the hold, WM_KEYUP. The
	//NOTE character is what the target's own TranslateMessage makes of the
	//NOTE WM_KEYDOWN, so posting a WM_CHAR beside it would type every letter
	//NOTE twice; and an app that reads the keyboard *state* rather than the
	//NOTE events (SDL_GetKeyboardState, GetAsyncKeyState, DirectInput — most
	//NOTE games) saw no key at all in a WM_CHAR-only press, because a character
	//NOTE carries no key state (measured: a raycast game walked on a held
	//NOTE WM_KEYDOWN).
	//NOTE: the whole chord goes to the hook as held state for the same span, so
	//NOTE an app that polls GetAsyncKeyState sees the chord down for hold_ms —
	//NOTE which is the only way a posted message can ever reach it.
	for (size_t i = 0; i < a->n; i++)
		wintest_hook_feed_key (hwnd, mode, a->vk[i], true);
	for (size_t i = 0; i < a->n && !rc; i++)		// press in order
		rc = wintest_post_key (a->target, a->vk[i], true);
	Sleep (hold_ms > 0 ? hold_ms : WINTEST_KEY_HOLD_MS);
	for (ssize_t i = (ssize_t) a->n - 1; i >= 0 && !rc; i--) {	// release in reverse
		wintest_hook_feed_key (hwnd, mode, a->vk[i], false);
		rc = wintest_post_key (a->target, a->vk[i], false);
	}
	return rc;
}

int
wintest_input_press_keys (HWND hwnd, const char* const* keys, size_t nkeys, int hold_ms,
			  int mode)
{
	if (!keys || !nkeys) return -1;
	if (nkeys > WINTEST_MAX_CHORD_KEYS) nkeys = WINTEST_MAX_CHORD_KEYS;
	if (hold_ms > WINTEST_HOLD_MAX_MS) hold_ms = WINTEST_HOLD_MAX_MS;
	struct wintest_keys_args a = { { 0 }, 0, wintest_key_target (hwnd) };
	for (size_t i = 0; i < nkeys; i++) {
		bool unicode = false;
		WORD vk = wintest_key_lookup (keys[i], &unicode);
		if (!vk) return -1;
		//NOTE: a letter's VK code is its *uppercase*: 0x77 is a character, not
		//NOTE: a virtual key, and MapVirtualKey on it returns a scan code for no
		//NOTE: key at all (measured: press_keys ["w"] posted scan 0x42 and SDL
		//NOTE: lit up a different key, so the game never saw W).
		if (unicode && vk >= 'a' && vk <= 'z') vk = (WORD) toupper ((int) vk);
		//NOTE: a capital letter is the letter under SHIFT: posting VK 'A'
		//NOTE alone makes the target translate "a", which is the one thing
		//NOTE the agent could not say with this tool.
		if (unicode && vk >= 'A' && vk <= 'Z' && a.n + 3 <= WINTEST_MAX_CHORD_KEYS) {
			a.vk[a.n++] = VK_SHIFT;
			a.vk[a.n++] = vk;
			a.vk[a.n++] = VK_SHIFT;
			continue;
		}
		if (a.n >= WINTEST_MAX_CHORD_KEYS) break;
		a.vk[a.n++] = vk;
	}
	if (!a.n) return -1;
	return wintest_keys_act (hwnd, &a, hold_ms, mode);
}
