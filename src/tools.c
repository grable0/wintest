// wintest MCP tool layer: registers every tool on the mcpc server and runs
// the call pipelines. mcpc owns framing and schemas; each callback validates
// arguments, posts one job to the agent thread (all Win32 desktop work lives
// there) and formats the result. Images go back as PNG image content blocks;
// every geometry report gives scaled-space and real-pixel values.

#include "wintest.h"

#include <mcpc/mcpc.h>

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define countof(a) (sizeof(a) / sizeof *(a))


static mcpc_server_t* wintest_sv;	// kept for the shutdown tool


//
//	result helpers
//

static void
textf (mcpc_ucbr_t* ucbr, const char* fmt, ...)
{
	char buf[8192];
	va_list ap;
	va_start (ap, fmt);
	vsnprintf (buf, sizeof buf, fmt, ap);
	va_end (ap);
	mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", buf);
}


static void
errf (mcpc_ucbr_t* ucbr, const char* fmt, ...)
{
	char buf[4096];
	va_list ap;
	va_start (ap, fmt);
	vsnprintf (buf, sizeof buf, fmt, ap);
	va_end (ap);
	mcpc_ucbr_toolcall_add_errmsg_printf8 (ucbr, "%s", buf);
}


// One window line with dual geometry: the scaled-space rect the agent works
// in, and the real-pixel rect, plus the session scale.
static void
fmt_window (char* buf, size_t cap, const struct wintest_window* w)
{
	if (wintest_scale >= 1.0) {
		snprintf (buf, cap, "hwnd=%llu pid=%u title=\"%s\" class=%s rect=%d,%d %dx%d%s%s",
			  (unsigned long long) (intptr_t) w->hwnd, (unsigned) w->pid, w->title, w->cls,
			  (int) w->rect.left, (int) w->rect.top,
			  (int) (w->rect.right - w->rect.left),
			  (int) (w->rect.bottom - w->rect.top), w->minimized ? " [minimized]" : "",
			  w->front ? " [front]" : "");
		return;
	}
	snprintf (buf, cap,
		  "hwnd=%llu pid=%u title=\"%s\" class=%s rect=%d,%d %dx%d%s%s "
		  "(real %d,%d %dx%d, scale %g)",
		  (unsigned long long) (intptr_t) w->hwnd, (unsigned) w->pid, w->title, w->cls,
		  wintest_scaled_coord (w->rect.left), wintest_scaled_coord (w->rect.top),
		  wintest_scaled_coord (w->rect.right - w->rect.left),
		  wintest_scaled_coord (w->rect.bottom - w->rect.top),
		  w->minimized ? " [minimized]" : "",
		  w->front ? " [front]" : "",
		  (int) w->rect.left, (int) w->rect.top,
		  (int) (w->rect.right - w->rect.left),
		  (int) (w->rect.bottom - w->rect.top), wintest_scale);
}


//
//	argument helpers
//

static HWND
get_hwnd (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	//NOTE: HWNDs exceed 32 bits, and mcpc exports no i64 property getter, so
	//NOTE: hwnd travels as a JSON number read back as raw text.
	char buf[64];
	size_t len = 0;
	if (mcpc_tool_get_tpropval_json (tool, "hwnd", buf, sizeof buf, &len) != MCPC_EC_0) {
		errf (ucbr, "missing or malformed 'hwnd'");
		return NULL;
	}
	char* end = NULL;
	unsigned long long v = strtoull (buf, &end, 10);
	if (!end || *end || !v) {
		errf (ucbr, "'hwnd' is not a number: %s", buf);
		return NULL;
	}
	return (HWND) (intptr_t) v;
}


static int
get_i32 (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr, const char* name, int def)
{
	if (!mcpc_tool_has_tpropval (tool, name)) return def;
	int32_t v = 0;
	if (mcpc_tool_get_tpropval_i32 (tool, name, &v) != MCPC_EC_0) {
		errf (ucbr, "'%s' is not an integer", name);
		return INT32_MIN;
	}
	return v;
}


static bool
get_str (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr, const char* name, char* buf, size_t cap,
	 bool required)
{
	if (!mcpc_tool_has_tpropval (tool, name)) {
		if (required) {
			errf (ucbr, "missing '%s'", name);
			return false;
		}
		//NOTE: an absent optional property is not a failure: hand back an
		//NOTE: empty string so callers fall through to their defaults. Once
		//NOTE: this returned false here, an omitted 'button' silently killed
		//NOTE: the whole click call with an empty result.
		if (cap) buf[0] = '\0';
		return true;
	}
	size_t len = 0;
	if (mcpc_tool_get_tpropval_u8str (tool, name, buf, cap, &len) != MCPC_EC_0) {
		errf (ucbr, "'%s' is not a string", name);
		return false;
	}
	return true;
}


// A JSON array of strings argument, parsed into malloc'd UTF-8 strings.
struct wintest_strs {
	char** v;
	size_t n;
	size_t cap;
};


// Parse a flat JSON array of strings; non-string elements are an error.
static bool
parse_str_array (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr, const char* name,
		 struct wintest_strs* out)
{
	size_t cap = 256 * 1024;
	char* json = malloc (cap + 1);
	if (!json) return false;
	size_t jlen = 0;
	if (mcpc_tool_get_tpropval_json (tool, name, json, cap + 1, &jlen) != MCPC_EC_0) {
		free (json);
		errf (ucbr, "'%s' is not a readable JSON array", name);
		return false;
	}

	const char* p = json;
	const char* end = json + jlen;
	while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
	if (p >= end || *p != '[') {
		free (json);
		errf (ucbr, "'%s' is not an array", name);
		return false;
	}
	p++;

	out->cap = 8;
	out->v = malloc (out->cap * sizeof *out->v);
	out->n = 0;
	if (!out->v) { free (json); return false; }

	while (p < end) {
		while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
		if (p < end && *p == ']') { p++; break; }
		if (p >= end || *p != '"') {
			free (json);
			for (size_t i = 0; i < out->n; i++) free (out->v[i]);
			free (out->v);
			errf (ucbr, "'%s' contains a non-string element", name);
			return false;
		}
		p++;

		size_t scap = 256, len = 0;
		char* s = malloc (scap);
		if (!s) { free (json); free (out->v); return false; }
		bool bad = false;
		while (p < end && *p != '"') {
			// Grow before writing: escapes expand to at most 3 UTF-8 bytes.
			if (len + 8 > scap) {
				scap *= 2;
				char* ns = realloc (s, scap);
				if (!ns) { free (s); free (json); free (out->v); return false; }
				s = ns;
			}
			if (*p == '\\' && p + 1 < end) {
				p++;
				switch (*p) {
					case '"':  s[len++] = '"';  break;
					case '\\': s[len++] = '\\'; break;
					case '/':  s[len++] = '/';  break;
					case 'b':  s[len++] = '\b'; break;
					case 'f':  s[len++] = '\f'; break;
					case 'n':  s[len++] = '\n'; break;
					case 'r':  s[len++] = '\r'; break;
					case 't':  s[len++] = '\t'; break;
					case 'u': {
						//NOTE: BMP only; surrogate pairs are not recombined.
						uint32_t h = 0;
						int k;
						for (k = 0; k < 4 && p + 1 + k < end; k++) {
							char d = p[1 + k];
							h <<= 4;
							if (d >= '0' && d <= '9') h |= (uint32_t) (d - '0');
							else if (d >= 'a' && d <= 'f') h |= (uint32_t) (d - 'a' + 10);
							else if (d >= 'A' && d <= 'F') h |= (uint32_t) (d - 'A' + 10);
							else break;
						}
						if (k < 4) { bad = true; break; }
						p += 4;
						// Inline UTF-8 encode of the code point.
						uint32_t cp = h;
						if (cp < 0x80) s[len++] = (char) cp;
						else if (cp < 0x800) {
							s[len++] = (char) (0xC0 | (cp >> 6));
							s[len++] = (char) (0x80 | (cp & 0x3F));
						} else {
							s[len++] = (char) (0xE0 | (cp >> 12));
							s[len++] = (char) (0x80 | ((cp >> 6) & 0x3F));
							s[len++] = (char) (0x80 | (cp & 0x3F));
						}
						break;
					}
					default: s[len++] = *p; break;
				}
				p++;
				continue;
			}
			s[len++] = *p++;
		}
		if (bad) { free (s); free (json); free (out->v); errf (ucbr, "'%s' has a bad escape", name); return false; }
		if (p < end && *p == '"') p++;
		s[len] = '\0';
		if (out->n == out->cap) {
			out->cap *= 2;
			char** nv = realloc (out->v, out->cap * sizeof *out->v);
			if (!nv) { free (s); free (json); free (out->v); return false; }
			out->v = nv;
		}
		out->v[out->n++] = s;
		while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
		if (p < end && *p == ',') { p++; continue; }
		if (p < end && *p == ']') { p++; break; }
	}
	free (json);
	return true;
}


//
//	validated window ops on the agent thread
//

struct wintest_validated_job {
	HWND hwnd;
	int (*fn) (HWND, void*);
	void* arg;
};


static int
wintest_validated_run (void* a)
{
	struct wintest_validated_job* j = (struct wintest_validated_job*) a;
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return -100;
	return j->fn (j->hwnd, j->arg);
}


// Run fn(hwnd) on the agent thread after hwnd validation; reports errors.
// When a recording is running, an event plus configured before/after frames
// wrap the job (detail: a human one-liner, or NULL).
static bool
run_validated (HWND hwnd, mcpc_ucbr_t* ucbr, const char* what, int (*fn) (HWND, void*), void* arg,
	       const char* detail)
{
	struct wintest_validated_job j = { hwnd, fn, arg };
	ULONGLONG seq = wintest_rec_event (what, detail, hwnd);
	if (seq)
		wintest_rec_shot (REC_ACTION, seq, true);
	int rc = wintest_agent_run (wintest_validated_run, &j);
	if (seq) {
		wintest_rec_set_rc (seq, rc);
		wintest_rec_shot (REC_ACTION, seq, false);
	}
	if (rc == -100) {
		errf (ucbr, "%s: hwnd %llu is not a window on the agent desktop", what,
		      (unsigned long long) (intptr_t) hwnd);
		return false;
	}
	if (rc) {
		errf (ucbr, "%s failed (status %d)", what, rc);
		return false;
	}
	return true;
}


struct wintest_op { int a; int b; };

static int op_move (HWND h, void* p)	{ struct wintest_op* o = p; return wintest_window_move (h, o->a, o->b); }
static int op_resize (HWND h, void* p)	{ struct wintest_op* o = p; return wintest_window_resize (h, o->a, o->b); }
static int op_minimize (HWND h, void* p)	{ (void) p; return wintest_window_minimize (h); }
static int op_maximize (HWND h, void* p)	{ (void) p; return wintest_window_maximize (h); }
static int op_restore (HWND h, void* p)	{ (void) p; return wintest_window_restore (h); }
static int op_front (HWND h, void* p)	{ (void) p; return wintest_window_bring_to_front (h); }
static int op_close (HWND h, void* p)	{ struct wintest_op* o = p; return wintest_window_close (h, o->a); }


static void
move_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	int x = get_i32 (tool, ucbr, "x", 0);
	int y = get_i32 (tool, ucbr, "y", 0);
	if (x == INT32_MIN || y == INT32_MIN) return;
	struct wintest_op o = { wintest_real_coord (x), wintest_real_coord (y) };
	char detail[128];
	snprintf (detail, sizeof detail, "x=%d y=%d", o.a, o.b);
	if (run_validated (hwnd, ucbr, "move_window", op_move, &o, detail)) {
		textf (ucbr, "moved to real %d,%d (scaled %d,%d)", o.a, o.b, x, y);
	}
}


static void
resize_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	int w = get_i32 (tool, ucbr, "width", 0);
	int h = get_i32 (tool, ucbr, "height", 0);
	if (w == INT32_MIN || h == INT32_MIN) return;
	if (w <= 0 || h <= 0) {
		errf (ucbr, "'width' and 'height' must be positive");
		return;
	}
	struct wintest_op o = { wintest_real_coord (w), wintest_real_coord (h) };
	char detail[128];
	snprintf (detail, sizeof detail, "w=%d h=%d", o.a, o.b);
	if (run_validated (hwnd, ucbr, "resize_window", op_resize, &o, detail)) {
		textf (ucbr, "resized to real %dx%d (scaled %dx%d)", o.a, o.b, w, h);
	}
}


static void
minimize_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	if (run_validated (hwnd, ucbr, "minimize_window", op_minimize, NULL, NULL))
		textf (ucbr, "minimized");
}


static void
maximize_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	if (run_validated (hwnd, ucbr, "maximize_window", op_maximize, NULL, NULL))
		textf (ucbr, "maximized");
}


static void
restore_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	if (run_validated (hwnd, ucbr, "restore_window", op_restore, NULL, NULL))
		textf (ucbr, "restored");
}


static void
bring_to_front_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	if (run_validated (hwnd, ucbr, "bring_to_front", op_front, NULL, NULL))
		textf (ucbr, "brought to front on the agent desktop");
}


static void
close_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	int timeout_ms = get_i32 (tool, ucbr, "timeout_ms", 3000);
	if (timeout_ms == INT32_MIN) return;
	if (timeout_ms < 0) timeout_ms = 0;
	if (timeout_ms > 30000) timeout_ms = 30000;
	struct wintest_op o = { timeout_ms, 0 };
	char detail[64];
	snprintf (detail, sizeof detail, "timeout_ms=%d", timeout_ms);
	if (run_validated (hwnd, ucbr, "close_window", op_close, &o, detail))
		textf (ucbr, "closed");
}


//
//	launch / list / wait
//

struct wintest_launch_job {
	const char* path;
	struct wintest_strs args;
	const char* cwd;
	int wait_ms;
	DWORD pid;
	char text[2048];
};


static int
wintest_launch_run (void* a)
{
	struct wintest_launch_job* j = (struct wintest_launch_job*) a;
	int rc = wintest_launch_agent (j->path, (const char* const*) j->args.v, j->args.n, j->cwd,
				       j->wait_ms, &j->pid);
	if (rc < 0) {
		snprintf (j->text, sizeof j->text, "launch failed: CreateProcess error %d", -rc);
		return -1;
	}
	if (rc == 0)
		snprintf (j->text, sizeof j->text, "launched pid=%u, window is up",
			  (unsigned) j->pid);
	else if (rc == 2)
		snprintf (j->text, sizeof j->text,
			  "launched pid=%u but the process exited without showing a window; it is "
			  "probably a stub or a launcher whose real app needs a desktop we cannot "
			  "provide", (unsigned) j->pid);
	else
		snprintf (j->text, sizeof j->text,
			  "launched pid=%u but no window appeared within %d ms; the process may "
			  "still be starting or may spawn its window in another process",
			  (unsigned) j->pid, j->wait_ms);

	// List the desktop's windows for context.
	static struct wintest_window wins[WINTEST_MAX_WINDOWS];
	ssize_t n = wintest_list_windows (wins, WINTEST_MAX_WINDOWS);
	if (n > 0) {
		strncat (j->text, "\nwindows on the agent desktop:", sizeof j->text - strlen (j->text) - 1);
		for (ssize_t i = 0; i < n; i++) {
			char line[1024];
			fmt_window (line, sizeof line, &wins[i]);
			strncat (j->text, "\n", sizeof j->text - strlen (j->text) - 1);
			strncat (j->text, line, sizeof j->text - strlen (j->text) - 1);
		}
	}
	return 0;
}


static void
launch_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	char path[32768] = { 0 };
	if (!get_str (tool, ucbr, "path", path, sizeof path, true)) return;
	//NOTE: deliberately short: the window poll is cheap and a slow app still
	//NOTE: answers list_windows/wait_for_window once its window lands.
	int wait_ms = get_i32 (tool, ucbr, "wait_ms", 3000);
	if (wait_ms == INT32_MIN) return;
	if (wait_ms < 0) wait_ms = 0;
	if (wait_ms > 20000) wait_ms = 20000;

	struct wintest_launch_job j = { path, { NULL, 0, 0 }, NULL, wait_ms, 0, { 0 } };
	if (mcpc_tool_has_tpropval (tool, "args")) {
		if (!parse_str_array (tool, ucbr, "args", &j.args)) return;
	}
	char cwd[32768] = { 0 };
	if (mcpc_tool_has_tpropval (tool, "cwd")) {
		if (!get_str (tool, ucbr, "cwd", cwd, sizeof cwd, false)) {
			for (size_t i = 0; i < j.args.n; i++) free (j.args.v[i]);
			free (j.args.v);
			return;
		}
		j.cwd = cwd;
	}
	//NOTE: recorder hook: launch is a state-changing tool.
	ULONGLONG seq = 0;
	if (wintest_rec_active ()) {
		char detail[512];
		snprintf (detail, sizeof detail, "path=%.384s", path);
		seq = wintest_rec_event ("launch", detail, NULL);
		if (seq)
			wintest_rec_shot (REC_ACTION, seq, true);
	}
	int rc = wintest_agent_run (wintest_launch_run, &j);
	if (seq) {
		wintest_rec_set_rc (seq, rc);
		wintest_rec_shot (REC_ACTION, seq, false);
	}
	textf (ucbr, "%s", j.text);
	for (size_t i = 0; i < j.args.n; i++) free (j.args.v[i]);
	free (j.args.v);
	if (rc) errf (ucbr, "(launch reported a problem)");
}


struct wintest_list_job {
	char text[65536];
};


static int
wintest_list_run (void* a)
{
	struct wintest_list_job* j = (struct wintest_list_job*) a;
	static struct wintest_window wins[WINTEST_MAX_WINDOWS];
	ssize_t n = wintest_list_windows (wins, WINTEST_MAX_WINDOWS);
	if (n < 0) {
		snprintf (j->text, sizeof j->text, "too many windows (> %d)", WINTEST_MAX_WINDOWS);
		return -1;
	}
	size_t off = 0;
	off += (size_t) snprintf (j->text, sizeof j->text, "%zd window(s) on the agent desktop", n);
	for (ssize_t i = 0; i < n; i++) {
		char line[1024];
		fmt_window (line, sizeof line, &wins[i]);
		int k = snprintf (j->text + off, sizeof j->text - off, "\n%s", line);
		if (k < 0 || (size_t) k >= sizeof j->text - off) break;
		off += (size_t) k;
	}
	return 0;
}


static void
list_windows_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	(void) tool;
	struct wintest_list_job j = { { 0 } };
	wintest_agent_run (wintest_list_run, &j);
	textf (ucbr, "%s", j.text);
}


struct wintest_wait_job {
	DWORD pid;
	const char* title_contains;
	const char* cls;
	int timeout_ms;
	struct wintest_window win;
	bool found;
	char text[1200];
};


static int
wintest_wait_run (void* a)
{
	struct wintest_wait_job* j = (struct wintest_wait_job*) a;
	if (wintest_wait_for_window (j->pid, j->title_contains, j->cls, j->timeout_ms, &j->win)) {
		snprintf (j->text, sizeof j->text,
			  "no matching window within %d ms", j->timeout_ms);
		return -1;
	}
	j->found = true;
	fmt_window (j->text, sizeof j->text, &j->win);
	return 0;
}


static void
wait_for_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	struct wintest_wait_job j = { 0 };
	if (mcpc_tool_has_tpropval (tool, "pid")) {
		int32_t pid = 0;
		if (mcpc_tool_get_tpropval_i32 (tool, "pid", &pid) != MCPC_EC_0 || pid <= 0) {
			errf (ucbr, "'pid' is not a positive integer");
			return;
		}
		j.pid = (DWORD) pid;
	}
	char title[512] = { 0 };
	char cls[256] = { 0 };
	if (!get_str (tool, ucbr, "title_contains", title, sizeof title, false)) return;
	if (!get_str (tool, ucbr, "class", cls, sizeof cls, false)) return;
	j.title_contains = title[0] ? title : NULL;
	j.cls = cls[0] ? cls : NULL;
	int timeout_ms = get_i32 (tool, ucbr, "timeout_ms", 10000);
	if (timeout_ms == INT32_MIN) return;
	if (timeout_ms < 0) timeout_ms = 0;
	if (timeout_ms > 120000) timeout_ms = 120000;
	j.timeout_ms = timeout_ms;
	if (!j.pid && !j.title_contains && !j.cls) {
		errf (ucbr, "give at least one of pid, title_contains, class");
		return;
	}
	int rc = wintest_agent_run (wintest_wait_run, &j);
	textf (ucbr, "%s", j.text);
	if (rc) errf (ucbr, "(no match)");
}


//
//	input
//

struct wintest_input_job {
	HWND hwnd;
	int x;
	int y;
	int x2;
	int y2;
	const char* button;
	int clicks;
	int duration_ms;
	int delta;
	const char* text;
	struct wintest_strs keys;
	enum { MOVE, CLICK, DRAG, SCROLL, TYPE, KEYS } kind;
};


static int
wintest_input_run (void* a)
{
	struct wintest_input_job* j = (struct wintest_input_job*) a;
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return -100;
	switch (j->kind) {
		case MOVE:   return wintest_input_move (j->hwnd, j->x, j->y);
		case CLICK:  return wintest_input_click (j->hwnd, j->x, j->y, j->button, j->clicks);
		case DRAG:   return wintest_input_drag (j->hwnd, j->x, j->y, j->x2, j->y2, j->button,
							j->duration_ms);
		case SCROLL: return wintest_input_scroll (j->hwnd, j->delta);
		case TYPE:   return wintest_input_type_text (j->hwnd, j->text);
		case KEYS:   return wintest_input_press_keys (j->hwnd, (const char* const*) j->keys.v,
							      j->keys.n);
	}
	return -1;
}


// One-line recorder detail for an input job.
static void
rec_input_detail (const struct wintest_input_job* j, char* buf, size_t cap)
{
	switch (j->kind) {
		case MOVE:
			snprintf (buf, cap, "x=%d y=%d", j->x, j->y);
			break;
		case CLICK:
			//NOTE: an omitted 'button' arrives as "" (get_str's optional
			//NOTE: default); the manifest should say what was clicked.
			snprintf (buf, cap, "x=%d y=%d button=%s clicks=%d",
				  j->x, j->y, j->button && *j->button ? j->button : "left",
				  j->clicks);
			break;
		case DRAG:
			snprintf (buf, cap, "x1=%d y1=%d x2=%d y2=%d button=%s duration_ms=%d",
				  j->x, j->y, j->x2, j->y2,
				  j->button && *j->button ? j->button : "left", j->duration_ms);
			break;
		case SCROLL:
			snprintf (buf, cap, "delta=%d", j->delta);
			break;
		case TYPE:
			//NOTE: capped excerpt: the manifest says what happened, not
			//NOTE: a copy of the whole typed text.
			snprintf (buf, cap, "text=%d chars: %.64s", (int) strlen (j->text), j->text);
			break;
		case KEYS: {
			size_t off = (size_t) snprintf (buf, cap, "keys=[");
			for (size_t i = 0; i < j->keys.n && off + 1 < cap; i++) {
				int k = snprintf (buf + off, cap - off, "%s%s", i ? "," : "",
						  j->keys.v[i]);
				if (k < 0 || (size_t) k >= cap - off)
					break;
				off += (size_t) k;
			}
			snprintf (buf + off, cap - off, "]");
			break;
		}
	}
}


// Run the input job on the agent thread; while a recording runs, an event
// plus configured before/after frames wrap it.
static bool
run_input (struct wintest_input_job* j, mcpc_ucbr_t* ucbr, const char* what)
{
	ULONGLONG seq = 0;
	if (wintest_rec_active ()) {
		char detail[512];
		rec_input_detail (j, detail, sizeof detail);
		seq = wintest_rec_event (what, detail, j->hwnd);
		if (seq)
			wintest_rec_shot (REC_ACTION, seq, true);
	}
	int rc = wintest_agent_run (wintest_input_run, j);
	if (seq) {
		wintest_rec_set_rc (seq, rc);
		wintest_rec_shot (REC_ACTION, seq, false);
	}
	if (rc == -100) {
		errf (ucbr, "%s: hwnd %llu is not a window on the agent desktop", what,
		      (unsigned long long) (intptr_t) j->hwnd);
		return false;
	}
	if (rc) {
		errf (ucbr, "%s failed (status %d)", what, rc);
		return false;
	}
	textf (ucbr, "%s: ok", what);
	return true;
}


static void
mouse_move_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	int x = get_i32 (tool, ucbr, "x", 0);
	int y = get_i32 (tool, ucbr, "y", 0);
	if (x == INT32_MIN || y == INT32_MIN) return;
	struct wintest_input_job j = { hwnd, x, y, 0, 0, NULL, 1, 0, 0, NULL, { NULL, 0, 0 }, MOVE };
	run_input (&j, ucbr, "mouse_move");
}


static void
mouse_click_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	int x = get_i32 (tool, ucbr, "x", 0);
	int y = get_i32 (tool, ucbr, "y", 0);
	if (x == INT32_MIN || y == INT32_MIN) return;
	char button[32] = "left";
	if (!get_str (tool, ucbr, "button", button, sizeof button, false)) return;
	int clicks = get_i32 (tool, ucbr, "clicks", 1);
	if (clicks == INT32_MIN) return;
	struct wintest_input_job j = { hwnd, x, y, 0, 0, button, clicks, 0, 0, NULL, { NULL, 0, 0 },
				       CLICK };
	run_input (&j, ucbr, "mouse_click");
}


static void
mouse_drag_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	int x1 = get_i32 (tool, ucbr, "x1", 0);
	int y1 = get_i32 (tool, ucbr, "y1", 0);
	int x2 = get_i32 (tool, ucbr, "x2", 0);
	int y2 = get_i32 (tool, ucbr, "y2", 0);
	if (x1 == INT32_MIN || y1 == INT32_MIN || x2 == INT32_MIN || y2 == INT32_MIN) return;
	char button[32] = "left";
	if (!get_str (tool, ucbr, "button", button, sizeof button, false)) return;
	int duration_ms = get_i32 (tool, ucbr, "duration_ms", 300);
	if (duration_ms == INT32_MIN) return;
	struct wintest_input_job j = { hwnd, x1, y1, x2, y2, button, 1, duration_ms, 0, NULL,
				       { NULL, 0, 0 }, DRAG };
	run_input (&j, ucbr, "mouse_drag");
}


static void
mouse_scroll_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	int delta = get_i32 (tool, ucbr, "delta", 0);
	if (delta == INT32_MIN) return;
	if (!delta) {
		errf (ucbr, "'delta' is required and must be non-zero");
		return;
	}
	struct wintest_input_job j = { hwnd, 0, 0, 0, 0, NULL, 1, 0, delta, NULL, { NULL, 0, 0 },
				       SCROLL };
	run_input (&j, ucbr, "mouse_scroll");
}


static void
type_text_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	//NOTE: 64 KiB of typed text per call is far beyond any realistic input.
	static char buf[65536];
	if (!get_str (tool, ucbr, "text", buf, sizeof buf, true)) return;
	struct wintest_input_job j = { hwnd, 0, 0, 0, 0, NULL, 1, 0, 0, buf, { NULL, 0, 0 }, TYPE };
	run_input (&j, ucbr, "type_text");
}


static void
press_keys_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	struct wintest_input_job j = { hwnd, 0, 0, 0, 0, NULL, 1, 0, 0, NULL, { NULL, 0, 0 }, KEYS };
	if (!parse_str_array (tool, ucbr, "keys", &j.keys)) return;
	if (!j.keys.n) {
		errf (ucbr, "'keys' is empty");
		return;
	}
	bool ok = run_input (&j, ucbr, "press_keys");
	for (size_t i = 0; i < j.keys.n; i++) free (j.keys.v[i]);
	free (j.keys.v);
	if (ok) textf (ucbr, "keys released");
}


//
//	capture
//

struct wintest_shot_job {
	HWND hwnd;
	int frames;
	int fps;
	uint8_t** pngs;		// [frames], malloc'd
	size_t* lens;		// [frames]
	size_t total;
	int real_w;
	int real_h;
	double scale;		// session scale in effect
	bool scaled_down;
};


static int
wintest_shot_run (void* a)
{
	struct wintest_shot_job* j = (struct wintest_shot_job*) a;
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return -100;

	double scale = wintest_scale;
	ULONGLONG t0 = GetTickCount64 ();
	for (int i = 0; i < j->frames; i++) {
		if (j->frames > 1 && i) {
			ULONGLONG target = t0 + (ULONGLONG) i * 1000 / (ULONGLONG) j->fps;
			ULONGLONG now = GetTickCount64 ();
			if (target > now) Sleep ((DWORD) (target - now));
		}
		struct wintest_bmp bmp = { 0 };
		if (wintest_capture_window (j->hwnd, &bmp)) return -1;
		if (!j->real_w) {
			j->real_w = (int) bmp.w;
			j->real_h = (int) bmp.h;
		}
		//NOTE: past the payload cap, keep halving so a long slideshow stays
		//NOTE: deliverable; the text lines report what happened.
		if (j->total >= WINTEST_CAPTURE_MAX_BYTES && scale > 0.125) {
			scale /= 2.0;
			j->scaled_down = true;
		}
		if (scale < 1.0) wintest_bmp_scale (&bmp, scale);
		uint8_t* png = NULL;
		size_t len = 0;
		int rc = wintest_bmp_png (&bmp, &png, &len);
		free (bmp.px);
		if (rc) return -1;
		j->pngs[i] = png;
		j->lens[i] = len;
		j->total += len;
	}
	j->scale = scale;
	return 0;
}


static void
shot_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr, int frames_default, int fps_default)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	int fps = fps_default ? fps_default : get_i32 (tool, ucbr, "fps", 5);
	int frames = frames_default ? frames_default : get_i32 (tool, ucbr, "frames", 5);
	if (fps == INT32_MIN || frames == INT32_MIN) return;
	if (fps < 1) fps = 1;
	if (fps > WINTEST_CAPTURE_FPS_CAP) fps = WINTEST_CAPTURE_FPS_CAP;
	if (frames < 1) frames = 1;
	if (frames > WINTEST_CAPTURE_FRAMES_CAP) frames = WINTEST_CAPTURE_FRAMES_CAP;

	struct wintest_shot_job j = { hwnd, frames, fps, NULL, NULL, 0, 0, 0, wintest_scale, false };
	j.pngs = calloc ((size_t) frames, sizeof *j.pngs);
	j.lens = calloc ((size_t) frames, sizeof *j.lens);
	if (!j.pngs || !j.lens) {
		free (j.pngs);
		free (j.lens);
		errf (ucbr, "out of memory");
		return;
	}
	int rc = wintest_agent_run (wintest_shot_run, &j);
	if (rc == -100) {
		errf (ucbr, "hwnd %llu is not a window on the agent desktop",
		      (unsigned long long) (intptr_t) hwnd);
		goto done;
	}
	if (rc) {
		errf (ucbr, "capture failed (window too large, or gone?)");
		goto done;
	}
	for (int i = 0; i < frames; i++) {
		char head[256];
		snprintf (head, sizeof head,
			  "frame %d/%d: %dx%d image, %zu bytes (window %dx%d real, scale %g%s)",
			  i + 1, frames, wintest_scaled_coord (j.real_w), wintest_scaled_coord (j.real_h),
			  j.lens[i], j.real_w, j.real_h, j.scale, j.scaled_down ? ", auto-halved" : "");
		textf (ucbr, "%s", head);
		mcpc_ucbr_toolcall_add_image (ucbr, j.pngs[i], j.lens[i], "image/png");
	}
done:
	for (int i = 0; i < frames; i++) free (j.pngs[i]);
	free (j.pngs);
	free (j.lens);
}


static void
screenshot_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	shot_call (tool, ucbr, 1, 0);
}


static void
capture_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	shot_call (tool, ucbr, 0, 0);
}


//
//	text, kill, shutdown
//

struct wintest_text_job {
	HWND hwnd;
	char* buf;
	size_t cap;
	size_t len;
};


static int
wintest_text_run (void* a)
{
	struct wintest_text_job* j = (struct wintest_text_job*) a;
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return -100;
	return wintest_get_text (j->hwnd, j->buf, j->cap, &j->len);
}


static void
get_text_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = get_hwnd (tool, ucbr);
	if (!hwnd) return;
	struct wintest_text_job j = { hwnd, NULL, 0, 0 };
	j.buf = malloc (256 * 1024);
	if (!j.buf) {
		errf (ucbr, "out of memory");
		return;
	}
	j.cap = 256 * 1024;
	int rc = wintest_agent_run (wintest_text_run, &j);
	if (rc == -100)
		errf (ucbr, "hwnd %llu is not a window on the agent desktop",
		      (unsigned long long) (intptr_t) hwnd);
	else if (rc)
		errf (ucbr, "get_text failed");
	else
		textf (ucbr, "%s", j.buf);
	free (j.buf);
}


struct wintest_kill_job { DWORD pid; };

static int
wintest_kill_run (void* a)
{
	return wintest_kill_pid (((struct wintest_kill_job*) a)->pid);
}


static void
kill_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	int32_t pid = 0;
	if (mcpc_tool_get_tpropval_i32 (tool, "pid", &pid) != MCPC_EC_0 || pid <= 0) {
		errf (ucbr, "'pid' is a required positive integer");
		return;
	}
	struct wintest_kill_job j = { (DWORD) pid };
	//NOTE: recorder hook: kill ends the app; the after frame catches what is
	//NOTE: left of the desktop (usually nothing).
	ULONGLONG seq = 0;
	if (wintest_rec_active ()) {
		char detail[64];
		snprintf (detail, sizeof detail, "pid=%d", (int) pid);
		seq = wintest_rec_event ("kill", detail, NULL);
		if (seq)
			wintest_rec_shot (REC_ACTION, seq, true);
	}
	int krc = wintest_agent_run (wintest_kill_run, &j);
	if (seq) {
		wintest_rec_set_rc (seq, krc);
		wintest_rec_shot (REC_ACTION, seq, false);
	}
	if (krc)
		errf (ucbr, "kill failed: no such process or access denied");
	else
		textf (ucbr, "killed pid=%d", (int) pid);
}


//
//	auto-capture
//

static void
autocapture_start_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	int every_ms = get_i32 (tool, ucbr, "every_ms", 0);
	int before = get_i32 (tool, ucbr, "before", 1);
	int after = get_i32 (tool, ucbr, "after", 1);
	int max_frames = get_i32 (tool, ucbr, "max_frames", WINTEST_REC_DEFAULT_FRAMES);
	if (every_ms == INT32_MIN || before == INT32_MIN || after == INT32_MIN ||
	    max_frames == INT32_MIN)
		return;
	if (every_ms < 0) every_ms = 0;
	bool clamped = false;
	if (every_ms && every_ms < WINTEST_REC_MIN_INTERVAL) {
		//NOTE: the time trigger rides the agent thread's 200 ms idle tick.
		every_ms = WINTEST_REC_MIN_INTERVAL;
		clamped = true;
	}
	if (max_frames < 1) max_frames = 1;
	if (max_frames > WINTEST_REC_MAX_FRAMES) max_frames = WINTEST_REC_MAX_FRAMES;
	if (!every_ms && !before && !after) {
		errf (ucbr, "configure at least one trigger: every_ms > 0, or before/after");
		return;
	}
	if (wintest_rec_begin (every_ms, before != 0, after != 0, max_frames)) {
		errf (ucbr, "autocapture is already running; stop it first");
		return;
	}
	//NOTE: the initial capture, through the same grab path (front window,
	//NOTE: dedup set fresh so it always lands).
	wintest_rec_shot (REC_INIT, 0, true);
	textf (ucbr, "autocapture started: every_ms=%d, before=%d, after=%d, max_frames=%d; "
	       "initial frame captured%s",
	       every_ms, before != 0, after != 0, max_frames,
	       clamped ? " (every_ms clamped to the 200 ms tick)" : "");
}


// The trigger's manifest name: "action#2 before" for action frames, the rest
// are single words.
static const char*
rec_trigger_desc (const struct wintest_rec_frame* f)
{
	static char tmp[64];
	switch (f->trigger) {
		case REC_INIT:	return "init";
		case REC_TIME:	return "time";
		case REC_STOP:	return "stop";
		case REC_ACTION:
			snprintf (tmp, sizeof tmp, "action#%llu %s",
				  (unsigned long long) f->action_seq, f->before ? "before" : "after");
			return tmp;
	}
	return "?";
}


static void
autocapture_stop_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	(void) tool;
	if (!wintest_rec_active ()) {
		errf (ucbr, "autocapture is not running");
		return;
	}
	//NOTE: the final screenshot: the front window at the moment of stopping,
	//NOTE: through the same dedup path as every other frame.
	wintest_rec_shot (REC_STOP, 0, false);
	struct wintest_rec_result res;
	if (wintest_rec_stop (&res)) {
		errf (ucbr, "autocapture is not running");
		return;
	}

	for (size_t i = 0; i < res.nframes; i++) {
		const struct wintest_rec_frame* f = &res.frames[i];
		textf (ucbr,
			"frame %zu/%zu: t=+%llu ms, %s, hwnd=%llu title=\"%s\", real %dx%d, "
			"image %dx%d, %zu bytes, scale %g%s",
			i + 1, res.nframes, (unsigned long long) (f->t - res.t0),
			rec_trigger_desc (f),
			(unsigned long long) (intptr_t) f->hwnd, f->title,
			f->real_w, f->real_h, f->img_w, f->img_h, f->len, f->scale,
			f->scaled_down ? ", auto-halved" : "");
		mcpc_ucbr_toolcall_add_image (ucbr, f->png, f->len, "image/png");
	}

	for (size_t i = 0; i < res.nevents; i++) {
		const struct wintest_rec_event* e = &res.events[i];
		char corr[128] = "-";
		size_t off = 0;
		bool any = false;
		for (size_t k = 0; k < res.nframes; k++) {
			const struct wintest_rec_frame* f = &res.frames[k];
			if (f->trigger != REC_ACTION || f->action_seq != e->seq) continue;
			int n = snprintf (corr + off, sizeof corr - off, "%s%zu(%s)",
					  any ? " " : "", k + 1, f->before ? "before" : "after");
			if (n < 0 || (size_t) n >= sizeof corr - off) break;
			off += (size_t) n;
			any = true;
		}
		if (e->detail[0])
			textf (ucbr, "event %llu: t=+%llu ms, %s, hwnd=%llu, %s, rc=%d, frames %s",
				(unsigned long long) e->seq, (unsigned long long) (e->t - res.t0),
				e->tool,
				e->hwnd ? (unsigned long long) (intptr_t) e->hwnd : 0ull, e->detail,
				e->rc, corr);
		else
			textf (ucbr, "event %llu: t=+%llu ms, %s, hwnd=%llu, rc=%d, frames %s",
				(unsigned long long) e->seq, (unsigned long long) (e->t - res.t0),
				e->tool,
				e->hwnd ? (unsigned long long) (intptr_t) e->hwnd : 0ull, e->rc, corr);
	}

	for (size_t i = 0; i < res.nnotes; i++) {
		const struct wintest_rec_note* n = &res.notes[i];
		const char* trig = n->trigger == REC_TIME ? "time"
				 : n->trigger == REC_STOP ? "final" : "action";
		if (n->trigger == REC_ACTION) {
			char buf[128];
			snprintf (buf, sizeof buf, "action#%llu %s",
				  (unsigned long long) n->action_seq, n->before ? "before" : "after");
			trig = buf;	//NOTE: static storage would alias across notes;
			textf (ucbr, "t=+%llu ms, %s capture: no change since frame %zu "
			       "(identical image)",
			       (unsigned long long) (n->t - res.t0), buf, n->dup_of + 1);
			continue;
		}
		textf (ucbr, "t=+%llu ms, %s capture: no change since frame %zu (identical image)",
			(unsigned long long) (n->t - res.t0), trig, n->dup_of + 1);
	}

	textf (ucbr, "autocapture stopped: %zu frames (%zu duplicate captures suppressed), "
	       "%zu events, %.1f MiB of images",
	       res.nframes, res.duplicates, res.nevents, (double) res.total_bytes / (1024.0 * 1024.0));
	if (res.capped)
		textf (ucbr, "frame cap reached: later triggers recorded events only");
	if (res.hard_capped)
		textf (ucbr, "payload hard cap reached (%u MiB): frames stopped being added",
			(unsigned) (WINTEST_REC_HARD_BYTES >> 20));
	if (res.skipped)
		textf (ucbr, "%zu capture(s) skipped (window gone mid-flight)", res.skipped);
	//NOTE: a suppressed final capture means the current state IS the kept
	//NOTE: frame; say so instead of delivering a duplicate image.
	for (size_t i = 0; i < res.nnotes; i++)
		if (res.notes[i].trigger == REC_STOP) {
			textf (ucbr, "the final state equals frame %zu; no extra image delivered",
			       res.notes[i].dup_of + 1);
			break;
		}
	wintest_rec_result_free (&res);
}


static void
shutdown_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	(void) tool;
	wintest_desktop_cleanup ();
	textf (ucbr, "desktop cleaned up; server shutting down");
	mcpc_server_stop (wintest_sv);
}


//
//	registration
//

enum wintest_pkind { P_STR, P_INT, P_JSON };

struct wintest_tprop {
	const char* name;
	const char* desc;
	enum wintest_pkind kind;
	bool required;
};

#define P_S(n, d)	{ n, d, P_STR, true }
#define P_SO(n, d)	{ n, d, P_STR, false }
#define P_I(n, d)	{ n, d, P_INT, true }
#define P_IO(n, d)	{ n, d, P_INT, false }
#define P_J(n, d)	{ n, d, P_JSON, true }
#define P_JO(n, d)	{ n, d, P_JSON, false }

//NOTE: zero-length array (GNU extension) for tools that take no arguments.
static const struct wintest_tprop none_props[] = { };

#define HWND_PROP P_J("hwnd", "Window handle (decimal), exactly as list_windows reports it.")

static const struct wintest_tprop launch_props[] = {
	P_S ("path", "Executable path or name resolvable on PATH (e.g. \"C:/Windows/System32/notepad.exe\", \"calc\")."),
	P_JO ("args", "Argument array, each element a string."),
	P_SO ("cwd", "Working directory for the child process."),
	P_IO ("wait_ms", "Milliseconds to wait for the first window (default 3000, max 20000); the wait also ends early if the process exits without a window."),
};

static const struct wintest_tprop shot_props[] = { HWND_PROP };

static const struct wintest_tprop capture_props[] = {
	HWND_PROP,
	P_IO ("fps", "Frames per second (default 5, max 10)."),
	P_IO ("frames", "Number of frames (default 5, max 20)."),
};

static const struct wintest_tprop move_props[] = {
	HWND_PROP,
	P_I ("x", "Scaled-space x of the point in the window's image (0 = left edge of its screenshot)."),
	P_I ("y", "Scaled-space y of the point in the window's image (0 = top edge of its screenshot)."),
};

static const struct wintest_tprop click_props[] = {
	HWND_PROP,
	P_I ("x", "Scaled-space x of the point in the window's image (0 = left edge of its screenshot)."),
	P_I ("y", "Scaled-space y of the point in the window's image (0 = top edge of its screenshot)."),
	P_SO ("button", "left (default), right or middle."),
	P_IO ("clicks", "1 (default) or 2 for a double click."),
};

static const struct wintest_tprop drag_props[] = {
	HWND_PROP,
	P_I ("x1", "Scaled-space x of the press point in the window's image."),
	P_I ("y1", "Scaled-space y of the press point in the window's image."),
	P_I ("x2", "Scaled-space x of the release point in the window's image."),
	P_I ("y2", "Scaled-space y of the release point in the window's image."),
	P_SO ("button", "left (default), right or middle."),
	P_IO ("duration_ms", "Drag duration in milliseconds (default 300)."),
};

static const struct wintest_tprop scroll_props[] = {
	HWND_PROP,
	P_I ("delta", "Wheel notches: positive up, negative down."),
};

static const struct wintest_tprop type_props[] = {
	HWND_PROP,
	P_S ("text", "UTF-8 text to type."),
};

static const struct wintest_tprop keys_props[] = {
	HWND_PROP,
	P_J ("keys", "Key names in press order, e.g. [\"ctrl\",\"shift\",\"s\"]."),
};

static const struct wintest_tprop winmove_props[] = {
	HWND_PROP,
	P_I ("x", "Scaled-space x of the window's new top-left corner (screen space)."),
	P_I ("y", "Scaled-space y of the window's new top-left corner (screen space)."),
};

static const struct wintest_tprop resize_props[] = {
	HWND_PROP,
	P_I ("width", "New width in scaled pixels."),
	P_I ("height", "New height in scaled pixels."),
};

static const struct wintest_tprop hwnd_props[] = { HWND_PROP };

static const struct wintest_tprop close_props[] = {
	HWND_PROP,
	P_IO ("timeout_ms", "Milliseconds to wait for the window to close before terminating its process (default 3000)."),
};

static const struct wintest_tprop kill_props[] = {
	P_I ("pid", "Process id to terminate."),
};

static const struct wintest_tprop wait_props[] = {
	P_IO ("pid", "Match windows of this process id."),
	P_SO ("title_contains", "Match windows whose title contains this substring."),
	P_SO ("class", "Match windows of this window class."),
	P_IO ("timeout_ms", "Milliseconds to poll (default 10000, max 120000)."),
};

static const struct wintest_tprop rec_start_props[] = {
	P_IO ("every_ms",
	       "Time trigger: one frame every this many ms, driven by the agent thread's 200 ms "
	       "idle tick (values below 200 are clamped); 0 (default) disables it."),
	P_IO ("before", "Capture before every state-changing tool call (default 1)."),
	P_IO ("after", "Capture after every state-changing tool call (default 1)."),
	P_IO ("max_frames",
	       "Frame cap (default 120, max 500); at the cap events keep recording but frames stop."),
};

struct wintest_toolent {
	const char* name;
	const char* desc;
	mcpc_tcallcb_t cb;
	const struct wintest_tprop* props;
	size_t nprops;
};

#define T(name, desc, cb, props)	{ name, desc, cb, props, countof (props) }

static const struct wintest_toolent wintest_tooltable[] = {
	T ("launch",
	  "Launch a Windows application on the private agent desktop and wait for its first "
	  "window. Returns the pid and the desktop's window list.",
	  launch_call, launch_props),
	T ("list_windows",
	  "List the top-level windows of the launched apps on the agent desktop "
	  "(hwnd, pid, title, class, rect). Message boxes and other windows the "
	  "apps own are included; anything else is disregarded. The topmost "
	  "window in z-order is marked [front]; that is a z-order marker, not "
	  "an activation state, and input does not need a window to be [front].",
	  list_windows_call, none_props),
	T ("screenshot",
	  "Capture the window as a PNG image (PrintWindow, works off-screen).",
	  screenshot_call, shot_props),
	T ("capture",
	  "Slideshow: capture the window repeatedly at a fixed rate and return all frames as "
	  "PNG images, for watching real-time changes.",
	  capture_call, capture_props),
	T ("mouse_move", "Move the pointer to an image point of the window (screenshot-pixel "
	  "space; the hidden desktop has no cursor of its own).",
	  mouse_move_call, move_props),
	T ("mouse_click",
	  "Click at an image point of the window (screenshot-pixel space, 0,0 = top-left of its "
	  "screenshot). button: left|right|middle. clicks: 1 or 2 (double click).",
	  mouse_click_call, click_props),
	T ("mouse_drag",
	  "Press at image point (x1,y1), drag to (x2,y2) over duration_ms, release.",
	  mouse_drag_call, drag_props),
	T ("mouse_scroll",
	  "Scroll wheel over the window: positive delta = up, negative = down, in notches.",
	  mouse_scroll_call, scroll_props),
	T ("type_text", "Type a UTF-8 string into the window as keystrokes.", type_text_call, type_props),
	T ("press_keys",
	  "Press a key chord in order and release in reverse. Keys go to the focused "
	  "control, or to the control last clicked on this window when the app "
	  "reports no focus. Key names: ctrl, alt, shift, "
	  "win, enter, esc, tab, space, backspace, delete, insert, home, end, pgup, pgdn, "
	  "up, down, left, right, f1..f24, or single letters/digits.",
	  press_keys_call, keys_props),
	T ("move_window", "Move the window to (x,y) in scaled screen space.", move_window_call, winmove_props),
	T ("resize_window", "Resize the window to width x height in scaled pixels.",
	  resize_window_call, resize_props),
	T ("minimize_window", "Minimize the window.", minimize_window_call, hwnd_props),
	T ("maximize_window", "Maximize the window.", maximize_window_call, hwnd_props),
	T ("restore_window", "Restore the window from minimized/maximized.", restore_window_call, hwnd_props),
	T ("bring_to_front", "Make the window the agent desktop's foreground (active) window "
	  "and try to raise its z-order to the top. The raise may not commit on a "
	  "private desktop; input and capture never depend on it, so treat this as "
	  "switching which window the desktop keeps active.",
	  bring_to_front_call, hwnd_props),
	T ("close_window",
	  "Ask the window to close (WM_CLOSE); terminates its process if it lingers.",
	  close_window_call, close_props),
	T ("kill", "Terminate a process by pid.", kill_call, kill_props),
	T ("wait_for_window",
	  "Poll until a window matches pid, title_contains or class (at least one).",
	  wait_for_window_call, wait_props),
	T ("get_text",
	  "Read the window title, its child controls' texts (WM_GETTEXT) and a UI Automation "
	  "name/value peek.",
	  get_text_call, hwnd_props),
	T ("autocapture_start",
	  "Start an auto-capture recording: an initial frame is taken immediately, then frames "
	  "arrive from the time trigger (every_ms) and/or action triggers (before/after every "
	  "state-changing tool call). The front window is the target, identical frames are "
	  "suppressed (noted in the manifest), and autocapture_stop delivers every unique frame "
	  "plus a manifest of what happened.",
	  autocapture_start_call, rec_start_props),
	T ("autocapture_stop",
	  "Stop the auto-capture recording: takes one final screenshot of the front window "
	  "(through the same duplicate check), then returns all kept frames as PNG images and a "
	  "manifest: per frame (time, trigger, window, sizes, scale), per action event (tool, "
	  "details, rc, correlated frames) and per suppressed duplicate (\"no change since "
	  "frame N\").",
	  autocapture_stop_call, none_props),
	T ("shutdown",
	  "Close every app launched on the agent desktop, destroy the desktop and stop the "
	  "server.",
	  shutdown_call, none_props),
};


static bool
add_tool (mcpc_server_t* sv, const struct wintest_toolent* e)
{
	mcpc_tool_t* t = mcpc_tool_new2 (e->name, e->desc);
	if (!t) return false;
	for (size_t i = 0; i < e->nprops; i++) {
		mcpc_anytype_t typ = e->props[i].kind == P_STR ? MCPC_U8STR
				   : e->props[i].kind == P_INT ? MCPC_I32 : MCPC_JSON;
		mcpc_toolprop_t* p = mcpc_toolprop_new2 (e->props[i].name, e->props[i].desc, typ);
		if (!p) return false;
		mcpc_toolprop_set_required (p, e->props[i].required);
		mcpc_tool_add_toolprop (t, p);
	}
	mcpc_tool_set_call_cb (t, e->cb);
	return mcpc_server_add_tool (sv, t) == MCPC_EC_0;
}


#define COORD_NOTE "Coordinates are in screenshot-pixel space (the space images and reported rects use)."

int
wintest_tools_register (struct mcpc_server* sv_)
{
	mcpc_server_t* sv = (mcpc_server_t*) sv_;
	wintest_sv = sv;

	mcpc_server_set_instructions (sv,
		"wintest drives Windows applications on a private desktop away from the user's "
		"screen and input devices. " COORD_NOTE " Every image is accompanied by a text line "
		"giving its size, the window's real size and the scale factor.");

	for (size_t i = 0; i < countof (wintest_tooltable); i++)
		if (!add_tool (sv, &wintest_tooltable[i])) return -1;
	return 0;
}
