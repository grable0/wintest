// drv.c — driver for the standard-dialog smoke test.
//
// Starts wintest.exe, launches dialogsmoke.exe (which opens the Win32 common
// dialogs one modal at a time), and drives every dialog through the whole
// interacting tool surface — type_text, press_keys, mouse_click, mouse_drag,
// mouse_move, mouse_scroll, uia_action, send_message, set_window_rect — then
// checks the RESULT line the app recorded: what was pressed is what came back.
//
// Usage: drv.exe [-e wintest.exe] [-a dialogsmoke.exe] [-d desktop] [-m mode]
//   -m save|open|color|font|message|all (default all, in sequence)
//
// Exits 0 when every dialog passed, 1 otherwise. Never run dialogsmoke.exe
// directly: it opens its dialogs on whatever desktop it lands on.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <getopt.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


//
//	logging and failure
//

static HANDLE g_srv = NULL;
static bool g_done = false;
static int g_nfail;
static volatile LONG g_activity;	// bumped on every pipe event

static DWORD WINAPI
watchdog (void* arg)
{
	(void) arg;
	//NOTE: tick-based, not count-based: a count comparison reads 0 == 0 on the
	//NOTE: first pass before any activity and kills a healthy server.
	LONG seen = 0;
	ULONGLONG last = GetTickCount64 ();
	while (!g_done) {
		Sleep (1000);
		if (g_done) break;
		LONG now = g_activity;
		if (now != seen) { seen = now; last = GetTickCount64 (); continue; }
		if (GetTickCount64 () - last > 90000) {
			fprintf (stderr, "drv: WATCHDOG: no pipe activity for 90s; killing the server\n");
			fflush (stderr);
			if (g_srv) TerminateProcess (g_srv, 1);
			break;
		}
	}
	return 0;
}

static void
note (const char* fmt, ...)
{
	va_list ap;
	fprintf (stdout, "drv: ");
	va_start (ap, fmt);
	vfprintf (stdout, fmt, ap);
	va_end (ap);
	fputc ('\n', stdout);
	fflush (stdout);
}

static void
fail (const char* fmt, ...) __attribute__ ((format (printf, 1, 2)));

static void
fail (const char* fmt, ...)
{
	va_list ap;
	fprintf (stderr, "drv: FAILED: ");
	va_start (ap, fmt);
	vfprintf (stderr, fmt, ap);
	va_end (ap);
	fputc ('\n', stderr);
	g_nfail++;
}

static void
die (const char* fmt, ...) __attribute__ ((noreturn, format (printf, 1, 2)));

static void
die (const char* fmt, ...)
{
	fflush (stdout);
	va_list ap;
	fprintf (stderr, "drv: FATAL: ");
	va_start (ap, fmt);
	vfprintf (stderr, fmt, ap);
	va_end (ap);
	fputc ('\n', stderr);
	if (g_srv && WaitForSingleObject (g_srv, 1000) == WAIT_TIMEOUT)
		TerminateProcess (g_srv, 1);
	exit (1);
}

static void*
xmalloc (size_t n)
{
	void* p = malloc (n);
	if (!p) die ("out of memory");
	return p;
}

static char*
xfmt (const char* fmt, ...)
{
	va_list ap;
	va_start (ap, fmt);
	int n = vsnprintf (NULL, 0, fmt, ap);
	va_end (ap);
	if (n < 0) die ("vsnprintf sizing failed");
	char* buf = xmalloc ((size_t) n + 1);
	va_start (ap, fmt);
	vsnprintf (buf, (size_t) n + 1, fmt, ap);
	va_end (ap);
	return buf;
}


//
//	JSON-RPC over the server's stdio pipes
//

struct sess {
	HANDLE to_srv;
	HANDLE from_srv;
	long id;
};

static char*
recv_line (struct sess* s)
{
	size_t cap = 64 << 10, len = 0;
	char* buf = xmalloc (cap);
	for (;;) {
		if (len + 1 >= cap) {
			if (cap >= ((size_t) 256 << 20))
				die ("response line exceeds 256 MiB");
			cap *= 2;
			buf = realloc (buf, cap);
			if (!buf) die ("out of memory");
		}
		DWORD got = 0;
		if (!ReadFile (s->from_srv, buf + len, (DWORD) (cap - len - 1), &got, NULL))
			die ("ReadFile failed (err %lu)", (unsigned long) GetLastError ());
		if (!got) { free (buf); return NULL; }
		InterlockedIncrement (&g_activity);
		len += got;
		buf[len] = '\0';
		if (got && buf[len - 1] == '\n') break;
	}
	if (len && buf[len - 1] == '\n') buf[len - 1] = '\0';
	return buf;
}

static void
send_line (struct sess* s, const char* line)
{
	size_t n = strlen (line);
	char* buf = xmalloc (n + 2);
	memcpy (buf, line, n);
	buf[n] = '\n';
	buf[n + 1] = '\0';
	DWORD sent = 0;
	if (!WriteFile (s->to_srv, buf, (DWORD) (n + 1), &sent, NULL)
	    || sent != (DWORD) (n + 1))
		die ("WriteFile failed (err %lu)", (unsigned long) GetLastError ());
	free (buf);
}

static char*
rpc (struct sess* s, const char* method, const char* params)
{
	note ("-> %s", method);
	char* req = params
		 ? xfmt ("{\"jsonrpc\":\"2.0\",\"id\":%ld,\"method\":\"%s\",\"params\":%s}",
			s->id++, method, params)
		 : xfmt ("{\"jsonrpc\":\"2.0\",\"id\":%ld,\"method\":\"%s\"}", s->id++, method);
	send_line (s, req);
	free (req);
	return recv_line (s);
}

// Call a tool; die on a protocol-level error or a tool failure.
static char*
call_tool (struct sess* s, const char* name, const char* args)
{
	note ("-> tool %s %s", name, args);
	char* params = xfmt ("{\"name\":\"%s\",\"arguments\":%s}", name, args);
	char* resp = rpc (s, "tools/call", params);
	free (params);
	if (!resp) die ("server died answering %s", name);
	if (strstr (resp, "\"error\":"))
		die ("%s returned a protocol error: %.400s", name, resp);
	if (strstr (resp, "\"isError\":true"))
		die ("%s failed: %.600s", name, resp);
	return resp;
}

// Call a tool but tolerate a tool-level failure: returns the response (which
// carries "isError":true on failure) or NULL when the server died.
static char*
try_tool (struct sess* s, const char* name, const char* args)
{
	note ("-> tool %s %s", name, args);
	char* params = xfmt ("{\"name\":\"%s\",\"arguments\":%s}", name, args);
	char* resp = rpc (s, "tools/call", params);
	free (params);
	return resp;
}

static bool
resp_failed (const char* resp)
{
	return !resp || strstr (resp, "\"isError\":true") != NULL;
}


//
//	extraction helpers
//

static long long
find_num (const char* hay, const char* key)
{
	const char* p = strstr (hay, key);
	if (!p) return -1;
	p += strlen (key);
	char* end = NULL;
	long long v = strtoll (p, &end, 10);
	if (!end || end == p) return -1;
	return v;
}

// Every "text":"..." block of a response, unescaped, joined by newlines. Tool
// replies can carry several (get_output: a header line, then stdout, then
// stderr); the first block alone is not the whole answer.
static char*
extract_text (const char* resp)
{
	size_t cap = 256, len = 0;
	char* out = xmalloc (cap);
	out[0] = '\0';
	const char* p = resp;
	while ((p = strstr (p, "\"text\":\"")) != NULL) {
		p += strlen ("\"text\":\"");
		const char* q = p;
		for (; *q && *q != '"'; q++) {
			if (*q == '\\') q++;
			if (!*q) break;
		}
		size_t block = (size_t) (q - p) + 2;	// + newline + slack
		if (len + block + 1 > cap) {
			while (len + block + 1 > cap) cap *= 2;
			out = realloc (out, cap);
			if (!out) die ("out of memory");
		}
		out[len++] = '\n';
		for (; *p && *p != '"'; p++) {
			if (*p != '\\') { out[len++] = *p; continue; }
			p++;
			switch (*p) {
			case 'n':	out[len++] = '\n'; break;
			case 'r':	out[len++] = '\r'; break;
			case 't':	out[len++] = '\t'; break;
			case 'b':	out[len++] = '\b'; break;
			case 'f':	out[len++] = '\f'; break;
			case 'u': {	// NOTE: \uXXXX — keep Latin-1, flatten the rest to '?'
				unsigned v = 0;
				for (int i = 1; i <= 4 && p[i]; i++) {
					char c = p[i];
					v = v * 16 + (c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
				}
				p += 4;
				out[len++] = v < 0x80 ? (char) v : '?';
				break;
			}
			default:	out[len++] = *p; break;	// \" \\ \/ and anything else: literal
			}
		}
		if (*p == '"') p++;
	}
	out[len] = '\0';
	return out;
}

// "frame=X,Y WxH" / "rect=X,Y WxH"
static bool
parse_xywh (const char* hay, const char* key, int* x, int* y, int* w, int* h)
{
	const char* p = strstr (hay, key);
	if (!p) return false;
	return sscanf (p + strlen (key), "%d,%d %dx%d", x, y, w, h) == 4;
}

// Walk the unescaped text line by line; call fn on each line that carries a
// rect=. Stops at the first true fn returns.
static bool
for_each_rect_line (const char* text, bool (*fn) (const char* line, void* arg), void* arg)
{
	const char* line = text;
	while (line && *line) {
		const char* nl = strchr (line, '\n');
		size_t len = nl ? (size_t) (nl - line) : strlen (line);
		char* save = xmalloc (len + 1);
		memcpy (save, line, len);
		save[len] = '\0';
		bool stop = false;
		if (strstr (save, "rect=")) stop = fn (save, arg);
		free (save);
		if (stop) return true;
		if (!nl) break;
		line = nl + 1;
	}
	return false;
}

struct ctl_find {
	const char* kind;	// "edit", "button", "list_item", ...
	const char* name;	// NULL: any name
	int x, y, w, h;
};

static bool
ctl_line_cb (const char* line, void* arg)
{
	struct ctl_find* f = arg;
	char* needle = f->name ? xfmt ("%s name=\"%s", f->kind, f->name)
			       : xfmt ("%s name=", f->kind);
	bool hit = strstr (line, needle) && parse_xywh (line, "rect=", &f->x, &f->y, &f->w, &f->h);
	free (needle);
	if (hit && f->w <= 0) hit = false;	// zero-size elements are not clickable
	return hit;
}

static bool
find_ctl (const char* text, const char* kind, const char* name,
	  int* rx, int* ry, int* rw, int* rh)
{
	struct ctl_find f = { kind, name, 0, 0, 0, 0 };
	if (!for_each_rect_line (text, ctl_line_cb, &f)) return false;
	*rx = f.x; *ry = f.y; *rw = f.w; *rh = f.h;
	return true;
}

// The colour matrix in the Choose Color dialog: the largest empty-named rect
// that is not the window itself.
struct big_find { int x, y, w, h, best; };

static bool
big_line_cb (const char* line, void* arg)
{
	struct big_find* f = arg;
	if (strncmp (line, "window ", 7) == 0) return false;
	if (!strstr (line, "name=\"\"")) return false;
	int x, y, w, h;
	if (!parse_xywh (line, "rect=", &x, &y, &w, &h)) return false;
	int area = w * h;
	if (area > f->best) {
		f->best = area;
		f->x = x; f->y = y; f->w = w; f->h = h;
	}
	return false;	// keep scanning for the largest
}

static bool
find_color_matrix (const char* text, int* rx, int* ry, int* rw, int* rh)
{
	struct big_find f = { 0, 0, 0, 0, 0 };
	for_each_rect_line (text, big_line_cb, &f);
	if (f.best <= 0) return false;
	*rx = f.x; *ry = f.y; *rw = f.w; *rh = f.h;
	return true;
}


//
//	dialog bookkeeping and the tool-usage matrix
//

struct dlg {
	const char* name;	// the app's mode / RESULT tag
	const char* title;	// wait_for_window's title_contains
	const char* expect;	// the RESULT line must carry this
};

static const struct dlg ALL_DLGS[] = {
	{ "save",    "Save As",      "OK" },
	{ "open",    "Open",         "CANCEL" },
	{ "color",   "Color",        "OK" },
	{ "font",    "Font",         "OK" },
	{ "message", "Dialog Smoke", "OK" },
};
#define NDLGS ((int) (sizeof ALL_DLGS / sizeof *ALL_DLGS))

static int g_cur;			// index into ALL_DLGS of the dialog in flight
static char g_toollog[NDLGS][256];	// tools exercised per dialog

static void
used (const char* tool)
{
	if (g_cur < 0 || g_cur >= NDLGS) return;
	size_t cur = strlen (g_toollog[g_cur]);
	if (cur + strlen (tool) + 1 < sizeof g_toollog[0]) {
		memcpy (g_toollog[g_cur] + cur, tool, strlen (tool));
		cur += strlen (tool);
		g_toollog[g_cur][cur++] = ' ';
		g_toollog[g_cur][cur] = '\0';
	}
}

//NOTE: image pixels equal real pixels at this box's 100% scale; a scaled
//NOTE: desktop would need the screenshot's factor applied in img_pt too.
static int g_fx, g_fy;		// the dialog's frame origin, screen pixels

static void
img_pt (int rx, int ry, int rw, int rh, int* ix, int* iy)
{
	*ix = rx + rw / 2 - g_fx;
	*iy = ry + rh / 2 - g_fy;
}

// The OK-ish button rect for the mouse fallback steps; zero when not found.
static int g_btn_x, g_btn_y, g_btn_w, g_btn_h;

static char*
uia_text (struct sess* s, long hwnd)
{
	char* resp = call_tool (s, "uia_tree",
				xfmt ("{\"hwnd\":%ld,\"bounds\":1,\"max_depth\":8,"
				     "\"max_elements\":512}", hwnd));
	char* t = extract_text (resp);
	free (resp);
	return t;
}

static char*
describe (struct sess* s, long hwnd)
{
	char* resp = call_tool (s, "describe_window",
				xfmt ("{\"hwnd\":%ld,\"texts\":1}", hwnd));
	char* text = extract_text (resp);
	free (resp);
	int x, y, w, h;
	if (parse_xywh (text, "frame=", &x, &y, &w, &h)) {
		g_fx = x; g_fy = y;
	}
	used ("describe_window");
	return text;
}


//
//	shared inspection: every dialog gets the full read-only surface
//

static void
inspect (struct sess* s, long hwnd)
{
	char* dtxt = describe (s, hwnd);

	char* utxt = uia_text (s, hwnd);
	used ("uia_tree");
	free (utxt);

	char* resp = try_tool (s, "screenshot", xfmt ("{\"hwnd\":%ld}", hwnd));
	if (resp_failed (resp)) fail ("screenshot failed on %s", ALL_DLGS[g_cur].name);
	else used ("screenshot");
	free (resp);

	// hit_test, get_pixel and mouse_move at the window's own centre
	int fw = 0, fh = 0, fx = 0, fy = 0;
	parse_xywh (dtxt, "frame=", &fx, &fy, &fw, &fh);
	int cx = fw / 2, cy = fh / 2;
	resp = try_tool (s, "hit_test", xfmt ("{\"hwnd\":%ld,\"x\":%d,\"y\":%d}", hwnd, cx, cy));
	if (resp_failed (resp)) fail ("hit_test failed on %s", ALL_DLGS[g_cur].name);
	else used ("hit_test");
	free (resp);

	resp = try_tool (s, "get_pixel", xfmt ("{\"hwnd\":%ld,\"x\":%d,\"y\":%d}", hwnd, cx, cy));
	if (resp_failed (resp)) fail ("get_pixel failed on %s", ALL_DLGS[g_cur].name);
	else used ("get_pixel");
	free (resp);

	resp = try_tool (s, "mouse_move", xfmt ("{\"hwnd\":%ld,\"x\":%d,\"y\":%d}", hwnd, cx, cy));
	if (resp_failed (resp)) fail ("mouse_move failed on %s", ALL_DLGS[g_cur].name);
	else used ("mouse_move");
	free (resp);

	// set_window_rect: move the dialog, then re-read so every later coordinate
	// maps against the new origin.
	resp = try_tool (s, "set_window_rect", xfmt ("{\"hwnd\":%ld,\"x\":40,\"y\":40}", hwnd));
	if (resp_failed (resp))
		note ("set_window_rect refused on %s (fixed-position dialog?)",
		      ALL_DLGS[g_cur].name);
	else {
		used ("set_window_rect");
		Sleep (200);
		free (dtxt);
		dtxt = describe (s, hwnd);
	}
	free (dtxt);
}


//
//	close chains: try each method, stop when the window is gone
//

static bool
dialog_gone (struct sess* s, const char* title)
{
	char* resp = try_tool (s, "list_windows", "{}");
	if (!resp) return true;			// server gone: everything is gone
	if (strstr (resp, "\"isError\":true")) return true;
	char* text = extract_text (resp);
	char* needle = xfmt ("title=\"%s\"", title);
	bool gone = strstr (text, needle) == NULL;
	free (needle);
	free (text);
	free (resp);
	return gone;
}

struct step {
	const char* what;
	void (*fn) (struct sess*, long hwnd);
};

static void
st_send_idok (struct sess* s, long h)
{
	char* r = try_tool (s, "send_message",
			    xfmt ("{\"hwnd\":%ld,\"msg\":273,\"wparam\":1,\"lparam\":0}", h));
	free (r);
	used ("send_message");
}

static void
st_send_idcancel (struct sess* s, long h)
{
	char* r = try_tool (s, "send_message",
			    xfmt ("{\"hwnd\":%ld,\"msg\":273,\"wparam\":2,\"lparam\":0}", h));
	free (r);
	used ("send_message");
}

static void
st_press_enter (struct sess* s, long h)
{
	char* r = try_tool (s, "press_keys", xfmt ("{\"hwnd\":%ld,\"keys\":[\"enter\"]}", h));
	free (r);
	used ("press_keys");
}

static void
st_press_esc (struct sess* s, long h)
{
	char* r = try_tool (s, "press_keys", xfmt ("{\"hwnd\":%ld,\"keys\":[\"escape\"]}", h));
	free (r);
	used ("press_keys");
}

static void
st_mouse_ok (struct sess* s, long h)
{
	if (g_btn_w <= 0) {
		note ("no OK-button rect found; skipping the mouse close");
		return;
	}
	int ix, iy;
	img_pt (g_btn_x, g_btn_y, g_btn_w, g_btn_h, &ix, &iy);
	char* r = try_tool (s, "mouse_click", xfmt ("{\"hwnd\":%ld,\"x\":%d,\"y\":%d}", h, ix, iy));
	free (r);
	used ("mouse_click");
}

static void
st_uia_invoke_ok (struct sess* s, long h)
{
	char* r = try_tool (s, "uia_action",
			    xfmt ("{\"hwnd\":%ld,\"name\":\"OK\",\"pattern\":\"invoke\"}", h));
	free (r);
	used ("uia_action");
}

static void
run_close_chain (struct sess* s, long hwnd, const char* title,
		 const struct step* steps, int n)
{
	for (int i = 0; i < n; i++) {
		steps[i].fn (s, hwnd);
		Sleep (400);
		if (dialog_gone (s, title)) {
			note ("%s closed by %s", title, steps[i].what);
			return;
		}
		note ("%s did not close via %s; trying the next method", title, steps[i].what);
	}
	fail ("%s never closed (all %d methods tried)", title, n);
}


//
//	per-dialog interaction
//

// type_text into the dialog, verify it landed, click the field and retry if not.
static void
type_and_verify (struct sess* s, long hwnd, const char* text, const char* what)
{
	char* r = call_tool (s, "type_text",
			     xfmt ("{\"hwnd\":%ld,\"text\":\"%s\",\"mode\":1}", hwnd, text));
	free (r);
	used ("type_text");

	char* dtxt = describe (s, hwnd);
	if (strstr (dtxt, text)) {
		note ("%s: typed text landed (verified via describe_window)", what);
		free (dtxt);
		return;
	}
	free (dtxt);
	//NOTE: focus may sit elsewhere; click the first edit-looking control and
	//NOTE: type again — the click doubles as a mouse_click exercise.
	note ("%s: text not found after typing; clicking the field and retrying", what);
	char* utxt = uia_text (s, hwnd);
	int rx, ry, rw, rh;
	if (find_ctl (utxt, "edit", NULL, &rx, &ry, &rw, &rh)) {
		int ix, iy;
		img_pt (rx, ry, rw, rh, &ix, &iy);
		r = try_tool (s, "mouse_click", xfmt ("{\"hwnd\":%ld,\"x\":%d,\"y\":%d}", hwnd, ix, iy));
		free (r);
		used ("mouse_click");
		Sleep (200);
		r = call_tool (s, "type_text",
			       xfmt ("{\"hwnd\":%ld,\"text\":\"%s\",\"mode\":1}", hwnd, text));
		free (r);
		used ("type_text");
		dtxt = describe (s, hwnd);
		if (!strstr (dtxt, text))
			fail ("%s: typed text still not visible after retry", what);
		free (dtxt);
	} else {
		fail ("%s: no edit control found to click", what);
	}
	free (utxt);
}

static void
dlg_save (struct sess* s, long hwnd)
{
	char* utxt = uia_text (s, hwnd);
	find_ctl (utxt, "button", "Save", &g_btn_x, &g_btn_y, &g_btn_w, &g_btn_h);
	free (utxt);

	type_and_verify (s, hwnd, "smoke_save.rtf", "save");

	static const struct step chain[] = {
		{ "send_message WM_COMMAND IDOK", st_send_idok },
		{ "mouse_click on Save",	   st_mouse_ok },
		{ "press_keys enter",		   st_press_enter },
	};
	run_close_chain (s, hwnd, "Save As", chain, 3);
}

static void
dlg_open (struct sess* s, long hwnd)
{
	type_and_verify (s, hwnd, "smoke_open.rtf", "open");
	//NOTE: Enter would press Open on a file that does not exist and keep the
	//NOTE: dialog up; Escape is the cancel that ends the run deterministically.
	static const struct step chain[] = {
		{ "press_keys escape",			st_press_esc },
		{ "send_message WM_COMMAND IDCANCEL",	st_send_idcancel },
	};
	run_close_chain (s, hwnd, "Open", chain, 2);
}

static void
dlg_color (struct sess* s, long hwnd)
{
	//NOTE: the dialog populates its RGB fields a beat after the window appears;
	//NOTE: settle before reading rects or values.
	Sleep (400);
	char* utxt = uia_text (s, hwnd);

	// mouse_drag across the colour matrix: tool coverage for the drag path.
	// NOTE: the matrix press is handled by the DIALOG's own window proc; the
	// NOTE: Static child wintest routes a click to (deepest child under the
	// NOTE: point) is an inert, unsubclassed drawing surface that ignores
	// NOTE: WM_LBUTTONDOWN, so a direct mouse click/drag on the matrix is a
	// NOTE: no-op. A press posted to the dialog hwnd in dialog-client coords is
	// NOTE: what moves it. The set_value calls below are what pick the colour.
	int sx, sy, sw, sh;
	if (find_color_matrix (utxt, &sx, &sy, &sw, &sh)) {
		int x1, y1, x2, y2;
		img_pt (sx, sy, sw, sh, &x1, &y1);
		//NOTE: from the centre, stay well inside the matrix — an endpoint past
		//NOTE: its edge drags over the RGB fields and out of the dialog.
		x2 = x1 + sw / 3;
		y2 = y1 + sh / 3;
		char* r = try_tool (s, "mouse_drag",
				    xfmt ("{\"hwnd\":%ld,\"x1\":%d,\"y1\":%d,\"x2\":%d,"
					  "\"y2\":%d,\"duration_ms\":400}", hwnd, x1, y1, x2, y2));
		free (r);
		used ("mouse_drag");
		Sleep (200);
	} else {
		note ("color: no matrix rect found; skipping the drag");
	}

	// set_value on the RGB fields: the reliable way to pick the colour.
	// NOTE: the fields DO accept WM_CHAR, but comdlg32 validates the resulting
	// NOTE: value (0-255) and restores the old text when it does not parse;
	// NOTE: type_text appends at the caret, so a typed value is refused. The
	// NOTE: UIA value pattern replaces the whole content, so it works.
	struct { const char* field; const char* val; } rgb[] = {
		{ "Red:", "200" }, { "Green:", "100" }, { "Blue:", "50" },
	};
	for (int i = 0; i < 3; i++) {
		char* r = try_tool (s, "uia_action",
				    xfmt ("{\"hwnd\":%ld,\"name\":\"%s\",\"pattern\":"
					  "\"set_value\",\"value\":\"%s\"}",
					  hwnd, rgb[i].field, rgb[i].val));
		bool ok = !resp_failed (r);
		free (r);
		used ("uia_action");
		if (!ok) note ("color: set_value on %s refused", rgb[i].field);
	}
	Sleep (300);

	// verify the fields took the values, and remember the OK button rect
	free (utxt);
	utxt = uia_text (s, hwnd);
	struct { const char* field; const char* val; } want[] = {
		{ "Red:", "200" }, { "Green:", "100" }, { "Blue:", "50" },
	};
	for (int i = 0; i < 3; i++) {
		char* needle = xfmt ("edit name=\"%s\" value=\"%s\"", want[i].field, want[i].val);
		if (!strstr (utxt, needle))
			fail ("color: field %s does not show %s", want[i].field, want[i].val);
		free (needle);
	}
	find_ctl (utxt, "button", "OK", &g_btn_x, &g_btn_y, &g_btn_w, &g_btn_h);
	free (utxt);

	static const struct step chain[] = {
		{ "uia_action invoke OK",	   st_uia_invoke_ok },
		{ "mouse_click on OK",	   st_mouse_ok },
		{ "send_message WM_COMMAND IDOK",	   st_send_idok },
	};
	run_close_chain (s, hwnd, "Color", chain, 3);
}

static void
dlg_font (struct sess* s, long hwnd)
{
	char* utxt = uia_text (s, hwnd);

	// mouse_click a font in the list, then scroll it: two mouse ways through
	// the same control. A blind click on the first item is fine — the result
	// check only requires that a face came back.
	int lx, ly, lw, lh;
	if (find_ctl (utxt, "list_item", NULL, &lx, &ly, &lw, &lh)) {
		int ix, iy;
		img_pt (lx, ly, lw, lh, &ix, &iy);
		char* r = try_tool (s, "mouse_click",
				    xfmt ("{\"hwnd\":%ld,\"x\":%d,\"y\":%d}", hwnd, ix, iy));
		free (r);
		used ("mouse_click");
		Sleep (200);
		r = try_tool (s, "mouse_scroll", xfmt ("{\"hwnd\":%ld,\"delta\":-3}", hwnd));
		free (r);
		used ("mouse_scroll");
	} else {
		note ("font: no list item found; skipping the list click");
	}
	free (utxt);

	static const struct step chain[] = {
		{ "send_message WM_COMMAND IDOK", st_send_idok },
		{ "press_keys enter",		 st_press_enter },
	};
	run_close_chain (s, hwnd, "Font", chain, 2);
}

static void
dlg_message (struct sess* s, long hwnd)
{
	static const struct step chain[] = {
		{ "press_keys enter",		 st_press_enter },
		{ "send_message WM_COMMAND IDOK",	 st_send_idok },
	};
	run_close_chain (s, hwnd, "Dialog Smoke", chain, 2);
}


//
//	main
//

int
main (int argc, char** argv)
{
	const char* exe = "./wintest.exe";
	const char* app = "./smoke/dialogs/dialogsmoke.exe";
	const char* desktop = "dlgsmk";
	const char* mode = "all";

	int opt;
	while ((opt = getopt (argc, argv, "e:a:d:m:")) != -1) {
		switch (opt) {
		case 'e': exe = optarg; break;
		case 'a': app = optarg; break;
		case 'd': desktop = optarg; break;
		case 'm': mode = optarg; break;
		default:
			fprintf (stderr,
				 "usage: drv.exe [-e wintest.exe] [-a dialogsmoke.exe]"
				 " [-d desktop] [-m save|open|color|font|message|all]\n");
			return 2;
		}
	}

	// which dialogs, in order
	const struct dlg* list[NDLGS];
	int nlist = 0;
	if (strcmp (mode, "all") == 0) {
		for (int i = 0; i < NDLGS; i++) list[nlist++] = &ALL_DLGS[i];
	} else {
		for (int i = 0; i < NDLGS; i++)
			if (strcmp (ALL_DLGS[i].name, mode) == 0) {
				list[nlist++] = &ALL_DLGS[i];
				break;
			}
		if (!nlist) {
			fprintf (stderr, "drv: unknown mode '%s'\n", mode);
			return 2;
		}
	}

	// start the server on two anonymous pipes
	HANDLE pin_rd, pin_wr, pout_rd, pout_wr;
	if (!CreatePipe (&pin_rd, &pin_wr, NULL, 0)
	    || !CreatePipe (&pout_rd, &pout_wr, NULL, 0))
		die ("CreatePipe failed (err %lu)", (unsigned long) GetLastError ());
	SetHandleInformation (pin_rd, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	SetHandleInformation (pout_wr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	SetHandleInformation (pin_wr, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation (pout_rd, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOW si = { 0 };
	si.cb = sizeof si;
	si.hStdInput = pin_rd;
	si.hStdOutput = pout_wr;
	si.hStdError = GetStdHandle (STD_ERROR_HANDLE);
	si.dwFlags = STARTF_USESTDHANDLES;
	PROCESS_INFORMATION pi = { 0 };

	char* cmdline = xfmt ("\"%s\" --desktop=%s", exe, desktop);
	wchar_t wcmd[1024];
	if (!MultiByteToWideChar (CP_UTF8, 0, cmdline, -1, wcmd,
				  (int) (sizeof wcmd / sizeof *wcmd)))
		die ("command line too wide");
	free (cmdline);
	if (!CreateProcessW (NULL, wcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
		die ("CreateProcess failed (err %lu)", (unsigned long) GetLastError ());
	g_srv = pi.hProcess;
	CloseHandle (pin_rd);
	CloseHandle (pout_wr);
	note ("server pid %lu on desktop '%s'", (unsigned long) pi.dwProcessId, desktop);

	HANDLE wd = CreateThread (NULL, 0, watchdog, NULL, 0, NULL);
	if (wd) CloseHandle (wd);

	struct sess s = { pin_wr, pout_rd, 1 };

	char* resp = rpc (&s, "initialize",
			  "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
			  "\"clientInfo\":{\"name\":\"drv\",\"version\":\"0\"}}");
	if (!resp) die ("server died on initialize");
	if (!strstr (resp, "serverInfo")) die ("bad initialize: %.300s", resp);
	free (resp);
	//NOTE: a notification gets no reply; rpc() would block in ReadFile waiting
	//NOTE: for one that never comes.
	send_line (&s, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

	// launch the app; in "all" mode it opens the dialogs one after another
	char* args = xfmt ("[\"%s\"]", mode);
	resp = call_tool (&s, "launch", xfmt ("{\"path\":\"%s\",\"args\":%s}", app, args));
	free (args);
	long long app_pid = find_num (resp, "pid=");
	note ("app pid %lld", app_pid);

	for (int i = 0; i < nlist; i++) {
		const struct dlg* d = list[i];
		g_cur = -1;
		for (int k = 0; k < NDLGS; k++)
			if (strcmp (ALL_DLGS[k].name, d->name) == 0) g_cur = k;
		g_fx = g_fy = 0;
		g_btn_x = g_btn_y = g_btn_w = g_btn_h = 0;

		note ("--- %s dialog ---", d->name);
		resp = try_tool (&s, "wait_for_window",
				 xfmt ("{\"title_contains\":\"%s\",\"timeout_ms\":15000}",
				      d->title));
		if (resp_failed (resp)) {
			fail ("%s: dialog never appeared", d->name);
			free (resp);
			continue;
		}
		long long hwnd = find_num (resp, "hwnd=");
		free (resp);
		if (hwnd < 0) { fail ("%s: no hwnd in wait response", d->name); continue; }

		inspect (&s, (long) hwnd);

		if (strcmp (d->name, "save") == 0)		dlg_save (&s, (long) hwnd);
		else if (strcmp (d->name, "open") == 0)	dlg_open (&s, (long) hwnd);
		else if (strcmp (d->name, "color") == 0)	dlg_color (&s, (long) hwnd);
		else if (strcmp (d->name, "font") == 0)	dlg_font (&s, (long) hwnd);
		else					dlg_message (&s, (long) hwnd);
	}

	// the app prints SMOKE DONE and exits after its last dialog; its output
	// outlives it, so poll get_output until the marker shows.
	char* out = NULL;
	for (int i = 0; i < 12; i++) {
		Sleep (500);
		char* r = try_tool (&s, "get_output", xfmt ("{\"pid\":%lld}", app_pid));
		if (!r) break;
		char* t = extract_text (r);
		free (r);
		free (out);
		out = t;
		if (strstr (out, "SMOKE DONE")) break;
	}
	if (!out || !strstr (out, "SMOKE DONE")) {
		fail ("app never reported SMOKE DONE");
	} else {
		note ("app output:\n%s", out);
		for (int i = 0; i < nlist; i++) {
			const struct dlg* d = list[i];
			char* needle = xfmt ("RESULT %s: %s", d->name, d->expect);
			const char* p = strstr (out, needle);
			if (!p) {
				fail ("%s: expected '%s' in the app's result", d->name, needle);
			} else {
				//NOTE: out joins every text block with newlines; report only
				//NOTE: this dialog's own RESULT line, not everything after it.
				const char* e = strchr (p, '\n');
				size_t len = e ? (size_t) (e - p) : strlen (p);
				while (len && (p[len - 1] == '\r' || p[len - 1] == '\n')) len--;
				char* line = xmalloc (len + 1);
				memcpy (line, p, len);
				line[len] = '\0';
				note ("%s: result verified (%s)", d->name, line);
				if (strcmp (d->name, "save") == 0 && !strstr (line, "smoke_save.rtf"))
					fail ("save: result lacks the typed file name");
				if (strcmp (d->name, "color") == 0
				    && !(strstr (line, "r=200") && strstr (line, "g=100")
					 && strstr (line, "b=50")))
					fail ("color: result is not the RGB the fields were set to");
				free (line);
			}
			free (needle);
		}
	}
	free (out);

	note ("=== tools exercised per dialog ===");
	for (int k = 0; k < NDLGS; k++)
		if (g_toollog[k][0])
			note ("  %-8s: %s", ALL_DLGS[k].name, g_toollog[k]);

	char* r = try_tool (&s, "shutdown", "{}");
	free (r);
	g_done = true;

	note ("=== %s ===", g_nfail ? "FAILURES" : "ALL DIALOGS PASSED");
	return g_nfail ? 1 : 0;
}
