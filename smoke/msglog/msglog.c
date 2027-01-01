//
//	msglog — a message-conformance probe: every message the window and its
//	children receive, decoded, checked and logged, so synthesized input can be
//	checked against the spec instead of guessed at.
//
//	It shows one of each control an agent aims at (button, edit, slider, list,
//	check, combo) plus the frame around them, and logs each message with its
//	destination, its parameters decoded for their kind, and the coordinate
//	space they imply. Messages that do not add up are marked WARN and collected
//	for the summary:
//
//	  - a client mouse message whose point is outside the receiving window's
//	    client rect (screen coordinates, or a frame point posted as a client
//	    click — the failure this probe exists to find),
//	  - a non-client message whose point is off the virtual screen, or inside
//	    the client rect, or carries a hit code outside the HT* vocabulary,
//	  - a WM_COMMAND/WM_NOTIFY from something that is not one of our controls,
//	  - a WM_CHAR with a C1 control, a surrogate half or an odd control
//	    character, i.e. a byte passed off as text,
//	  - a key message with scan code 0 (posted, not typed),
//	  - a wheel delta that is not a multiple of WHEEL_DELTA.
//
//	The log goes to stderr — inherited from whatever launched us, which is how
//	the other smoke targets report — and, with --log=PATH, to a file as well.
//	A summary with every warning prints when the window closes.
//
//	usage: msglog.exe [--log=PATH] [--quiet]
//

#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <io.h>
#include <fcntl.h>

//NOTE: one control of each kind an agent aims at, so "which control took the
//NOTE: click" has an answer for every part of the client area.
enum {
	MSGLOG_ID_BUTTON	= 101,
	MSGLOG_ID_EDIT		= 102,
	MSGLOG_ID_SLIDER	= 103,
	MSGLOG_ID_LIST		= 104,
	MSGLOG_ID_CHECK		= 105,
	MSGLOG_ID_COMBO		= 106,
};

#define MSGLOG_WARN_MAX 256		// warnings kept for the summary
#define MSGLOG_LINE 1024

static FILE* msglog_file;			// --log=PATH, or NULL for stderr only
static bool msglog_quiet;			// --quiet: summary only
static ULONGLONG msglog_t0;			// for the +Nms timestamps
static unsigned msglog_seq;			// message counter
static unsigned msglog_warns;			// warning counter
static char msglog_warn_list[MSGLOG_WARN_MAX][MSGLOG_LINE];
static unsigned msglog_warn_n;
static char msglog_cur[128];			// "seq target msg" of the message being logged
static char msglog_logpath[MAX_PATH];		// where the log went, for the header

// Per-message counts for the summary; a linear scan is plenty for a probe.
struct msglog_count {
	UINT msg;
	unsigned n;
};
static struct msglog_count msglog_counts[256];
static unsigned msglog_counts_n;

//NOTE: the timing half of the log. A synthesized message is not only wrong in
//NOTE: its coordinates: it arrives at a rhythm no hand has. So every line
//NOTE: carries the wall clock and the gap since the previous message, and the
//NOTE: summary reduces the gaps to min/mean/max per kind, next to what real
//NOTE: input does — so a run with a real mouse and a run driven through wintest
//NOTE: can be compared number by number.
enum {
	MSGLOG_ST_MOVE,		// move to move: the hover rhythm
	MSGLOG_ST_PRESS,	// press to release: how long a click is held
	MSGLOG_ST_KEY,		// key to key: the typing rhythm
	MSGLOG_ST_N,
};

struct msglog_stat {
	unsigned n;
	ULONGLONG sum;
	ULONGLONG min;
	ULONGLONG max;
};

static struct msglog_stat msglog_stats[MSGLOG_ST_N];
static ULONGLONG msglog_last_ms;	// gap since the previous message
static ULONGLONG msglog_prev_move;	// for the hover rhythm
static ULONGLONG msglog_prev_key;	// for the typing rhythm
static ULONGLONG msglog_press_at;	// when the button went down
static unsigned msglog_presses;		// presses seen
static unsigned msglog_presses_nophys;	// ... with no physical state behind them

static const char* msglog_msgname (UINT msg);


//
//	log plumbing
//

static ULONGLONG
msglog_ms (void)
{
	return GetTickCount64 () - msglog_t0;
}

// The wall clock, to the millisecond: what a real interaction looks like is
// only meaningful against a time of day.
static void
msglog_clock (char* buf, size_t cap)
{
	SYSTEMTIME st;
	GetLocalTime (&st);
	_snprintf_s (buf, cap, _TRUNCATE, "%02d:%02d:%02d.%03u",
		     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
}

// The physical input state at the moment the message arrives — the one thing a
// synthesized message cannot fake.
//
//NOTE: real input moves the system's button and key state *before* the message
//	reaches the queue, so a WM_LBUTTONDOWN finds VK_LBUTTON down and a WM_KEYDOWN
//	finds its own VK down. A message posted with PostMessage does not: the state
//	is whatever the desk really is. So a press with no physical state behind it
//	came from a queue — which is what wintest does, by design, because injecting
//	into the input desktop would drive the user's screen.
//
//NOTE: only the *down* half is evidence: by the time a WM_KEYUP is delivered the
//	key is up either way.
static const char*
msglog_phys (UINT msg, WPARAM wp)
{
	static char buf[64];
	bool down;
	switch (msg) {
	case WM_MOUSEMOVE:
	case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
	case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
	case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
	case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
		_snprintf_s (buf, sizeof buf, _TRUNCATE, " phys=L%dR%dM%d",
			     (GetAsyncKeyState (VK_LBUTTON) & 0x8000) != 0,
			     (GetAsyncKeyState (VK_RBUTTON) & 0x8000) != 0,
			     (GetAsyncKeyState (VK_MBUTTON) & 0x8000) != 0);
		return buf;
	case WM_KEYDOWN: case WM_SYSKEYDOWN:
		down = (GetAsyncKeyState ((int) wp) & 0x8000) != 0;
		msglog_presses++;
		if (!down) msglog_presses_nophys++;
		_snprintf_s (buf, sizeof buf, _TRUNCATE, " phys=%s",
			     down ? "key-down" : "key-state-absent");
		return buf;
	default:
		return "";
	}
}

static void
msglog_emit (const char* fmt, ...)
{
	if (msglog_quiet) return;
	va_list ap;
	char line[MSGLOG_LINE];
	va_start (ap, fmt);
	_vsnprintf_s (line, sizeof line, _TRUNCATE, fmt, ap);
	va_end (ap);
	fputs (line, stderr);
	fputc ('\n', stderr);
	if (msglog_file) {
		fputs (line, msglog_file);
		fputc ('\n', msglog_file);
		fflush (msglog_file);
	}
}

// A warning is logged where it happens and kept for the summary. msglog_cur says
// which message raised it, so the summary can be read on its own.
static void
msglog_warn (const char* fmt, ...)
{
	va_list ap;
	char detail[MSGLOG_LINE - 128];
	va_start (ap, fmt);
	_vsnprintf_s (detail, sizeof detail, _TRUNCATE, fmt, ap);
	va_end (ap);
	msglog_warns++;
	if (msglog_warn_n < MSGLOG_WARN_MAX)
		_snprintf_s (msglog_warn_list[msglog_warn_n++], MSGLOG_LINE, _TRUNCATE,
			      "%s: %s", msglog_cur, detail);
}

static void
msglog_count (UINT msg)
{
	for (unsigned i = 0; i < msglog_counts_n; i++)
		if (msglog_counts[i].msg == msg) { msglog_counts[i].n++; return; }
	if (msglog_counts_n < 256) {
		msglog_counts[msglog_counts_n].msg = msg;
		msglog_counts[msglog_counts_n].n = 1;
		msglog_counts_n++;
	}
}

static void
msglog_stat_add (int which, ULONGLONG ms)
{
	struct msglog_stat* s = &msglog_stats[which];
	if (!s->n) s->min = ms;
	else if (ms < s->min) s->min = ms;
	if (ms > s->max) s->max = ms;
	s->n++;
	s->sum += ms;
}


//
//	names
//

// The messages worth naming; anything else is logged by number.
struct msglog_named {
	UINT msg;
	const char* name;
};

static const struct msglog_named msglog_names[] = {
	{ WM_NULL,			"WM_NULL" },
	{ WM_CREATE,			"WM_CREATE" },
	{ WM_DESTROY,			"WM_DESTROY" },
	{ WM_MOVE,			"WM_MOVE" },
	{ WM_SIZE,			"WM_SIZE" },
	{ WM_ACTIVATE,			"WM_ACTIVATE" },
	{ WM_SETFOCUS,			"WM_SETFOCUS" },
	{ WM_KILLFOCUS,			"WM_KILLFOCUS" },
	{ WM_ENABLE,			"WM_ENABLE" },
	{ WM_SETTEXT,			"WM_SETTEXT" },
	{ WM_GETTEXT,			"WM_GETTEXT" },
	{ WM_GETTEXTLENGTH,		"WM_GETTEXTLENGTH" },
	{ WM_PAINT,			"WM_PAINT" },
	{ WM_CLOSE,			"WM_CLOSE" },
	{ WM_QUIT,			"WM_QUIT" },
	{ WM_ERASEBKGND,			"WM_ERASEBKGND" },
	{ WM_SYSCOMMAND,			"WM_SYSCOMMAND" },
	{ WM_TIMER,			"WM_TIMER" },
	{ WM_HSCROLL,			"WM_HSCROLL" },
	{ WM_VSCROLL,			"WM_VSCROLL" },
	{ WM_MOUSEMOVE,			"WM_MOUSEMOVE" },
	{ WM_LBUTTONDOWN,		"WM_LBUTTONDOWN" },
	{ WM_LBUTTONUP,			"WM_LBUTTONUP" },
	{ WM_LBUTTONDBLCLK,		"WM_LBUTTONDBLCLK" },
	{ WM_RBUTTONDOWN,		"WM_RBUTTONDOWN" },
	{ WM_RBUTTONUP,			"WM_RBUTTONUP" },
	{ WM_RBUTTONDBLCLK,		"WM_RBUTTONDBLCLK" },
	{ WM_MBUTTONDOWN,		"WM_MBUTTONDOWN" },
	{ WM_MBUTTONUP,			"WM_MBUTTONUP" },
	{ WM_MBUTTONDBLCLK,		"WM_MBUTTONDBLCLK" },
	{ WM_MOUSEWHEEL,			"WM_MOUSEWHEEL" },
	{ WM_MOUSEHWHEEL,		"WM_MOUSEHWHEEL" },
	{ WM_NCPAINT,			"WM_NCPAINT" },
	{ WM_NCACTIVATE,			"WM_NCACTIVATE" },
	{ WM_GETDLGCODE,			"WM_GETDLGCODE" },
	{ WM_NCHITTEST,			"WM_NCHITTEST" },
	{ WM_NCMOUSEMOVE,		"WM_NCMOUSEMOVE" },
	{ WM_NCMOUSELEAVE,		"WM_NCMOUSELEAVE" },
	{ WM_NCLBUTTONDOWN,		"WM_NCLBUTTONDOWN" },
	{ WM_NCLBUTTONUP,		"WM_NCLBUTTONUP" },
	{ WM_NCLBUTTONDBLCLK,		"WM_NCLBUTTONDBLCLK" },
	{ WM_NCRBUTTONDOWN,		"WM_NCRBUTTONDOWN" },
	{ WM_NCRBUTTONUP,		"WM_NCRBUTTONUP" },
	{ WM_NCMBUTTONDOWN,		"WM_NCMBUTTONDOWN" },
	{ WM_NCMBUTTONUP,		"WM_NCMBUTTONUP" },
	{ WM_CONTEXTMENU,		"WM_CONTEXTMENU" },
	{ WM_KEYDOWN,			"WM_KEYDOWN" },
	{ WM_KEYUP,			"WM_KEYUP" },
	{ WM_CHAR,			"WM_CHAR" },
	{ WM_DEADCHAR,			"WM_DEADCHAR" },
	{ WM_SYSKEYDOWN,			"WM_SYSKEYDOWN" },
	{ WM_SYSKEYUP,			"WM_SYSKEYUP" },
	{ WM_SYSCHAR,			"WM_SYSCHAR" },
	{ WM_UNICHAR,			"WM_UNICHAR" },
	{ WM_COMMAND,			"WM_COMMAND" },
	{ WM_NOTIFY,			"WM_NOTIFY" },
	{ WM_NEXTDLGCTL,			"WM_NEXTDLGCTL" },
	{ WM_MOUSEACTIVATE,		"WM_MOUSEACTIVATE" },
	{ WM_CANCELMODE,			"WM_CANCELMODE" },
	{ WM_CAPTURECHANGED,		"WM_CAPTURECHANGED" },
	{ WM_MOUSELEAVE,			"WM_MOUSELEAVE" },
	{ WM_DROPFILES,			"WM_DROPFILES" },
	{ WM_DPICHANGED,			"WM_DPICHANGED" },
	{ WM_DISPLAYCHANGE,		"WM_DISPLAYCHANGE" },
	{ WM_SETTINGCHANGE,		"WM_SETTINGCHANGE" },
	{ WM_WINDOWPOSCHANGING,		"WM_WINDOWPOSCHANGING" },
	{ WM_WINDOWPOSCHANGED,		"WM_WINDOWPOSCHANGED" },
	{ WM_NCCREATE,			"WM_NCCREATE" },
	{ WM_NCCALCSIZE,			"WM_NCCALCSIZE" },
	{ WM_PRINT,			"WM_PRINT" },
	{ WM_PRINTCLIENT,		"WM_PRINTCLIENT" },
	//NOTE: the ones this window actually produces, found with the probe's own
	//NOTE: first run — a log full of msg_0x0133 tells you nothing.
	{ WM_SHOWWINDOW,		"WM_SHOWWINDOW" },
	{ WM_ACTIVATEAPP,		"WM_ACTIVATEAPP" },
	{ WM_GETMINMAXINFO,		"WM_GETMINMAXINFO" },
	{ WM_DRAWITEM,			"WM_DRAWITEM" },
	{ WM_MEASUREITEM,		"WM_MEASUREITEM" },
	{ WM_GETOBJECT,			"WM_GETOBJECT" },
	{ WM_NOTIFYFORMAT,		"WM_NOTIFYFORMAT" },
	{ WM_STYLECHANGING,		"WM_STYLECHANGING" },
	{ WM_STYLECHANGED,		"WM_STYLECHANGED" },
	{ WM_GETICON,			"WM_GETICON" },
	{ WM_NCDESTROY,			"WM_NCDESTROY" },
	{ WM_INITDIALOG,		"WM_INITDIALOG" },
	{ WM_MENUSELECT,		"WM_MENUSELECT" },
	{ WM_CHANGEUISTATE,		"WM_CHANGEUISTATE" },
	{ WM_UPDATEUISTATE,		"WM_UPDATEUISTATE" },
	{ WM_QUERYUISTATE,		"WM_QUERYUISTATE" },
	{ WM_CTLCOLORMSGBOX,		"WM_CTLCOLORMSGBOX" },
	{ WM_CTLCOLOREDIT,		"WM_CTLCOLOREDIT" },
	{ WM_CTLCOLORLISTBOX,		"WM_CTLCOLORLISTBOX" },
	{ WM_CTLCOLORBTN,		"WM_CTLCOLORBTN" },
	{ WM_CTLCOLORDLG,		"WM_CTLCOLORDLG" },
	{ WM_CTLCOLORSCROLLBAR,		"WM_CTLCOLORSCROLLBAR" },
	{ WM_CTLCOLORSTATIC,		"WM_CTLCOLORSTATIC" },
	{ WM_PARENTNOTIFY,		"WM_PARENTNOTIFY" },
	{ WM_SIZING,			"WM_SIZING" },
	{ WM_MOVING,			"WM_MOVING" },
	{ WM_IME_SETCONTEXT,		"WM_IME_SETCONTEXT" },
	{ WM_IME_NOTIFY,		"WM_IME_NOTIFY" },
	{ WM_IME_CHAR,			"WM_IME_CHAR" },
	{ WM_DWMCOMPOSITIONCHANGED,	"WM_DWMCOMPOSITIONCHANGED" },
	{ WM_DWMNCRENDERINGCHANGED,	"WM_DWMNCRENDERINGCHANGED" },
};

const char*
msglog_msgname (UINT msg)
{
	for (unsigned i = 0; i < sizeof msglog_names / sizeof *msglog_names; i++)
		if (msglog_names[i].msg == msg) return msglog_names[i].name;
	return NULL;
}

// A few virtual keys by name; the rest by number.
struct msglog_vk {
	WORD vk;
	const char* name;
};

static const struct msglog_vk msglog_vks[] = {
	{ VK_BACK, "VK_BACK" },		{ VK_TAB, "VK_TAB" },
	{ VK_RETURN, "VK_RETURN" },	{ VK_SHIFT, "VK_SHIFT" },
	{ VK_CONTROL, "VK_CONTROL" },	{ VK_MENU, "VK_MENU" },
	{ VK_ESCAPE, "VK_ESCAPE" },	{ VK_SPACE, "VK_SPACE" },
	{ VK_LEFT, "VK_LEFT" },		{ VK_UP, "VK_UP" },
	{ VK_RIGHT, "VK_RIGHT" },	{ VK_DOWN, "VK_DOWN" },
	{ VK_HOME, "VK_HOME" },		{ VK_END, "VK_END" },
	{ VK_PRIOR, "VK_PRIOR" },	{ VK_NEXT, "VK_NEXT" },
	{ VK_INSERT, "VK_INSERT" },	{ VK_DELETE, "VK_DELETE" },
	{ VK_LWIN, "VK_LWIN" },		{ 0x41, "VK_A" },
	{ VK_F1, "VK_F1" },		{ VK_F12, "VK_F12" },
};

static const char*
msglog_vk_name (WORD vk)
{
	for (unsigned i = 0; i < sizeof msglog_vks / sizeof *msglog_vks; i++)
		if (msglog_vks[i].vk == vk) return msglog_vks[i].name;
	return NULL;
}

// The mouse-button masks, for the same reason.
static const char*
msglog_mk_name (WPARAM wp)
{
	static char buf[96];
	const char* sep = "";
	buf[0] = 0;
	if (wp & MK_LBUTTON)	{ strcat (buf, sep); sep = "|"; strcat (buf, "MK_LBUTTON"); }
	if (wp & MK_RBUTTON)	{ strcat (buf, sep); sep = "|"; strcat (buf, "MK_RBUTTON"); }
	if (wp & MK_SHIFT)	{ strcat (buf, sep); sep = "|"; strcat (buf, "MK_SHIFT"); }
	if (wp & MK_CONTROL)	{ strcat (buf, sep); sep = "|"; strcat (buf, "MK_CONTROL"); }
	if (wp & MK_MBUTTON)	{ strcat (buf, sep); sep = "|"; strcat (buf, "MK_MBUTTON"); }
	if (wp & MK_XBUTTON1)	{ strcat (buf, sep); sep = "|"; strcat (buf, "MK_XBUTTON1"); }
	if (wp & MK_XBUTTON2)	{ strcat (buf, sep); sep = "|"; strcat (buf, "MK_XBUTTON2"); }
	return buf[0] ? buf : "none";
}


//
//	target naming and the control table
//

struct msglog_ctrl {
	int id;
	const char* tag;
};

static const struct msglog_ctrl msglog_ctrls[] = {
	{ MSGLOG_ID_BUTTON, "button" },
	{ MSGLOG_ID_EDIT,	  "edit" },
	{ MSGLOG_ID_SLIDER, "slider" },
	{ MSGLOG_ID_LIST,	  "list" },
	{ MSGLOG_ID_CHECK,  "check" },
	{ MSGLOG_ID_COMBO,  "combo" },
};

static const char*
msglog_ctrl_tag (int id)
{
	for (unsigned i = 0; i < sizeof msglog_ctrls / sizeof *msglog_ctrls; i++)
		if (msglog_ctrls[i].id == id) return msglog_ctrls[i].tag;
	return NULL;
}

// "top", or "edit#102" for a control we know: the destination of a message is
// half of what an out-of-spec message gets wrong.
static void
msglog_target (HWND hwnd, HWND top, char* buf, size_t cap)
{
	if (!hwnd || hwnd == top) {
		_snprintf_s (buf, cap, _TRUNCATE, "top");
		return;
	}
	int id = (int) GetDlgCtrlID (hwnd);
	const char* tag = msglog_ctrl_tag (id);
	wchar_t wcls[64];
	char cls[128] = { 0 };
	int ncls = GetClassNameW (hwnd, wcls, (int) (sizeof wcls / sizeof wcls[0] - 1));
	WideCharToMultiByte (CP_UTF8, 0, wcls, ncls, cls, (int) sizeof cls, NULL, NULL);
	_snprintf_s (buf, cap, _TRUNCATE, "%s#%d", tag ? tag : (cls[0] ? cls : "?"), id);
}


//
//	the checks
//

// A client mouse message's lParam is a point in the *receiving window's* client
// space. Outside that rect means the sender mixed coordinate spaces — screen
// coordinates, or a frame point posted as a client click.
static void
msglog_check_client_point (HWND hwnd, int x, int y)
{
	RECT rc;
	GetClientRect (hwnd, &rc);
	if (x >= 0 && y >= 0 && x <= rc.right && y <= rc.bottom) return;
	msglog_warn ("client point (%d,%d) is outside the client rect %dx%d "
		     "(wrong coordinate space, or a frame point posted as a client click)",
		     x, y, rc.right, rc.bottom);
}

// A non-client message's lParam is a point in *screen* space: it must land on
// the virtual screen, and a point inside the window's own client rect is not a
// frame point at all.
static void
msglog_check_nc_point (HWND hwnd, int x, int y)
{
	RECT rc;
	GetClientRect (hwnd, &rc);
	MapWindowPoints (hwnd, NULL, (POINT*) &rc, 2);
	POINT p = { x, y };
	if (PtInRect (&rc, p)) {
		msglog_warn ("non-client message with the point (%d,%d) inside the client "
			     "rect: the sender hit-tested the wrong area", x, y);
		return;
	}
	if (x >= GetSystemMetrics (SM_XVIRTUALSCREEN) &&
	    x <  GetSystemMetrics (SM_XVIRTUALSCREEN) + GetSystemMetrics (SM_CXVIRTUALSCREEN) &&
	    y >= GetSystemMetrics (SM_YVIRTUALSCREEN) &&
	    y <  GetSystemMetrics (SM_YVIRTUALSCREEN) + GetSystemMetrics (SM_CYVIRTUALSCREEN))
		return;
	msglog_warn ("non-client point (%d,%d) is off the virtual screen", x, y);
}

// The wParam of a non-client message is the hit code the sender thinks the point
// is. HTCLIENT there means it hit-tested into the client area and still posted a
// non-client message.
static void
msglog_check_hit_code (WPARAM wp)
{
	switch ((int) wp) {
	case 1:	// HTCLIENT
		msglog_warn ("non-client message carries HTCLIENT (1): the point is in "
			      "the client area");
		return;
	case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9:
	case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17:
	case 18: case 20:
		return;			// the standard vocabulary
	}
	msglog_warn ("non-client message carries hit code %ld, outside the standard "
		     "HT* vocabulary", (long) wp);
}

// Wheel deltas come in units of WHEEL_DELTA; anything else is a made-up number.
static void
msglog_check_wheel (WPARAM wp)
{
	int delta = GET_WHEEL_DELTA_WPARAM (wp);
	if (delta % WHEEL_DELTA)
		msglog_warn ("wheel delta %d is not a multiple of WHEEL_DELTA (%d)",
			     delta, WHEEL_DELTA);
}

// Keyboard lParam: repeat count, scan code, context/extended flag. A zero scan
// code means the message was posted rather than typed — legal, but worth seeing,
// because apps that read the scan code behave differently.
static void
msglog_check_key (UINT msg, LPARAM lp)
{
	unsigned repeat = (unsigned) (lp & 0xFFFF);
	unsigned scan = (unsigned) ((lp >> 16) & 0xFF);
	unsigned ctx = (unsigned) ((lp >> 24) & 0xFF);
	if (!scan && !ctx && msg != WM_KEYUP)
		msglog_warn ("%s carries scan code 0 and no context flag: posted, not "
			     "typed (apps reading the scan code see nothing)",
			     msglog_msgname (msg));
	if (repeat > 0x1FF)
		msglog_warn ("%s repeat count %u is out of range",
			     msglog_msgname (msg), repeat);
}

// WM_CHAR carries a UTF-16 code unit. C1 controls and surrogate halves arriving
// here mean the sender translated the wrong way.
static void
msglog_check_char (WPARAM wp)
{
	unsigned c = (unsigned) wp;
	if (c >= 0x80 && c <= 0x9F) {
		msglog_warn ("WM_CHAR 0x%04X is a C1 control: a byte was passed through "
			     "as if it were text", c);
		return;
	}
	if (c >= 0xD800 && c <= 0xDFFF) {
		msglog_warn ("WM_CHAR 0x%04X is a surrogate half: WM_UNICHAR or a pair "
			     "was expected", c);
		return;
	}
	if (c < 0x20 && c != 0x07 && c != 0x08 && c != 0x09 && c != 0x0D && c != 0x1B)
		msglog_warn ("WM_CHAR 0x%04X is a control character outside the usual set", c);
}


//
//	the log line
//

// One line per message: sequence, time, destination, message, parameters decoded
// for their kind, and WARN when a check above had something to say.
static void
msglog_log (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	HWND top = GetAncestor (hwnd, GA_ROOT);
	if (!top) top = hwnd;
	msglog_seq++;
	msglog_count (msg);
	unsigned warns_before = msglog_warns;

	const char* name = msglog_msgname (msg);
	char namebuf[32];
	if (!name) {
		_snprintf_s (namebuf, sizeof namebuf, _TRUNCATE, "msg_0x%04X", msg);
		name = namebuf;
	}
	char target[96];
	msglog_target (hwnd, top, target, sizeof target);
	_snprintf_s (msglog_cur, sizeof msglog_cur, _TRUNCATE,
		     "[%06u] %s %s", msglog_seq, target, name);

	char extra[512] = { 0 };
	switch (msg) {
	case WM_MOUSEMOVE:
	case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
	case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
	case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: {
		int x = GET_X_LPARAM (lp), y = GET_Y_LPARAM (lp);
		_snprintf_s (extra, sizeof extra, _TRUNCATE,
			     "lp=(%d,%d) client-space masks=%s", x, y, msglog_mk_name (wp));
		msglog_check_client_point (hwnd, x, y);
		break;
	}
	case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
		int x = GET_X_LPARAM (lp), y = GET_Y_LPARAM (lp);
		_snprintf_s (extra, sizeof extra, _TRUNCATE,
			     "lp=(%d,%d) delta=%d (%+d notches) masks=%s",
			     x, y, GET_WHEEL_DELTA_WPARAM (wp),
			     GET_WHEEL_DELTA_WPARAM (wp) / WHEEL_DELTA, msglog_mk_name (wp));
		msglog_check_wheel (wp);
		msglog_check_client_point (hwnd, x, y);
		break;
	}
	case WM_NCMOUSEMOVE: case WM_NCMOUSELEAVE:
	case WM_NCLBUTTONDOWN: case WM_NCLBUTTONUP: case WM_NCLBUTTONDBLCLK:
	case WM_NCRBUTTONDOWN: case WM_NCRBUTTONUP:
	case WM_NCMBUTTONDOWN: case WM_NCMBUTTONUP: {
		int x = GET_X_LPARAM (lp), y = GET_Y_LPARAM (lp);
		_snprintf_s (extra, sizeof extra, _TRUNCATE,
			     "lp=(%d,%d) screen-space hit=%ld masks=%s",
			     x, y, (long) wp, msglog_mk_name ((WPARAM) lp));
		msglog_check_nc_point (hwnd, x, y);
		msglog_check_hit_code (wp);
		break;
	}
	case WM_NCHITTEST: {
		int x = GET_X_LPARAM (lp), y = GET_Y_LPARAM (lp);
		_snprintf_s (extra, sizeof extra, _TRUNCATE,
			     "lp=(%d,%d) screen-space, answers hit=%ld", x, y, (long) wp);
		break;
	}
	case WM_CONTEXTMENU: {
		int x = GET_X_LPARAM (lp), y = GET_Y_LPARAM (lp);
		if (x == -1 && y == -1)
			_snprintf_s (extra, sizeof extra, _TRUNCATE,
				     "lp=(-1,-1) keyboard-initiated");
		else {
			_snprintf_s (extra, sizeof extra, _TRUNCATE,
				     "lp=(%d,%d) screen-space", x, y);
			if (x < GetSystemMetrics (SM_XVIRTUALSCREEN) ||
			    y < GetSystemMetrics (SM_YVIRTUALSCREEN))
				msglog_warn ("WM_CONTEXTMENU point (%d,%d) is off the "
					      "virtual screen", x, y);
		}
		break;
	}
	case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: {
		const char* vn = msglog_vk_name ((WORD) wp);
		char vkb[32];
		if (!vn) {
			_snprintf_s (vkb, sizeof vkb, _TRUNCATE, "0x%04X", (unsigned) wp);
			vn = vkb;
		}
		_snprintf_s (extra, sizeof extra, _TRUNCATE,
			     "wp=%s repeat=%u scan=0x%02X ctx=0x%02X", vn,
			     (unsigned) (lp & 0xFFFF), (unsigned) ((lp >> 16) & 0xFF),
			     (unsigned) ((lp >> 24) & 0xFF));
		msglog_check_key (msg, lp);
		break;
	}
	case WM_CHAR: case WM_SYSCHAR: case WM_DEADCHAR: {
		unsigned c = (unsigned) wp;
		char ch[2] = { 0, 0 };
		if (c >= 0x20 && c < 0x7F) ch[0] = (char) c;
		_snprintf_s (extra, sizeof extra, _TRUNCATE,
			     "wp=0x%04X '%s' lp=0x%08X (repeat=%u scan=0x%02X ctx=0x%02X)",
			     c, ch, (unsigned) lp, (unsigned) (lp & 0xFFFF),
			     (unsigned) ((lp >> 16) & 0xFF), (unsigned) ((lp >> 24) & 0xFF));
		msglog_check_char (wp);
		break;
	}
	case WM_UNICHAR:
		_snprintf_s (extra, sizeof extra, _TRUNCATE, "wp=0x%04X", (unsigned) wp);
		break;
	case WM_COMMAND: {
		int id = (int) (short) LOWORD (wp);
		unsigned notif = (unsigned) HIWORD (wp);
		HWND src = (HWND) lp;
		char srctarget[96];
		msglog_target (src, top, srctarget, sizeof srctarget);
		_snprintf_s (extra, sizeof extra, _TRUNCATE,
			     "id=%d notification=%u source=%s", id, notif, srctarget);
		if (src && src != top && src != hwnd && !msglog_ctrl_tag (id))
			msglog_warn ("WM_COMMAND id=%d came from %s, which is not one of "
				      "our controls", id, srctarget);
		break;
	}
	case WM_NOTIFY: {
		NMHDR* hdr = (NMHDR*) lp;
		if (hdr && (HWND) hdr->hwndFrom) {
			char srctarget[96];
			msglog_target (hdr->hwndFrom, top, srctarget, sizeof srctarget);
			_snprintf_s (extra, sizeof extra, _TRUNCATE,
				     "idFrom=%d code=0x%04X source=%s",
				     (int) hdr->idFrom, (unsigned) hdr->code, srctarget);
			if (!msglog_ctrl_tag ((int) hdr->idFrom))
				msglog_warn ("WM_NOTIFY idFrom=%d is not one of our controls",
					      (int) hdr->idFrom);
		} else
			_snprintf_s (extra, sizeof extra, _TRUNCATE, "lp=0x%llX",
				     (unsigned long long) (uintptr_t) lp);
		break;
	}
	case WM_HSCROLL: case WM_VSCROLL: {
		static const char* codes[] = {
			"SB_LINEUP", "SB_LINELEFT", "SB_LINEDOWN", "SB_LINEDOWN",
			"SB_PAGEUP", "SB_PAGELEFT", "SB_PAGEDOWN", "SB_PAGEDOWN",
			"SB_THUMBTRACK", "SB_THUMBPOSITION", "SB_ENDSCROLL", "SB_ENDSCROLL",
		};
		unsigned code = (unsigned) LOWORD (wp);
		char srctarget[96];
		msglog_target ((HWND) lp, top, srctarget, sizeof srctarget);
		_snprintf_s (extra, sizeof extra, _TRUNCATE, "code=%s (%u) source=%s",
			     code < 12 ? codes[code] : "?", code, srctarget);
		break;
	}
	case WM_SETFOCUS: case WM_KILLFOCUS:
		_snprintf_s (extra, sizeof extra, _TRUNCATE, "lp (previous focus) = %p",
			     (void*) lp);
		break;
	case WM_ACTIVATE:
		_snprintf_s (extra, sizeof extra, _TRUNCATE,
			     "state=%ld (0=inactive 1=active 2=clickactive) deactivated=%p",
			     (long) LOWORD (wp), (void*) (uintptr_t) HIWORD (wp));
		break;
	case WM_NCACTIVATE:
		_snprintf_s (extra, sizeof extra, _TRUNCATE, "wparam=%ld (active paint)",
			     (long) wp);
		break;
	case WM_SYSCOMMAND:
		_snprintf_s (extra, sizeof extra, _TRUNCATE, "command=0x%04X lp=(%d,%d)",
			     (unsigned) wp, GET_X_LPARAM (lp), GET_Y_LPARAM (lp));
		break;
	case WM_CAPTURECHANGED:
		_snprintf_s (extra, sizeof extra, _TRUNCATE, "lost capture from %p",
			     (void*) lp);
		break;
	default:
		_snprintf_s (extra, sizeof extra, _TRUNCATE, "wp=0x%llX lp=0x%llX",
			     (unsigned long long) wp, (unsigned long long) (uintptr_t) lp);
		break;
	}

	ULONGLONG now = msglog_ms ();
	ULONGLONG gap = msglog_last_ms ? now - msglog_last_ms : 0;
	//NOTE: the rhythm, kept per kind: hover, press, typing. The gaps between
	//NOTE: unrelated messages say nothing; these say what a hand does.
	switch (msg) {
	case WM_MOUSEMOVE: case WM_MOUSELEAVE:
		if (msglog_prev_move) msglog_stat_add (MSGLOG_ST_MOVE, now - msglog_prev_move);
		msglog_prev_move = now;
		break;
	case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
		msglog_press_at = now;
		msglog_presses++;
		//NOTE: a posted press finds no physical button down; a real one does.
		if (!(GetAsyncKeyState (VK_LBUTTON) & 0x8000)
		    && !(GetAsyncKeyState (VK_RBUTTON) & 0x8000)
		    && !(GetAsyncKeyState (VK_MBUTTON) & 0x8000))
			msglog_presses_nophys++;
		break;
	case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
		if (msglog_press_at) {
			msglog_stat_add (MSGLOG_ST_PRESS, now - msglog_press_at);
			msglog_press_at = 0;
		}
		break;
	case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_CHAR: case WM_SYSCHAR:
		if (msglog_prev_key) msglog_stat_add (MSGLOG_ST_KEY, now - msglog_prev_key);
		msglog_prev_key = now;
		break;
	default:
		break;
	}
	msglog_last_ms = now;

	bool warned = msglog_warns > warns_before;
	char clock[24];
	msglog_clock (clock, sizeof clock);
	const char* phys = msglog_phys (msg, wp);
	msglog_emit ("msglog[%06u] %s +%6llums d=%5llums %-11s %s(0x%04X) %s%s%s",
		     msglog_seq, clock, now, gap, target, name, msg, extra, phys,
		     warned ? "  <<WARN" : "");
}


//
//	the window
//

// Children are subclassed so their own messages are logged too: whether a click
// reached the edit or landed on the parent is the question a destination check
// has to answer. The swap is the classic GWLP_WNDPROC one, not
// SetWindowSubclass: this MinGW's commctrl.h declares DefSubclassProc with four
// arguments, which the real one does not have.
struct msglog_sub {
	HWND hwnd;
	WNDPROC orig;
};

static struct msglog_sub msglog_subs[16];
static unsigned msglog_subs_n;

static LRESULT CALLBACK
msglog_child_proc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	msglog_log (hwnd, msg, wp, lp);
	for (unsigned i = 0; i < msglog_subs_n; i++)
		if (msglog_subs[i].hwnd == hwnd)
			return CallWindowProcW (msglog_subs[i].orig, hwnd, msg, wp, lp);
	return DefWindowProcW (hwnd, msg, wp, lp);
}

static void
msglog_subclass (HWND h)
{
	WNDPROC orig = (WNDPROC) SetWindowLongPtrW (h, GWLP_WNDPROC,
						    (LONG_PTR) msglog_child_proc);
	if (orig && msglog_subs_n < 16) {
		msglog_subs[msglog_subs_n].hwnd = h;
		msglog_subs[msglog_subs_n].orig = orig;
		msglog_subs_n++;
	}
}

static void
msglog_subclass_children (HWND top)
{
	INITCOMMONCONTROLSEX icc = { 0 };
	icc.dwSize = sizeof icc;
	icc.dwICC = ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES;
	InitCommonControlsEx (&icc);

	HINSTANCE hinst = (HINSTANCE) GetWindowLongPtrW (top, GWLP_HINSTANCE);
	HFONT font = (HFONT) GetStockObject (DEFAULT_GUI_FONT);

	struct {
		const wchar_t* cls;
		int id;
		const wchar_t* text;
		DWORD style;
		int x, y, w, h;
		DWORD ex;
	} ctrls[] = {
		{ L"BUTTON", MSGLOG_ID_BUTTON, L"&Button",
		  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 24, 24, 120, 28, 0 },
		{ L"EDIT", MSGLOG_ID_EDIT, L"type here",
		  WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL,
		  24, 64, 240, 24, 0 },
		{ TRACKBAR_CLASSW, MSGLOG_ID_SLIDER, NULL,
		  WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_AUTOTICKS | TBS_BOTTOM,
		  24, 104, 300, 60, 0 },
		{ L"LISTBOX", MSGLOG_ID_LIST, NULL,
		  WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | LBS_NOTIFY | LBS_HASSTRINGS,
		  24, 176, 160, 90, 0 },
		{ L"BUTTON", MSGLOG_ID_CHECK, L"a &check",
		  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 200, 180, 120, 24, 0 },
		{ L"COMBOBOX", MSGLOG_ID_COMBO, NULL,
		  WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
		  200, 216, 140, 200, 0 },
	};

	for (unsigned i = 0; i < sizeof ctrls / sizeof *ctrls; i++) {
		HWND h = CreateWindowExW (ctrls[i].ex, ctrls[i].cls,
					  ctrls[i].text ? ctrls[i].text : L"",
					  ctrls[i].style, ctrls[i].x, ctrls[i].y,
					  ctrls[i].w, ctrls[i].h, top,
					  (HMENU) (intptr_t) ctrls[i].id, hinst, NULL);
		if (!h) continue;
		if (font) SendMessageW (h, WM_SETFONT, (WPARAM) font, TRUE);
		msglog_subclass (h);
	}

	// list items and combo entries, so clicking one has something to select
	HWND list = GetDlgItem (top, MSGLOG_ID_LIST);
	if (list)
		for (int i = 0; i < 4; i++) {
			wchar_t item[32];
			_snwprintf_s (item, 32, _TRUNCATE, L"item %d", i);
			SendMessageW (list, LB_ADDSTRING, 0, (LPARAM) item);
		}
	HWND combo = GetDlgItem (top, MSGLOG_ID_COMBO);
	if (combo)
		for (int i = 0; i < 3; i++) {
			wchar_t item[32];
			_snwprintf_s (item, 32, _TRUNCATE, L"choice %d", i);
			SendMessageW (combo, CB_ADDSTRING, 0, (LPARAM) item);
		}
}

static LRESULT CALLBACK
msglog_wndproc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_CREATE:
		msglog_subclass_children (hwnd);
		break;
	case WM_DESTROY:
		PostQuitMessage (0);
		return 0;
	}
	msglog_log (hwnd, msg, wp, lp);
	return DefWindowProcW (hwnd, msg, wp, lp);
}

static void
msglog_summary (HWND hwnd)
{
	static const struct {
		int which;
		const char* name;
		const char* real;
	} stats[] = {
		{ MSGLOG_ST_MOVE,  "move to move",  "a hover arrives every 8-16 ms, "
						    "with jitter and repeats at the same point" },
		{ MSGLOG_ST_PRESS, "press to release", "a click is held 50-150 ms; a "
						       "drag keeps the button down for seconds" },
		{ MSGLOG_ST_KEY,   "key to key",    "typing is 50-200 ms between keys, "
						    "with repeats at a steady 30 ms" },
	};

	msglog_emit ("msglog: === summary: %u messages, %u warnings ===",
		     msglog_seq, msglog_warns);
	for (unsigned i = 0; i < msglog_counts_n; i++) {
		const char* name = msglog_msgname (msglog_counts[i].msg);
		char buf[32];
		if (!name) {
			_snprintf_s (buf, sizeof buf, _TRUNCATE, "msg_0x%04X",
				     msglog_counts[i].msg);
			name = buf;
		}
		msglog_emit ("msglog:   %-20s %u", name, msglog_counts[i].n);
	}

	msglog_emit ("msglog:   --- timing (compare a run driven by hand with one "
		     "driven by wintest) ---");
	for (unsigned i = 0; i < sizeof stats / sizeof *stats; i++) {
		const struct msglog_stat* s = &msglog_stats[stats[i].which];
		if (!s->n) {
			msglog_emit ("msglog:   %-18s none seen", stats[i].name);
			continue;
		}
		msglog_emit ("msglog:   %-18s n=%-4u min=%llums mean=%llums max=%llums"
			     "   (real: %s)",
			     stats[i].name, s->n, s->min, s->sum / s->n, s->max,
			     stats[i].real);
	}
	if (msglog_presses)
		msglog_emit ("msglog:   %-18s %u of %u presses had no physical button "
			     "or key state: posted, not injected",
			     "from the queue", msglog_presses_nophys, msglog_presses);
	else
		msglog_emit ("msglog:   %-18s no presses seen", "from the queue");

	if (!msglog_warns) {
		msglog_emit ("msglog:   no warnings: every message was in spec");
		(void) hwnd;
		return;
	}
	for (unsigned i = 0; i < msglog_warn_n; i++)
		msglog_emit ("msglog: WARN %s", msglog_warn_list[i]);
	if (msglog_warns > msglog_warn_n)
		msglog_emit ("msglog: WARN ... %u more not kept", msglog_warns - msglog_warn_n);
	(void) hwnd;
}


//
//	main
//

int
main (int argc, char** argv)
{
	msglog_t0 = GetTickCount64 ();
	for (int i = 1; i < argc; i++) {
		if (_strnicmp (argv[i], "--log=", 6) == 0) {
			//NOTE: CreateFileW, not fopen: the CRT's handle denies readers,
			//NOTE: and the whole point is to read the log while driving the
			//NOTE: window. Shared read too, so a reader can tail it.
			wchar_t wpath[MAX_PATH];
			if (!MultiByteToWideChar (CP_ACP, 0, argv[i] + 6, -1,
						  wpath, (int) (sizeof wpath / sizeof *wpath))) {
				fprintf (stderr, "msglog: bad path %s\n", argv[i] + 6);
				continue;
			}
			HANDLE hf = CreateFileW (wpath, GENERIC_WRITE,
						 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
						 OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
			if (hf == INVALID_HANDLE_VALUE) {
				fprintf (stderr, "msglog: cannot open %s (err %lu)\n",
					 argv[i] + 6, (unsigned long) GetLastError ());
				continue;
			}
			SetEndOfFile (hf);		// a fresh log, not an old one's tail
			int fd = _open_osfhandle ((intptr_t) hf, _O_WRONLY);
			if (fd < 0) {
				CloseHandle (hf);
				fprintf (stderr, "msglog: cannot attach a FILE* to %s\n",
					 argv[i] + 6);
				continue;
			}
			msglog_file = _fdopen (fd, "w");
			strncpy_s (msglog_logpath, sizeof msglog_logpath, argv[i] + 6,
				      _TRUNCATE);
		} else if (strcmp (argv[i], "--quiet") == 0)
			msglog_quiet = true;
	}

	//NOTE: no --log and no console — a probe started by double-clicking has no
	//NOTE: stderr to write to — so the log goes to %TEMP%\msglog.log, and the
	//NOTE: header says where.
	if (!msglog_file && !GetConsoleWindow ()) {
		//NOTE: W throughout: a profile with non-ASCII characters would have
		//NOTE the ANSI temp path narrow them to '?'.
		wchar_t wpath[MAX_PATH];
		if (GetTempPathW ((DWORD) (sizeof wpath / sizeof wpath[0]), wpath)) {
			wcsncat (wpath, L"msglog.log",
				 sizeof wpath / sizeof wpath[0] - wcslen (wpath) - 1);
			HANDLE hf = CreateFileW (wpath, GENERIC_WRITE,
						 FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
						 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
			int fd = hf == INVALID_HANDLE_VALUE ? -1
				 : _open_osfhandle ((intptr_t) hf, _O_WRONLY);
			if (fd >= 0) {
				msglog_file = _fdopen (fd, "w");
				char upath[2 * MAX_PATH];
				WideCharToMultiByte (CP_UTF8, 0, wpath, -1, upath,
						     (int) sizeof upath, NULL, NULL);
				strncpy_s (msglog_logpath, sizeof msglog_logpath, upath,
					      _TRUNCATE);
			}
		}
	}

	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = msglog_wndproc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.hCursor = LoadCursorW (NULL, MAKEINTRESOURCEW (32512));	//NOTE: IDC_ARROW
	wc.lpszClassName = L"msglog";
	RegisterClassW (&wc);

	HWND hwnd = CreateWindowExW (0, L"msglog",
				     L"msglog — message conformance probe",
				     WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
				     420, 340, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd) {
		fprintf (stderr, "msglog: CreateWindow failed (err %lu)\n",
			 (unsigned long) GetLastError ());
		return 1;
	}
	//NOTE: the header goes out before ShowWindow: creation and first-paint
	//NOTE: messages are delivered synchronously by CreateWindow, and without
	//NOTE: this they would all be logged above the line saying who is logging.
	RECT rc;
	GetClientRect (hwnd, &rc);
	msglog_emit ("msglog: pid=%lu top=0x%llX client=%dx%d dpi=%u "
		     "(%u%%); controls: button#%d edit#%d slider#%d list#%d check#%d "
		     "combo#%d",
		     (unsigned long) GetCurrentProcessId (),
		     (unsigned long long) (uintptr_t) hwnd,
		     rc.right, rc.bottom,
		     (unsigned) GetDpiForWindow (hwnd),
		     (unsigned) (GetDpiForWindow (hwnd) * 100 / USER_DEFAULT_SCREEN_DPI),
		     MSGLOG_ID_BUTTON, MSGLOG_ID_EDIT, MSGLOG_ID_SLIDER,
		     MSGLOG_ID_LIST, MSGLOG_ID_CHECK, MSGLOG_ID_COMBO);
	msglog_emit ("msglog: client mouse messages carry client-space points, "
		     "non-client ones screen-space points; anything else is a WARN");
	if (msglog_logpath[0])
		msglog_emit ("msglog: log=%s; columns are [seq] wall-clock +ms-since-start "
			     "d=ms-since-the-previous-message target msg(params) phys=state",
			     msglog_logpath);
	ShowWindow (hwnd, SW_SHOW);
	UpdateWindow (hwnd);

	MSG msg;
	for (;;) {
		if (!GetMessageW (&msg, NULL, 0, 0)) break;
		TranslateMessage (&msg);
		DispatchMessageW (&msg);
	}
	msglog_summary (hwnd);
	if (msglog_file) fclose (msglog_file);
	return 0;
}
