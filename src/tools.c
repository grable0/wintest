// wintest MCP tool layer: registers every tool on the mcpc server and runs
// the call pipelines. mcpc owns framing and schemas; each callback validates
// arguments, posts one job to the agent thread (all Win32 desktop work lives
// there) and formats the result. Images go back as PNG image content blocks;
// every geometry report gives scaled-space and real-pixel values.

#include "wintest.h"
//NOTE: the hook block's clipboard cap (WINTEST_HOOK_CLIP_CAP), which the tool's
//NOTE buffers are sized from: the block and the tool must never disagree about
//NOTE how much a clipboard holds.
#include "wintest_hook.h"

#include <mcpc/mcpc.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


//NOTE: the build defines __USE_MINGW_ANSI_STDIO=0 (see the Makefile), so the
//NOTE printf family is the CRT's and gcc's format checker no longer accepts %z
//NOTE in a direct snprintf. The CRT prints %z and %llu correctly; the checker
//NOTE is what is wrong, and size_t counts go out as %llu with a cast to keep
//NOTE the build warning-free. The textf/errf/wintest_append helpers keep their
//NOTE own format attribute and still take %zu.

static mcpc_server_t* wintest_sv;	// kept for the shutdown tool


// The text the two big reads write into (describe_window's block and the UIA
// tree), one per agent thread rather than one malloc per call.
//
//NOTE: the agent thread is the only writer and the caller only reads what it
//NOTE left behind, so the buffer can outlive the call. Per thread because a
//NOTE retired agent thread keeps writing into whatever it was given: with one
//NOTE shared buffer the wedged job and the thread that replaced it would write
//NOTE over each other's answer. Nothing here is freed — the block belongs to the
//NOTE thread that owns it, and a wedged one takes its own with it instead of
//NOTE leaking a malloc nobody can name.
static _Thread_local char wread_buf[WINTEST_READ_BUF];

//NOTE: set_clipboard's two big buffers, per thread like wread_buf and for the
//NOTE same reasons. The reply quotes whole clipboards — a broadcast reads every
//NOTE hooked app's, and a 64 KiB binary is 87384 characters of base64 — so it
//NOTE goes out through mcpc_ucbr_toolcall_add_text_printf8 directly: textf
//NOTE stages through 8 KiB and would cut the content. The read buffer holds one
//NOTE app's block bytes on their way into the reply.
static _Thread_local char wclip_buf[163840];
static _Thread_local uint8_t wclip_read[WINTEST_HOOK_CLIP_CAP];

//NOTE: get_output/grep_output's reply buffers, per thread like the two above and
//NOTE for the same reasons: a ring holds up to WINTEST_OUTPUT_CAP bytes and the
//NOTE reply goes straight out through add_text_printf8 (textf stages 8 KiB).
//NOTE wout_scratch is grep's line-scan copy of one ring.
static _Thread_local char wout_buf[WINTEST_OUTPUT_CAP + 64];
static _Thread_local char wout_scratch[WINTEST_OUTPUT_CAP + 1];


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


// When wintest_agent_run fails without the job ever running (the agent thread
// died, or the queue was busy), the job's text buffer stays empty and the
// client would get silence. Give it the cause instead.
static void
agent_failure_text (char* text, size_t cap, int rc)
{
	if (rc >= 0 || text[0] != '\0')
		return;
	const char* why = wintest_agent_dead_reason ();
	snprintf (text, cap, "failed: %s", why[0] ? why : "agent thread unavailable");
}


// WT_EH_ABANDONED is wintest_agent_run's "the job outlived its deadline": the
// agent thread was wedged inside a Win32 call into an app that stopped answering,
// and a replacement took the queue over. True when rc was that, having said so.
//
//NOTE: report_job_rc below says this too, for the tools that work on a window;
//NOTE the ones that do not (launch, list_windows, wait_for_window, kill) have no
//NOTE hwnd to name and call this directly.
static bool
wedge_failure (mcpc_ucbr_t* ucbr, const char* what, int rc)
{
	if (rc != WT_EH_ABANDONED) return false;
	errf (ucbr, "%s did not finish in %u ms: the app it asked is not answering, so "
		    "the call was abandoned and a replacement agent thread took over "
		    "(whatever it had already done still stands)",
	      what, (unsigned) WINTEST_JOB_DEADLINE_MS);
	return true;
}


// The one place a job's status becomes a sentence, so every tool says the same
// thing about the same failure.
//
// Returns 1 when the job was abandoned at the deadline: the caller frees
// nothing, because the wedged job still points at every buffer it was given and
// freeing one from under it is a use-after-free on the agent thread. Returns 0
// when a shared status was reported here, so the caller cleans up and stops.
// Returns -1 for anything else, success included: the caller reports its own
// piece (an op's status line, a job's text buffer) and decides what to free.
static int
report_job_rc (mcpc_ucbr_t* ucbr, const char* what, int rc, HWND hwnd)
{
	if (rc == WT_EH_ABANDONED) {
		wedge_failure (ucbr, what, rc);
		return 1;
	}
	if (rc == WT_EH_NOT_ON_DESKTOP) {
		errf (ucbr, "%s: hwnd %llu is not a window on the agent desktop", what,
		      (unsigned long long) (intptr_t) hwnd);
		return 0;
	}
	if (rc == WT_EH_UIA_REFUSED) {
		//NOTE: the app's UI thread stopped pumping. UI Automation would wait
		//NOTE for an answer that is not coming, so it is refused; describe_window
		//NOTE reports the thread state, and kill ends the app.
		errf (ucbr, "%s: the app's UI thread is not answering, so UI Automation "
			      "was refused rather than waited on (describe_window reports "
			      "the thread state; kill ends the app)", what);
		return 0;
	}
	if (rc == WT_EH_CAPTURE_ABANDONED) {
		//NOTE: not "too large, or gone": the window is fine, its thread is not.
		errf (ucbr, "%s: the window's thread did not answer within %d ms, so the "
			      "capture was abandoned (describe_window reports the thread "
			      "state; kill ends the app)",
		      what, (int) WINTEST_CAPTURE_DEADLINE_MS);
		return 0;
	}
	return -1;
}


// One window line with dual geometry: the scaled-space rect the agent works
// in, and the real-pixel rect, plus the session scale. The exe base name of
// the owning process comes along ("" unreadable prints as (unknown)).
static void
fmt_window (char* buf, size_t cap, const struct wintest_window* w)
{
	char exe[260] = { 0 };
	wintest_proc_name (w->pid, exe, sizeof exe);
	const char* exn = exe[0] ? exe : "(unknown)";
	if (wintest_scale >= 1.0) {
		snprintf (buf, cap, "hwnd=%llu pid=%u exe=%s title=\"%s\" class=%s rect=%d,%d %dx%d%s%s",
			  (unsigned long long) (intptr_t) w->hwnd, (unsigned) w->pid, exn, w->title,
			  w->cls, (int) w->rect.left, (int) w->rect.top,
			  (int) (w->rect.right - w->rect.left),
			  (int) (w->rect.bottom - w->rect.top), w->minimized ? " [minimized]" : "",
			  w->front ? " [front]" : "");
		return;
	}
	snprintf (buf, cap,
		  "hwnd=%llu pid=%u exe=%s title=\"%s\" class=%s rect=%d,%d %dx%d%s%s "
		  "(real %d,%d %dx%d, scale %g)",
		  (unsigned long long) (intptr_t) w->hwnd, (unsigned) w->pid, exn, w->title, w->cls,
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
	if (*end || !v) {
		errf (ucbr, "'hwnd' is not a number: %s", buf);
		return NULL;
	}
	return (HWND) (intptr_t) v;
}


// Every tool that names a window comes through here, so this is where the idle
// clock of that app starts again: an app the agent is working with is not
// forgotten, and one it never touches is (see wintest_reap_idle).
static HWND
touch_hwnd (HWND hwnd)
{
	if (hwnd) wintest_touch_window (hwnd);
	return hwnd;
}


//NOTE: defined with the debug tool below; forward-declared here so the capture
//NOTE and input tools can ask whether a window's app is under gdb.
static DWORD debug_session_for (DWORD pid);

// The window's app paused by its debugger? Returns the debug session's pid when
// the process that owns hwnd has a session gdb has stopped (state "stopped"),
// else 0. The capture tools refuse on this instead of waiting out the PrintWindow
// deadline — a stopped window thread cannot answer WM_PRINT, and waking the app
// to capture it would run it past the very point being inspected. The input tools
// use it to say the input is queued rather than leave an "ok" that does nothing
// until the app continues.
static DWORD
debug_paused_for_hwnd (HWND hwnd)
{
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	if (!pid) return 0;
	DWORD sess = debug_session_for ((DWORD) pid);
	if (!sess) return 0;
	struct wintest_debug_info info;
	wintest_debug_info_get (sess, &info);
	if (info.have && !strcmp (info.state, "stopped")) return sess;
	return 0;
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
		//NOTE: empty string so callers fall through to their defaults.
		buf[0] = '\0';
		return true;
	}
	size_t len = 0;
	if (mcpc_tool_get_tpropval_u8str (tool, name, buf, cap, &len) != MCPC_EC_0) {
		errf (ucbr, "'%s' is not a string", name);
		return false;
	}
	return true;
}


// A heap copy of s, or NULL when s is empty or the memory is gone.
//
//NOTE: a job runs on a copy of its own struct, and one abandoned at the deadline
//NOTE: keeps running against that copy (see wintest_agent_run) — so any string a
//NOTE: job reads has to outlive the frame that filled it. This is how those
//NOTE: strings are made: the copy belongs to the job, and a call that was
//NOTE: abandoned leaves it to be leaked with the thread that still points at it.
static char*
dup_str (const char* s)
{
	if (!s || !*s) return NULL;
	size_t n = strlen (s) + 1;
	char* d = malloc (n);
	if (d) memcpy (d, s, n);
	return d;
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

	//NOTE: whether the array's ] was seen. Running out of JSON before it means the
	//NOTE arguments were truncated, and a truncated list would otherwise be a
	//NOTE silently shorter one — a chord missing its last key, a launch missing
	//NOTE its last argument — with the call reported as done.
	bool closed = false;
	while (p < end) {
		while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
		if (p < end && *p == ']') { p++; closed = true; break; }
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
		if (p < end && *p == ']') { p++; closed = true; break; }
	}
	free (json);
	if (!closed) {
		for (size_t i = 0; i < out->n; i++) free (out->v[i]);
		free (out->v);
		out->v = NULL;
		out->n = 0;
		errf (ucbr, "'%s' is a truncated array (its ']' is missing)", name);
		return false;
	}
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
	//NOTE: a child control counts too (hit_test reports child hwnds, and
	//NOTE: TBM_GETPOS/BM_CLICK name them): validate through the window's root,
	//NOTE: which for a top-level or owned popup is the window itself. Anything
	//NOTE: whose root is not on the agent desktop stays rejected.
	HWND root = GetAncestor (j->hwnd, GA_ROOT);
	if (!IsWindow (j->hwnd) || !IsWindow (root) ||
	    (!wintest_window_on_desktop (root) && !wintest_window_on_desktop (j->hwnd)))
		return WT_EH_NOT_ON_DESKTOP;
	return j->fn (j->hwnd, j->arg);
}


// Run fn(hwnd) on the agent thread after hwnd validation; reports errors.
// When a recording is running, an event plus configured before/after frames
// wrap the job (detail: a human one-liner, or NULL).
//
//NOTE: arg_size is the size of the caller's own block, copied for the same
//NOTE: reason wintest_agent_run copies the job block: an op abandoned at the
//NOTE: deadline may write into it after this call is over, and the frame it
//NOTE: would write into then belongs to the next call.
//
//NOTE: returns 1 when the op ran and succeeded, 0 when it failed, and -1 when
//NOTE: the call was abandoned at the deadline — then nothing the caller owns
//NOTE: may be freed: the wedged job still points at it all.
static int
run_validated (HWND hwnd, mcpc_ucbr_t* ucbr, const char* what, int (*fn) (HWND, void*), void* arg,
	       size_t arg_size, const char* detail)
{
	void* home = arg;
	void* copy = NULL;
	if (home && arg_size) {
		copy = malloc (arg_size);
		if (!copy) {
			errf (ucbr, "out of memory");
			return 0;
		}
		memcpy (copy, home, arg_size);
		arg = copy;
	}
	struct wintest_validated_job j = { hwnd, fn, arg };
	ULONGLONG seq = wintest_rec_event (what, detail, hwnd);
	if (seq)
		wintest_rec_shot (REC_ACTION, seq, true);
	int rc = wintest_agent_run (wintest_validated_run, &j, sizeof j);
	if (seq) {
		wintest_rec_set_rc (seq, rc);
		wintest_rec_shot (REC_ACTION, seq, false);
	}
	int v = report_job_rc (ucbr, what, rc, hwnd);
	//NOTE: abandoned at the deadline: the copy stays with the wedged job.
	if (v == 1) return -1;
	if (v == 0) return 0;
	//NOTE: the copy comes back even when the op failed: an op that explains what
	//NOTE it could not do — a UIA action's line naming the HRESULT — writes that
	//NOTE into its own block, and dropping it here left the agent with a bare
	//NOTE "failed (status -1)" and nothing about why.
	if (copy && home) memcpy (home, copy, arg_size);
	free (copy);
	if (rc) {
		errf (ucbr, "%s failed (status %d)", what, rc);
		return 0;
	}
	return 1;
}


struct wintest_op { int a; int b; };

static int op_move (HWND h, void* p)	{ struct wintest_op* o = p; return wintest_window_move (h, o->a, o->b); }
static int op_resize (HWND h, void* p)	{ struct wintest_op* o = p; return wintest_window_resize (h, o->a, o->b); }
static int op_minimize (HWND h, void* p)	{ (void) p; return wintest_window_minimize (h); }
static int op_maximize (HWND h, void* p)	{ (void) p; return wintest_window_maximize (h); }
static int op_restore (HWND h, void* p)	{ (void) p; return wintest_window_restore (h); }
static int op_front (HWND h, void* p)	{ (void) p; return wintest_window_bring_to_front (h); }
//NOTE: the close is the agent's own doing, so the app's exit is not news — but
//NOTE a crash on the way out is, and that is wintest_watch's call to make.
static int op_close (HWND h, void* p)	{ struct wintest_op* o = p; wintest_expect_window (h); return wintest_window_close (h, o->a); }


static void
set_window_rect_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	bool has_x = mcpc_tool_has_tpropval (tool, "x");
	bool has_y = mcpc_tool_has_tpropval (tool, "y");
	bool has_w = mcpc_tool_has_tpropval (tool, "width");
	bool has_h = mcpc_tool_has_tpropval (tool, "height");
	if (has_x != has_y) {
		errf (ucbr, "give both 'x' and 'y', or neither");
		return;
	}
	if (has_w != has_h) {
		errf (ucbr, "give both 'width' and 'height', or neither");
		return;
	}
	if (!has_x && !has_w) {
		errf (ucbr, "give at least one of the x/y or width/height pairs");
		return;
	}
	int x = 0, y = 0;
	if (has_x) {
		x = get_i32 (tool, ucbr, "x", 0);
		y = get_i32 (tool, ucbr, "y", 0);
		if (x == INT32_MIN || y == INT32_MIN) return;
	}
	int w = 0, h = 0;
	if (has_w) {
		w = get_i32 (tool, ucbr, "width", 0);
		h = get_i32 (tool, ucbr, "height", 0);
		if (w == INT32_MIN || h == INT32_MIN) return;
		if (w <= 0 || h <= 0) {
			errf (ucbr, "'width' and 'height' must be positive");
			return;
		}
	}
	if (has_x) {
		struct wintest_op o = { wintest_real_coord (x), wintest_real_coord (y) };
		char detail[128];
		snprintf (detail, sizeof detail, "x=%d y=%d", o.a, o.b);
		if (run_validated (hwnd, ucbr, "set_window_rect", op_move, &o, sizeof o, detail) <= 0)
			return;
		textf (ucbr, "moved to real %d,%d (scaled %d,%d)", o.a, o.b, x, y);
	}
	if (has_w) {
		struct wintest_op o = { wintest_real_coord (w), wintest_real_coord (h) };
		char detail[128];
		snprintf (detail, sizeof detail, "w=%d h=%d", o.a, o.b);
		if (run_validated (hwnd, ucbr, "set_window_rect", op_resize, &o, sizeof o, detail) <= 0)
			return;
		textf (ucbr, "resized to real %dx%d (scaled %dx%d)", o.a, o.b, w, h);
	}
}


static void
window_state_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	char action[32] = { 0 };
	if (!get_str (tool, ucbr, "action", action, sizeof action, true)) return;
	int (*op) (HWND, void*);
	const char* done;
	if (!strcmp (action, "minimize")) {
		op = op_minimize;
		done = "minimized";
	} else if (!strcmp (action, "maximize")) {
		op = op_maximize;
		done = "maximized";
	} else if (!strcmp (action, "restore")) {
		op = op_restore;
		done = "restored";
	} else if (!strcmp (action, "front")) {
		op = op_front;
		done = "brought to front on the agent desktop";
	} else {
		errf (ucbr, "'action' must be minimize, maximize, restore or front, got \"%s\"",
		      action);
		return;
	}
	if (run_validated (hwnd, ucbr, "window_state", op, NULL, 0, action) == 1)
		textf (ucbr, "%s", done);
}


static void
close_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	int timeout_ms = get_i32 (tool, ucbr, "timeout_ms", 3000);
	if (timeout_ms == INT32_MIN) return;
	if (timeout_ms < 0) timeout_ms = 0;
	//NOTE: a job cannot outlive the agent thread's deadline anyway (it is retired
	//NOTE at WINTEST_JOB_DEADLINE_MS and the call answered WT_EH_ABANDONED), so
	//NOTE waiting past it would only be waiting to be abandoned.
	if (timeout_ms > WINTEST_JOB_DEADLINE_MS) timeout_ms = WINTEST_JOB_DEADLINE_MS;
	struct wintest_op o = { timeout_ms, 0 };
	char detail[64];
	snprintf (detail, sizeof detail, "timeout_ms=%d", timeout_ms);
	if (run_validated (hwnd, ucbr, "close_window", op_close, &o, sizeof o, detail) == 1)
		textf (ucbr, "closed");
}


//
//	launch / list / wait
//

struct wintest_launch_job {
	char* path;			// heap: see dup_str
	struct wintest_strs args;
	char* cwd;			// heap: see dup_str
	int wait_ms;
	int hook;			// inject the input hook (default 1)
	int debug;			// launch under gdb (default 0)
	DWORD pid;
	DWORD exit_code;		// when the child exited before showing a window
	DWORD window_pid;		// the pid whose window ended the wait
	DWORD desc_pid;			// first live process the child spawned, if any
	int debug_rc;			// wintest_debug_start's result (0 = attached,
					// -1 no gdb, -2 the attach failed)
	char hook_note[1024];		// the reply's one-line hook note (empty = silent)
	char debug_note[1024];		// the reply's one-line debug note: a configured
					// gdb source that was not used or not found
					// at all (empty = silent)
	char text[2048];
};


static int
wintest_launch_run (void* a)
{
	struct wintest_launch_job* j = (struct wintest_launch_job*) a;
	int rc = wintest_launch_agent (j->path, (const char* const*) j->args.v, j->args.n, j->cwd,
				       j->wait_ms, j->hook, j->debug, &j->pid, &j->exit_code,
				       &j->window_pid, &j->desc_pid, &j->debug_rc,
				       j->hook_note, sizeof j->hook_note,
				       j->debug_note, sizeof j->debug_note);
	if (rc < 0) {
		snprintf (j->text, sizeof j->text, "launch failed: CreateProcess error %d", -rc);
		return -1;
	}
	if (rc == 0) {
		if (j->window_pid && j->window_pid != j->pid)
			snprintf (j->text, sizeof j->text,
				  "launched pid=%u, window is up (shown by spawned pid=%u)",
				  (unsigned) j->pid, (unsigned) j->window_pid);
		else
			snprintf (j->text, sizeof j->text, "launched pid=%u, window is up",
				  (unsigned) j->pid);
	} else if (rc == 2) {
		snprintf (j->text, sizeof j->text,
			  "launched pid=%u but the process exited without showing a window "
			  "(exit code 0x%08lx); it is probably a stub or a launcher whose real "
			  "app needs a desktop we cannot provide",
			  (unsigned) j->pid, (unsigned long) j->exit_code);
		//NOTE: STATUS_DLL_INIT_FAILED is the signature of a desktop that the
		//NOTE child could not initialize on (window-station/desktop access, or
		//NOTE desktop-heap exhaustion — MS KB 184802), not a stub app.
		if (j->exit_code == (DWORD) STATUS_DLL_INIT_FAILED)
			strncat (j->text,
				  "\nexit code 0xC0000142: the process could not initialize on "
				  "this desktop — a window-station/desktop access or "
				  "desktop-heap problem (MS KB 184802), not a stub app.",
				  sizeof j->text - strlen (j->text) - 1);
		//NOTE: any other failure status is a fault inside the process it started
		//NOTE: (an access violation, heap corruption, ...), so blaming the
		//NOTE: desktop would send the reader the wrong way. This box's IFEO
		//NOTE: notepad shim lands here: it corrupts its own command-line copy
		//NOTE: before it can start the editor.
		else if ((j->exit_code & WT_STATUS_SEVERITY_BIT) != 0) {
			char extra[192];
			snprintf (extra, sizeof extra,
				  "\nexit code 0x%08lx is a fault inside the launched process "
				  "itself (access violation, heap corruption or similar), not a "
				  "desktop problem: nothing it spawned was left running.",
				  (unsigned long) j->exit_code);
			strncat (j->text, extra, sizeof j->text - strlen (j->text) - 1);
		}
	} else {
		snprintf (j->text, sizeof j->text,
			  "launched pid=%u but no window appeared within %d ms; the process may "
			  "still be starting or may spawn its window in another process",
			  (unsigned) j->pid, j->wait_ms);
		if (j->desc_pid) {
			char extra[192];
			snprintf (extra, sizeof extra,
				  "\nthe launched process exited; a process it spawned (pid=%u) "
				  "may still be starting — try list_windows again",
				  (unsigned) j->desc_pid);
			strncat (j->text, extra, sizeof j->text - strlen (j->text) - 1);
		}
	}

	//NOTE: the debug:1 note on the reply: the session's fate goes here — the
	//NOTE app runs normally either way, and the reader needs to know whether
	//NOTE the debug tool has something to drive. Neither a missing gdb nor an
	//NOTE attach failure is a launch failure: the app runs un-debugged and
	//NOTE the note says which happened. A configured gdb source (--gdb= or
	//NOTE WINTEST_GDB_PATH) that named no file comes with its own line
	//NOTE (debug_note): which gdb was used instead, or — with no gdb anywhere
	//NOTE — that the server's configuration is wrong, so the agent can tell
	//NOTE the user whose config it is.
	if (j->debug && rc != 2) {
		if (j->debug_rc == 0) {
			strncat (j->text,
				  "\nrunning under gdb (debug session); the app runs normally — "
				  "use the debug tool to control it",
				  sizeof j->text - strlen (j->text) - 1);
			if (j->debug_note[0]) {
				char extra[1280];
				snprintf (extra, sizeof extra, "\n%s", j->debug_note);
				strncat (j->text, extra, sizeof j->text - strlen (j->text) - 1);
			}
		} else if (j->debug_rc == -1) {
			if (j->debug_note[0]) {
				char extra[1280];
				snprintf (extra, sizeof extra, "\ndebug mode failed: %s",
					  j->debug_note);
				strncat (j->text, extra, sizeof j->text - strlen (j->text) - 1);
			} else {
				strncat (j->text,
					  "\ndebug mode failed: no gdb was found (--gdb=PATH, "
					  "WINTEST_GDB_PATH, or gdb.exe on PATH) — the app runs "
					  "un-debugged",
					  sizeof j->text - strlen (j->text) - 1);
			}
		} else {
			strncat (j->text,
				  "\ndebug session failed: the gdb attach did not complete — the app "
				  "runs un-debugged (debug action:status for details)",
				  sizeof j->text - strlen (j->text) - 1);
		}
	}

	//NOTE: the hook's note on the reply: every way an app can end up unhooked
	//NOTE — or hooked after a --hook=/WINTEST_HOOK_DLL miss — is named here,
	//NOTE so the agent is told at launch instead of finding out later from
	//NOTE describe_window. Empty when the hook went in cleanly or was not
	//NOTE asked for.
	if (j->hook_note[0]) {
		char extra[1280];
		snprintf (extra, sizeof extra, "\nhook: %s", j->hook_note);
		strncat (j->text, extra, sizeof j->text - strlen (j->text) - 1);
	}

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
	char cwd[32768] = { 0 };
	if (mcpc_tool_has_tpropval (tool, "cwd") &&
	    !get_str (tool, ucbr, "cwd", cwd, sizeof cwd, false))
		return;

	struct wintest_launch_job j = { NULL, { NULL, 0, 0 }, NULL, wait_ms, 1, 0, 0, 0, 0, 0, 0,
					{ 0 }, { 0 }, { 0 } };
	j.hook = get_i32 (tool, ucbr, "hook", 1);
	if (j.hook == INT32_MIN) return;
	j.debug = get_i32 (tool, ucbr, "debug", 0);
	if (j.debug == INT32_MIN) return;
	j.path = dup_str (path);
	j.cwd = dup_str (cwd);
	if ((path[0] && !j.path) || (cwd[0] && !j.cwd)) {
		errf (ucbr, "out of memory");
		free (j.path);
		free (j.cwd);
		return;
	}
	if (mcpc_tool_has_tpropval (tool, "args") && !parse_str_array (tool, ucbr, "args", &j.args)) {
		free (j.path);
		free (j.cwd);
		return;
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
	int rc = wintest_agent_run (wintest_launch_run, &j, sizeof j);
	if (seq) {
		wintest_rec_set_rc (seq, rc);
		wintest_rec_shot (REC_ACTION, seq, false);
	}
	if (wedge_failure (ucbr, "launch", rc)) {
		//NOTE: abandoned at the deadline: the wedged job still points at the
		//NOTE: argument strings, the path and the cwd.
		return;
	}
	agent_failure_text (j.text, sizeof j.text, rc);
	textf (ucbr, "%s", j.text);
	free (j.path);
	free (j.cwd);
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
	off += (size_t) snprintf (j->text, sizeof j->text,
				  "%lld window(s) on the agent desktop", (long long) n);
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
	int rc = wintest_agent_run (wintest_list_run, &j, sizeof j);
	if (wedge_failure (ucbr, "list_windows", rc)) return;
	agent_failure_text (j.text, sizeof j.text, rc);
	textf (ucbr, "%s", j.text);
}


struct wintest_wait_job {
	DWORD pid;
	//NOTE: inline, not pointers into this frame: a job abandoned at the deadline
	//NOTE: keeps reading them (see dup_str).
	char title_contains[WINTEST_TITLE_CAP];
	char cls[WINTEST_CLASS_CAP];
	int timeout_ms;
	struct wintest_window win;
	bool found;
	char text[1200];
};


static int
wintest_wait_run (void* a)
{
	struct wintest_wait_job* j = (struct wintest_wait_job*) a;
	if (wintest_wait_for_window (j->pid, j->title_contains[0] ? j->title_contains : NULL,
				     j->cls[0] ? j->cls : NULL, j->timeout_ms, &j->win)) {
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
		//NOTE: naming the pid is activity on that app: its idle clock starts again.
		wintest_touch_pid (j.pid);
	}
	char title[WINTEST_TITLE_CAP] = { 0 };
	char cls[WINTEST_CLASS_CAP] = { 0 };
	if (!get_str (tool, ucbr, "title_contains", title, sizeof title, false)) return;
	if (!get_str (tool, ucbr, "class", cls, sizeof cls, false)) return;
	snprintf (j.title_contains, sizeof j.title_contains, "%s", title);
	snprintf (j.cls, sizeof j.cls, "%s", cls);
	int timeout_ms = get_i32 (tool, ucbr, "timeout_ms", 10000);
	if (timeout_ms == INT32_MIN) return;
	if (timeout_ms < 0) timeout_ms = 0;
	if (timeout_ms > 120000) timeout_ms = 120000;
	j.timeout_ms = timeout_ms;
	if (!j.pid && !j.title_contains[0] && !j.cls[0]) {
		errf (ucbr, "give at least one of pid, title_contains, class");
		return;
	}
	int rc = wintest_agent_run (wintest_wait_run, &j, sizeof j);
	if (wedge_failure (ucbr, "wait_for_window", rc)) return;
	agent_failure_text (j.text, sizeof j.text, rc);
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
	char button[32];	// inline: a job abandoned at the deadline keeps reading it
	int clicks;
	int duration_ms;
	int hold_ms;
	int delta;
	int mode;			// WINTEST_INPUT_MODE_*: which path this call takes
	char* text;			// heap (dup_str) for TYPE; freed unless abandoned
	struct wintest_strs keys;	// heap, malloc'd per key
	//NOTE: what a click on the frame turned out to be (the command posted, or
	//NOTE: the gesture it was); filled by wintest_input_click, read by
	//NOTE: run_input so the agent is told instead of getting a bare "ok".
	const char* frame;
	enum { MOVE, CLICK, DRAG, SCROLL, TYPE, KEYS } kind;
	//NOTE: after kind so the positional initialisers in the *_call handlers keep
	//NOTE: their meaning; the TYPE handler sets replace by name (the init value
	//NOTE: is the default).
	bool replace;			// TYPE: select an edit's content before typing
};


static int
wintest_input_run (void* a)
{
	struct wintest_input_job* j = (struct wintest_input_job*) a;
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return WT_EH_NOT_ON_DESKTOP;
	switch (j->kind) {
		case MOVE:   return wintest_input_move (j->hwnd, j->x, j->y, j->mode);
		case CLICK: {
			int rc = wintest_input_click (j->hwnd, j->x, j->y, j->button,
						      j->clicks, j->mode, &j->frame);
			//NOTE: a frame gesture is not a failure: the point was
			//NOTE: understood, and run_input says what it was through
			//NOTE: j->frame. Only a real error stays an error.
			if (rc == 1) rc = 0;
			return rc;
		}
		case DRAG:   return wintest_input_drag (j->hwnd, j->x, j->y, j->x2, j->y2, j->button,
							j->duration_ms, j->mode);
		case SCROLL: return wintest_input_scroll (j->hwnd, j->delta, j->mode);
		case TYPE:   return wintest_input_type_text (j->hwnd, j->text, j->mode, j->replace);
		case KEYS:   return wintest_input_press_keys (j->hwnd, (const char* const*) j->keys.v,
							      j->keys.n, j->hold_ms, j->mode);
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
			snprintf (buf, cap, "x=%d y=%d button=%s clicks=%d", j->x, j->y,
				  *j->button ? j->button : "left", j->clicks);
			break;
		case DRAG:
			snprintf (buf, cap, "x1=%d y1=%d x2=%d y2=%d button=%s duration_ms=%d",
				  j->x, j->y, j->x2, j->y2, *j->button ? j->button : "left",
				  j->duration_ms);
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


// Which path an input call takes: 0 or omitted is auto (messages, plus the hook
// when this app has one), 1 is posted messages only, 2 is the hook feed only.
// INT32_MIN is the failure sentinel get_i32 uses, and what an out-of-range value
// comes back as too, so the caller's `return` covers both.
static int
get_mode (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	int mode = get_i32 (tool, ucbr, "mode", WINTEST_INPUT_MODE_AUTO);
	if (mode == INT32_MIN) return INT32_MIN;
	if (mode < WINTEST_INPUT_MODE_AUTO || mode > WINTEST_INPUT_MODE_HOOK) {
		errf (ucbr, "'mode' must be 0 (auto), 1 (posted messages only) or "
		      "2 (the hook feed only)");
		return INT32_MIN;
	}
	return mode;
}


// Run the input job on the agent thread; while a recording runs, an event
// plus configured before/after frames wrap it.
//
//NOTE: returns 1 when it ran and succeeded, 0 when it failed, and -1 when the
//NOTE: call was abandoned at the deadline — then nothing the caller owns may be
//NOTE: freed: the wedged job still points at all of it (see dup_str).
static int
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
	int rc = wintest_agent_run (wintest_input_run, j, sizeof *j);
	if (seq) {
		wintest_rec_set_rc (seq, rc);
		wintest_rec_shot (REC_ACTION, seq, false);
	}
	int v = report_job_rc (ucbr, what, rc, j->hwnd);
	//NOTE: abandoned at the deadline: the job struct stays with the wedged job.
	if (v == 1) return -1;
	if (v == 0) return 0;
	if (rc == -2) {
		//NOTE: refused, not cut: saying "ok" here would hide that nothing
		//NOTE was typed, and "failed (status -2)" would hide why.
		textf (ucbr, "%s: the text is longer than one call types (%d characters), "
		      "so none of it was typed — send it in parts", what, WINTEST_TYPE_CHARS - 1);
		return 0;
	}
	if (rc) {
		errf (ucbr, "%s failed (status %d)", what, rc);
		return 0;
	}
	//NOTE: a click on the frame is not a click on a control: say what happened
	//NOTE to it, so an agent that meant to close a window or move one is not
	//NOTE: left guessing behind an "ok".
	if (j->frame) {
		textf (ucbr, "%s: the point is on the window frame, not a control — %s",
		       what, j->frame);
		return 1;
	}
	//NOTE: mode 2 on an app with no hook feeds nothing at all: say that instead of
	//NOTE an "ok" that leaves the agent believing the app saw the input. The hook
	//NOTE's own state is read here rather than remembered from launch — an app can
	//NOTE be hooked or not by the time the call lands.
	if (j->mode == WINTEST_INPUT_MODE_HOOK) {
		DWORD pid = 0;
		GetWindowThreadProcessId (j->hwnd, &pid);
		if (!wintest_hook_for_pid (pid)) {
			textf (ucbr, "%s: this app has no hook (describe_window says "
			       "hook=none), so the hook feed had nothing to feed and the "
			       "app saw nothing — call it again with mode 0 or 1", what);
			return 1;
		}
	}
	textf (ucbr, "%s: ok", what);
	//NOTE: the app is paused by its debugger: this input went into the queue (the
	//NOTE message queue / hook feed hold it) and reaches the app when it continues.
	//NOTE Say so — an "ok" with nothing visible until then reads as a silent no-op.
	DWORD paused = debug_paused_for_hwnd (j->hwnd);
	if (paused)
		textf (ucbr, "note: the app (pid %lu) is paused by the debugger — this input "
			"is queued and will reach the app when it continues (debug "
			"action:continue)",
			(unsigned long) paused);
	return 1;
}


static void
mouse_move_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	int x = get_i32 (tool, ucbr, "x", 0);
	int y = get_i32 (tool, ucbr, "y", 0);
	if (x == INT32_MIN || y == INT32_MIN) return;
	struct wintest_input_job j = { hwnd, x, y, 0, 0, { 0 }, 1, 0, 0, 0, 0, NULL,
				       { NULL, 0, 0 }, NULL, MOVE, 0 };
	j.mode = get_mode (tool, ucbr);
	if (j.mode == INT32_MIN) return;
	run_input (&j, ucbr, "mouse_move");
}


static void
mouse_click_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	int x = get_i32 (tool, ucbr, "x", 0);
	int y = get_i32 (tool, ucbr, "y", 0);
	if (x == INT32_MIN || y == INT32_MIN) return;
	char button[32] = "left";
	if (!get_str (tool, ucbr, "button", button, sizeof button, false)) return;
	int clicks = get_i32 (tool, ucbr, "clicks", 1);
	if (clicks == INT32_MIN) return;
	struct wintest_input_job j = { hwnd, x, y, 0, 0, { 0 }, clicks, 0, 0, 0, 0, NULL,
				       { NULL, 0, 0 }, NULL, CLICK, 0 };
	j.mode = get_mode (tool, ucbr);
	if (j.mode == INT32_MIN) return;
	snprintf (j.button, sizeof j.button, "%s", button);
	run_input (&j, ucbr, "mouse_click");
}


static void
mouse_drag_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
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
	struct wintest_input_job j = { hwnd, x1, y1, x2, y2, { 0 }, 1, duration_ms, 0, 0, 0, NULL,
				       { NULL, 0, 0 }, NULL, DRAG, 0 };
	j.mode = get_mode (tool, ucbr);
	if (j.mode == INT32_MIN) return;
	snprintf (j.button, sizeof j.button, "%s", button);
	run_input (&j, ucbr, "mouse_drag");
}


static void
mouse_scroll_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	int delta = get_i32 (tool, ucbr, "delta", 0);
	if (delta == INT32_MIN) return;
	if (!delta) {
		errf (ucbr, "'delta' is required and must be non-zero");
		return;
	}
	//NOTE: clamped to what one message can carry (see WINTEST_WHEEL_MAX), and the
	//NOTE clamp is said out loud: an agent that asked for 1000 notches and was
	//NOTE given 273 should not have to guess. wintest_input_scroll clamps too.
	bool clipped = false;
	if (delta > WINTEST_WHEEL_MAX) { delta = WINTEST_WHEEL_MAX; clipped = true; }
	if (delta < -WINTEST_WHEEL_MAX) { delta = -WINTEST_WHEEL_MAX; clipped = true; }
	if (clipped)
		textf (ucbr, "mouse_scroll: delta was clamped to %d notches — one wheel "
		      "message carries no more", WINTEST_WHEEL_MAX);
	struct wintest_input_job j = { hwnd, 0, 0, 0, 0, { 0 }, 1, 0, 0, delta, 0, NULL,
				       { NULL, 0, 0 }, NULL, SCROLL, 0 };
	j.mode = get_mode (tool, ucbr);
	if (j.mode == INT32_MIN) return;
	run_input (&j, ucbr, "mouse_scroll");
}


static void
type_text_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	char buf[65536];
	//NOTE: 64 KiB of typed text per call is far beyond any realistic input, so
	//NOTE this is a stack buffer copied into the job rather than a static one:
	//NOTE a call abandoned at the deadline keeps typing from its own copy
	//NOTE (see dup_str), and two static buffers would mix two calls' text.
	if (!get_str (tool, ucbr, "text", buf, sizeof buf, true)) return;
	struct wintest_input_job j = { hwnd, 0, 0, 0, 0, { 0 }, 1, 0, 0, 0, 0, NULL,
				       { NULL, 0, 0 }, NULL, TYPE, 0 };
	j.mode = get_mode (tool, ucbr);
	if (j.mode == INT32_MIN) return;
	int replace = get_i32 (tool, ucbr, "replace", 0);
	if (replace == INT32_MIN) return;
	if (replace != 0 && replace != 1) {
		errf (ucbr, "'replace' must be 0 or 1");
		return;
	}
	j.replace = (bool) replace;
	j.text = dup_str (buf);
	if (!j.text) {
		errf (ucbr, "out of memory");
		return;
	}
	int rc = run_input (&j, ucbr, "type_text");
	//NOTE: abandoned: the wedged job still types from j.text.
	if (rc != -1) free (j.text);
}


static void
press_keys_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	struct wintest_input_job j = { hwnd, 0, 0, 0, 0, { 0 }, 1, 0, 0, 0, 0, NULL,
				       { NULL, 0, 0 }, NULL, KEYS, 0 };
	j.mode = get_mode (tool, ucbr);
	if (j.mode == INT32_MIN) return;
	if (!parse_str_array (tool, ucbr, "keys", &j.keys)) return;
	if (!j.keys.n) {
		errf (ucbr, "'keys' is empty");
		return;
	}
	j.hold_ms = get_i32 (tool, ucbr, "hold_ms", 0);
	if (j.hold_ms < 0) return;
	int rc = run_input (&j, ucbr, "press_keys");
	//NOTE: abandoned: the wedged job is still walking j.keys.
	if (rc != -1) {
		for (size_t i = 0; i < j.keys.n; i++) free (j.keys.v[i]);
		free (j.keys.v);
	}
	if (rc == 1) textf (ucbr, "keys released");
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
	//NOTE: the desktop mode's half: a flag, how many windows were composited,
	//NOTE and the "; "-joined names of the ones left out (gone, failed, or their
	//NOTE thread not answering). The canvas size is real_w/real_h like the window
	//NOTE mode's, so the text line reports one thing either way.
	bool desktop;
	int nwindows;
	char skip[512];
};


static int
wintest_shot_run (void* a)
{
	struct wintest_shot_job* j = (struct wintest_shot_job*) a;
	if (j->desktop) {
		//NOTE: the whole agent desktop as one picture: the virtual screen's
		//NOTE canvas (or the real desktop's), every visible window composited
		//NOTE onto it. One frame, so no slideshow pacing; the payload guard is
		//NOTE the slideshow's, applied to the canvas before the encode.
		struct wintest_bmp bmp = { 0 };
		int crc = wintest_capture_desktop (&bmp, &j->nwindows, j->skip, sizeof j->skip);
		if (crc) return -1;
		//NOTE: the canvas's true size, recorded before any delivery scale — the
		//NOTE text line's "canvas ... real" is the picture the windows were
		//NOTE composited onto (the profile, or the real desktop), not the scaled
		//NOTE-down image the agent receives. The window branch does the same.
		j->real_w = (int) bmp.w;
		j->real_h = (int) bmp.h;
		double scale = wintest_scale;
		j->scaled_down = false;
		size_t raw = bmp.w * bmp.h * 4;
		while (raw > WINTEST_CAPTURE_MAX_BYTES && scale > WINTEST_MIN_SCALE) {
			scale /= 2.0;
			j->scaled_down = true;
			raw /= 4;	//NOTE: halving each dimension quarters the pixels.
		}
		if (scale < 1.0 && wintest_bmp_scale (&bmp, scale)) {
			//NOTE: out of memory for the scaled buffer: keep the canvas at
			//NOTE its real size rather than report one the pixels lack.
			scale = 1.0;
			j->scaled_down = false;
		}
		uint8_t* png = NULL;
		size_t len = 0;
		int rc = wintest_bmp_png (&bmp, &png, &len);
		free (bmp.px);
		if (rc) return -1;
		j->pngs[0] = png;
		j->lens[0] = len;
		j->total = len;
		j->scale = scale;
		return 0;
	}
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return WT_EH_NOT_ON_DESKTOP;

	double scale = wintest_scale;
	ULONGLONG t0 = GetTickCount64 ();
	for (int i = 0; i < j->frames; i++) {
		if (j->frames > 1 && i) {
			ULONGLONG target = t0 + (ULONGLONG) i * 1000 / (ULONGLONG) j->fps;
			ULONGLONG now = GetTickCount64 ();
			if (target > now) Sleep ((DWORD) (target - now));
		}
		struct wintest_bmp bmp = { 0 };
		int crc = wintest_capture_window (j->hwnd, &bmp);
		if (crc == -2) return WT_EH_CAPTURE_ABANDONED;	//NOTE: the app stopped answering
		if (crc) return -1;
		if (!j->real_w) {
			j->real_w = (int) bmp.w;
			j->real_h = (int) bmp.h;
		}
		//NOTE: past the payload cap, keep halving so a long slideshow stays
		//NOTE: deliverable; the text lines report what happened.
		if (j->total >= WINTEST_CAPTURE_MAX_BYTES && scale > WINTEST_MIN_SCALE) {
			scale /= 2.0;
			j->scaled_down = true;
		}
		if (scale < 1.0 && wintest_bmp_scale (&bmp, scale)) {
			//NOTE: out of memory for the scaled buffer: keep the frame at its
			//NOTE real size rather than report one the pixels do not have.
			scale = 1.0;
			j->scaled_down = false;
		}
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
	//NOTE: the mode: window (the default) or desktop (the whole agent desktop
	//NOTE: composited onto the virtual screen's canvas). Only a caller that can
	//NOTE: ask for a slideshow reads fps and frames. The one that cannot
	//NOTE: (screenshot: one frame, and no fps or frames in its schema) must not
	//NOTE: have them read at all: an fps the caller cannot use must not fail the
	//NOTE: whole call.
	char mode[16] = { 0 };
	if (!get_str (tool, ucbr, "mode", mode, sizeof mode, false)) return;
	bool slideshow = !frames_default;
	bool desktop = !strcmp (mode, "desktop");
	if (mode[0] && !desktop && strcmp (mode, "window")) {
		errf (ucbr, "'mode' must be one of: window, desktop");
		return;
	}
	HWND hwnd = NULL;
	if (!desktop) {
		//NOTE: window mode needs the window; the schema lets it be omitted (the
		//NOTE desktop mode does not), so the refusal says why rather than leaving
		//NOTE the client to guess from a bare "missing 'hwnd'".
		if (!mcpc_tool_has_tpropval (tool, "hwnd")) {
			errf (ucbr, "'hwnd' is required in window mode (the default) — pass one, "
				   "or 'mode':'desktop' for the whole agent desktop");
			return;
		}
		hwnd = touch_hwnd (get_hwnd (tool, ucbr));
		if (!hwnd) return;
		//NOTE: the app is paused by its debugger: refuse now rather than wait out
		//NOTE the PrintWindow deadline on a thread that cannot answer, and say why.
		DWORD paused = debug_paused_for_hwnd (hwnd);
		if (paused) {
			errf (ucbr, "screenshot: the app (pid %lu) is paused by the debugger — "
			      "its window thread is stopped, so PrintWindow gets no answer. "
			      "Resume it (debug action:continue) to capture, or fetch a frame "
			      "retained before the pause with capture_frame.",
			      (unsigned long) paused);
			return;
		}
	}
	int fps = fps_default ? fps_default : (slideshow ? get_i32 (tool, ucbr, "fps", 5) : 1);
	int frames = frames_default ? frames_default
				   : (slideshow ? get_i32 (tool, ucbr, "frames", 5) : 1);
	if (fps == INT32_MIN || frames == INT32_MIN) return;
	if (fps < 1) fps = 1;
	if (fps > WINTEST_CAPTURE_FPS_CAP) fps = WINTEST_CAPTURE_FPS_CAP;
	if (frames < 1) frames = 1;
	if (frames > WINTEST_CAPTURE_FRAMES_CAP) frames = WINTEST_CAPTURE_FRAMES_CAP;

	struct wintest_shot_job j = { 0 };
	j.hwnd = hwnd;
	j.frames = frames;
	j.fps = fps;
	j.scale = wintest_scale;
	j.desktop = desktop;
	j.pngs = calloc ((size_t) frames, sizeof *j.pngs);
	j.lens = calloc ((size_t) frames, sizeof *j.lens);
	if (!j.pngs || !j.lens) {
		free (j.pngs);
		free (j.lens);
		errf (ucbr, "out of memory");
		return;
	}
	int rc = wintest_agent_run (wintest_shot_run, &j, sizeof j);
	int v = report_job_rc (ucbr, "screenshot", rc, hwnd);
	//NOTE: abandoned at the deadline: the wedged capture still writes into j.pngs.
	if (v == 1) return;
	if (v == 0) goto done;
	if (rc) {
		errf (ucbr, j.desktop ? "desktop capture failed (canvas too large, or no "
					  "desktop to composite?)"
				      : "capture failed (window too large, or gone?)");
		goto done;
	}
	for (int i = 0; i < frames; i++) {
		char head[768];
		if (j.desktop) {
			int n = snprintf (head, sizeof head,
					  "desktop: %dx%d image, %llu bytes (canvas %dx%d real, "
					  "%d window(s) composited, scale %g%s)",
					  wintest_scaled_coord (j.real_w), wintest_scaled_coord (j.real_h),
					  (unsigned long long) j.lens[i], j.real_w, j.real_h,
					  j.nwindows, j.scale,
					  j.scaled_down ? ", auto-halved" : "");
			if (n > 0 && (size_t) n < sizeof head && j.skip[0])
				n += snprintf (head + n, sizeof head - (size_t) n,
					       " — skipped: %s", j.skip);
			textf (ucbr, "%s", head);
		} else {
			snprintf (head, sizeof head,
				  "frame %d/%d: %dx%d image, %llu bytes (window %dx%d real, scale %g%s)",
				  i + 1, frames, wintest_scaled_coord (j.real_w), wintest_scaled_coord (j.real_h),
				  (unsigned long long) j.lens[i], j.real_w, j.real_h, j.scale,
				  j.scaled_down ? ", auto-halved" : "");
			textf (ucbr, "%s", head);
		}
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


//
//	inspection and manipulation
//

struct wintest_desc_job {
	HWND hwnd;
	bool texts;
	char* buf;
	size_t cap;
	size_t len;
};


static int
wintest_desc_run (void* a)
{
	struct wintest_desc_job* j = (struct wintest_desc_job*) a;
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return WT_EH_NOT_ON_DESKTOP;
	int rc = wintest_describe_window (j->hwnd, j->buf, j->cap, &j->len);
	if (rc || !j->texts) return rc;
	//NOTE: the texts block appends into the same buffer right after the
	//NOTE: identity block; both run on the agent thread.
	size_t appended = 0;
	rc = wintest_get_text (j->hwnd, j->buf + j->len, j->cap - j->len, &appended);
	if (!rc) j->len += appended;
	return rc;
}


static void
describe_window_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	int texts = get_i32 (tool, ucbr, "texts", 0);
	if (texts == INT32_MIN) return;
	struct wintest_desc_job j = { hwnd, texts != 0, wread_buf, WINTEST_DESC_BUF, 0 };
	int rc = wintest_agent_run (wintest_desc_run, &j, sizeof j);
	int v = report_job_rc (ucbr, "describe_window", rc, hwnd);
	//NOTE: abandoned at the deadline: the wedged job is still writing into its
	//NOTE own thread's scratch, which the next call does not share.
	if (v == 1) return;
	if (v < 0 && rc)
		errf (ucbr, "describe_window failed");
	if (rc) return;
	textf (ucbr, "%s", j.buf);
}


struct wintest_hit_job {
	HWND hwnd;
	int x;
	int y;
	char text[2048];
};


static int
wintest_hit_run (void* a)
{
	struct wintest_hit_job* j = (struct wintest_hit_job*) a;
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return WT_EH_NOT_ON_DESKTOP;
	POINT client = { 0, 0 };
	RECT frame = { 0 };
	int nc = 0;
	HWND child = wintest_hit_test (j->hwnd, j->x, j->y, &client, &frame, &nc);
	if (!child) {
		snprintf (j->text, sizeof j->text,
			  "cannot map the image point (no frame bounds)");
		return -1;
	}
	if (child == j->hwnd) {
		//NOTE: on the frame the point is not a control: it is whatever the
		//NOTE: window's own hit test says, and a click there goes as the
		//NOTE: non-client messages with that code.
		if (nc) {
			snprintf (j->text, sizeof j->text,
				  "image point (%d,%d) is on the frame: non-client hit "
				  "%d (%s); a click there is posted as WM_NC*BUTTON* with "
				  "that code (client point %d,%d)",
				  j->x, j->y, nc, wintest_hit_name (nc),
				  (int) client.x, (int) client.y);
			return 0;
		}
		snprintf (j->text, sizeof j->text,
			  "image point (%d,%d) lands on the top-level window itself "
			  "(client point %d,%d real px)",
			  j->x, j->y, (int) client.x, (int) client.y);
		return 0;
	}
	char cls[WINTEST_CLASS_CAP] = { 0 };
	char title[WINTEST_TITLE_CAP] = { 0 };
	wintest_window_class_utf8 (child, cls, sizeof cls);
	wintest_window_title_utf8 (child, title, sizeof title);
	RECT cr = { 0 };
	GetClientRect (child, &cr);
	POINT org = { 0, 0 };
	MapWindowPoints (child, NULL, &org, 1);
	snprintf (j->text, sizeof j->text,
		  "image point (%d,%d) lands on child hwnd=%llu class=%s title=\"%s\" id=%d\n"
		  "client point %d,%d real px; client rect %dx%d real px, image %d,%d %dx%d",
		  j->x, j->y, (unsigned long long) (intptr_t) child, cls, title,
		  (int) GetDlgCtrlID (child), (int) client.x, (int) client.y,
		  (int) (cr.right - cr.left), (int) (cr.bottom - cr.top),
		  wintest_scaled_coord (org.x - frame.left),
		  wintest_scaled_coord (org.y - frame.top),
		  wintest_scaled_coord (cr.right - cr.left),
		  wintest_scaled_coord (cr.bottom - cr.top));
	return 0;
}


static void
hit_test_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	int x = get_i32 (tool, ucbr, "x", 0);
	int y = get_i32 (tool, ucbr, "y", 0);
	if (x == INT32_MIN || y == INT32_MIN) return;
	struct wintest_hit_job j = { hwnd, x, y, { 0 } };
	int rc = wintest_agent_run (wintest_hit_run, &j, sizeof j);
	if (report_job_rc (ucbr, "hit_test", rc, hwnd) >= 0) return;
	agent_failure_text (j.text, sizeof j.text, rc);
	textf (ucbr, "%s", j.text);
	if (rc) errf (ucbr, "(hit test failed)");
}


struct wintest_pixel_job {
	HWND hwnd;
	int x;
	int y;
	char text[512];
};


static int
wintest_pixel_run (void* a)
{
	struct wintest_pixel_job* j = (struct wintest_pixel_job*) a;
	if (!IsWindow (j->hwnd) || !wintest_window_on_desktop (j->hwnd)) return WT_EH_NOT_ON_DESKTOP;
	struct wintest_bmp bmp = { 0 };
	int crc = wintest_capture_window (j->hwnd, &bmp);
	if (crc == -2) {
		//NOTE: not "too large, or gone": the window is fine, its thread is not.
		snprintf (j->text, sizeof j->text,
			  "the window's thread did not answer within %d ms, so the capture "
			  "was abandoned (describe_window reports the thread state; kill ends "
			  "the app)", WINTEST_CAPTURE_DEADLINE_MS);
		return WT_EH_CAPTURE_ABANDONED;
	}
	if (crc) {
		snprintf (j->text, sizeof j->text,
			  "capture failed (window too large, or gone?)");
		return -1;
	}
	//NOTE: the image point maps to the bmp through the session scale, clamped
	//NOTE: to the bmp so an off-edge point still reports the edge pixel.
	int px = wintest_real_coord (j->x);
	int py = wintest_real_coord (j->y);
	if (px < 0) px = 0;
	if (py < 0) py = 0;
	if (px >= (int) bmp.w) px = (int) bmp.w - 1;
	if (py >= (int) bmp.h) py = (int) bmp.h - 1;
	const uint8_t* p = bmp.px + ((size_t) py * bmp.w + (size_t) px) * 4;
	//NOTE: the x between the two counts is literal text, split into its own
	//NOTE literal so it cannot be read as the tail of a conversion.
	snprintf (j->text, sizeof j->text,
		  "pixel at image point (%d,%d): R=%u G=%u B=%u #%02X%02X%02X "
		  "(bmp %llu" "x" "%llu real, scale %g; sampled at bmp %d,%d)",
		  j->x, j->y, p[2], p[1], p[0], p[2], p[1], p[0],
		  (unsigned long long) bmp.w, (unsigned long long) bmp.h,
		  wintest_scale, px, py);
	free (bmp.px);
	return 0;
}


static void
get_pixel_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	//NOTE: paused by the debugger: the pixel would be read from a capture that
	//NOTE cannot happen (the window thread is stopped). Refuse and say why.
	DWORD paused = debug_paused_for_hwnd (hwnd);
	if (paused) {
		errf (ucbr, "get_pixel: the app (pid %lu) is paused by the debugger — its "
		      "window thread is stopped, so no capture can be read. Resume it "
		      "(debug action:continue), or use capture_frame for a frame retained "
		      "before the pause.",
		      (unsigned long) paused);
		return;
	}
	int x = get_i32 (tool, ucbr, "x", 0);
	int y = get_i32 (tool, ucbr, "y", 0);
	if (x == INT32_MIN || y == INT32_MIN) return;
	struct wintest_pixel_job j = { hwnd, x, y, { 0 } };
	int rc = wintest_agent_run (wintest_pixel_run, &j, sizeof j);
	if (report_job_rc (ucbr, "get_pixel", rc, hwnd) >= 0) return;
	agent_failure_text (j.text, sizeof j.text, rc);
	textf (ucbr, "%s", j.text);
	if (rc) errf (ucbr, "(pixel read failed)");
}


struct wintest_send_job {
	HWND hwnd;
	ULONGLONG msg;
	ULONGLONG wp;
	ULONGLONG lp;
	char text[1024];	// inline: a job abandoned at the deadline keeps reading it
	int timeout_ms;
	ULONGLONG ret;
	bool timed_out;
};


static int
op_send (HWND h, void* p)
{
	struct wintest_send_job* j = (struct wintest_send_job*) p;
	return wintest_send_message (h, (UINT) j->msg, j->wp, j->lp,
				     j->text[0] ? j->text : NULL, j->timeout_ms,
				     &j->ret, &j->timed_out);
}


// A JSON number property read back as raw text: msg/wparam/lparam travel the
// hwnd way (64 bits, no i64 getter in mcpc).
static bool
get_json_u64 (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr, const char* name, ULONGLONG* out,
	      ULONGLONG def)
{
	*out = def;
	if (!mcpc_tool_has_tpropval (tool, name)) return true;
	char buf[64];
	size_t len = 0;
	if (mcpc_tool_get_tpropval_json (tool, name, buf, sizeof buf, &len) != MCPC_EC_0) {
		errf (ucbr, "'%s' is not a number", name);
		return false;
	}
	char* end = NULL;
	unsigned long long v = strtoull (buf, &end, 10);
	if (*end) {
		errf (ucbr, "'%s' is not a number: %s", name, buf);
		return false;
	}
	*out = v;
	return true;
}


static void
send_message_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	struct wintest_send_job j = { hwnd, 0, 0, 0, { 0 }, WINTEST_SEND_TIMEOUT_MS_DEFAULT, 0, false };
	if (!get_json_u64 (tool, ucbr, "msg", &j.msg, 0)) return;
	if (!j.msg) {
		errf (ucbr, "'msg' is required");
		return;
	}
	if (!get_json_u64 (tool, ucbr, "wparam", &j.wp, 0)) return;
	if (!get_json_u64 (tool, ucbr, "lparam", &j.lp, 0)) return;
	char text[1024] = { 0 };
	if (!get_str (tool, ucbr, "text", text, sizeof text, false)) return;
	snprintf (j.text, sizeof j.text, "%s", text);
	int timeout_ms = get_i32 (tool, ucbr, "timeout_ms", WINTEST_SEND_TIMEOUT_MS_DEFAULT);
	if (timeout_ms == INT32_MIN) return;
	j.timeout_ms = timeout_ms;
	char detail[64];
	snprintf (detail, sizeof detail, "msg=0x%llx", j.msg);
	if (run_validated (hwnd, ucbr, "send_message", op_send, &j, sizeof j, detail) <= 0) return;
	textf (ucbr, "send_message 0x%llx: return=0x%llx (%lld)%s%s",
		j.msg, j.ret, (long long) j.ret,
		j.timed_out ? "; TIMED OUT (the target thread did not answer in time)" : "",
		j.text[0] ? "; lparam was a UTF-16 buffer of the text" : "");
}


struct wintest_utree_job {
	HWND hwnd;
	int depth;
	size_t elems;
	bool bounds;
	char* buf;
	size_t cap;
	size_t len;
};


static int
wintest_utree_run (void* a)
{
	struct wintest_utree_job* j = (struct wintest_utree_job*) a;
	//NOTE: a child control counts too (hit_test reports child hwnds): the
	//NOTE: tree of a child is that control's subtree.
	HWND root = GetAncestor (j->hwnd, GA_ROOT);
	if (!IsWindow (j->hwnd) || !IsWindow (root) ||
	    (!wintest_window_on_desktop (root) && !wintest_window_on_desktop (j->hwnd)))
		return WT_EH_NOT_ON_DESKTOP;
	return wintest_uia_tree (j->hwnd, j->depth, j->elems, j->bounds, j->buf, j->cap,
				 &j->len);
}


static void
uia_tree_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	int depth = get_i32 (tool, ucbr, "max_depth", 6);
	if (depth == INT32_MIN) return;
	int elems = get_i32 (tool, ucbr, "max_elements", 256);
	if (elems == INT32_MIN) return;
	if (elems < 1) elems = 1;
	if (elems > 1024) elems = 1024;
	int bounds = get_i32 (tool, ucbr, "bounds", 0);
	if (bounds == INT32_MIN) return;
	struct wintest_utree_job j = { hwnd, depth, (size_t) elems, bounds != 0, wread_buf,
				       WINTEST_UA_BUF, 0 };
	int rc = wintest_agent_run (wintest_utree_run, &j, sizeof j);
	int v = report_job_rc (ucbr, "uia_tree", rc, hwnd);
	//NOTE: abandoned at the deadline: the wedged walk is still writing into its
	//NOTE own thread's scratch, which the next call does not share.
	if (v == 1) return;
	if (v < 0 && rc)
		errf (ucbr, "uia_tree failed");
	if (rc) return;
	textf (ucbr, "%s", j.buf);
}


struct wintest_uact_job {
	HWND hwnd;
	char pattern[64];	// inline: a job abandoned at the deadline keeps reading them
	char name[512];
	const char* value;	// heap: see dup_str
	char* buf;
	size_t cap;
	size_t len;
};


static int
op_uact (HWND h, void* p)
{
	struct wintest_uact_job* j = (struct wintest_uact_job*) p;
	return wintest_uia_action (h, j->pattern, j->name[0] ? j->name : NULL, j->value, j->buf,
				   j->cap, &j->len);
}


static void
uia_action_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	HWND hwnd = touch_hwnd (get_hwnd (tool, ucbr));
	if (!hwnd) return;
	char pattern[64] = { 0 };
	if (!get_str (tool, ucbr, "pattern", pattern, sizeof pattern, true)) return;
	char name[512] = { 0 };
	if (!get_str (tool, ucbr, "name", name, sizeof name, false)) return;
	struct wintest_uact_job j = { hwnd, { 0 }, { 0 }, NULL, NULL, 0, 0 };
	snprintf (j.pattern, sizeof j.pattern, "%s", pattern);
	snprintf (j.name, sizeof j.name, "%s", name);
	if (mcpc_tool_has_tpropval (tool, "value")) {
		//NOTE: raw JSON text. A JSON string is unescaped (quotes stripped,
		//NOTE: \" \\ \/ \b \f \n \r \t decoded, \uXXXX passed through) so
		//NOTE: ValuePattern receives the string, not its JSON spelling;
		//NOTE: a JSON number arrives as its digits and RangeValuePattern
		//NOTE: parses it as a double.
		j.value = malloc (WINTEST_VALUE_BUF);
		if (!j.value) {
			errf (ucbr, "out of memory");
			return;
		}
		size_t len = 0;
		if (mcpc_tool_get_tpropval_json (tool, "value", (char*) j.value, WINTEST_VALUE_BUF, &len)
		    != MCPC_EC_0) {
			errf (ucbr, "'value' is not a readable JSON value");
			free ((char*) j.value);
			return;
		}
		char* raw = (char*) j.value;
		if (raw[0] == '"') {
			size_t o = 0;
			for (size_t i = 1; raw[i] && raw[i] != '"'; i++) {
				if (raw[i] == '\\' && raw[i + 1]) {
					i++;
					char c;
					switch (raw[i]) {
					case 'n': c = '\n'; break;
					case 'r': c = '\r'; break;
					case 't': c = '\t'; break;
					case 'b': c = '\b'; break;
					case 'f': c = '\f'; break;
					default:  c = raw[i]; break;
					}
					if (o + 1 < WINTEST_VALUE_BUF) raw[o++] = c;
				} else if (o + 1 < WINTEST_VALUE_BUF) {
					raw[o++] = raw[i];
				}
			}
			raw[o] = '\0';
		}
	}
	j.buf = malloc (WINTEST_ACT_BUF);
	if (!j.buf) {
		free ((char*) j.value);
		errf (ucbr, "out of memory");
		return;
	}
	j.cap = WINTEST_ACT_BUF;
	char detail[128];
	snprintf (detail, sizeof detail, "pattern=%s%s%s", j.pattern, j.name[0] ? " name=" : "",
		  j.name);
	int vrc = run_validated (hwnd, ucbr, "uia_action", op_uact, &j, sizeof j, detail);
	//NOTE: the explanatory line (what happened, the HRESULT) goes out even
	//NOTE: when the action itself failed — run_validated already errored.
	//NOTE: an abandoned action owns j.buf and j.value still: the wedged job
	//NOTE points at both.
	if (vrc == -1) return;
	if (j.len) textf (ucbr, "%s", j.buf);
	free (j.buf);
	free ((char*) j.value);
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
	int krc = wintest_agent_run (wintest_kill_run, &j, sizeof j);
	if (seq) {
		wintest_rec_set_rc (seq, krc);
		wintest_rec_shot (REC_ACTION, seq, false);
	}
	if (wedge_failure (ucbr, "kill", krc)) return;
	if (krc == WINTEST_KILL_SURVIVED) {
		//NOTE: the signal went through and the process is still running. The
		//NOTE: agent asked for this one to end, so its later exit is not news,
		//NOTE: but while it lives its windows are still there — say so.
		errf (ucbr, "kill: pid=%d is still alive after the termination signal "
		      "(it did not go away)", (int) pid);
		return;
	}
	if (krc) {
		errf (ucbr, "kill failed: no such process or access denied");
		return;
	}
	//NOTE: the agent asked for this one to end, so its exit is not news; a crash
	//NOTE on the way out still is (wintest_watch decides).
	wintest_expect_pid ((DWORD) pid);
	textf (ucbr, "killed pid=%d", (int) pid);
}


//
//	output capture (output.c)
//

//NOTE: get_output and grep_output read wintest's own buffers — nothing touches
//NOTE the app — so neither posts a job to the agent thread: a wedged app must
//NOTE not be able to block reading its output. Both run on the server thread
//NOTE under output.c's lock, which is held only for bounded memcpys.

// The stream argument: 0 stdout, 1 stderr, -1 both (the default). INT32_MIN on
// a malformed value, with the error already reported.
static int
get_stream (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	if (!mcpc_tool_has_tpropval (tool, "stream")) return WOUT_BOTH;
	char s[16] = { 0 };
	if (!get_str (tool, ucbr, "stream", s, sizeof s, false)) return INT32_MIN;
	if (!s[0] || !strcmp (s, "both")) return WOUT_BOTH;
	if (!strcmp (s, "stdout")) return WOUT_STDOUT;
	if (!strcmp (s, "stderr")) return WOUT_STDERR;
	errf (ucbr, "'stream' must be one of: stdout, stderr, both");
	return INT32_MIN;
}

// The mode argument: the output tools' two addressing families — lines (the
// default: 'line'/'count') or bytes ('offset'/'length'/'tail'). Tool-level, not
// module-level: output.c only knows streams and rings. Named get_addr_mode
// because the input tools already own a get_mode (their 0/1/2 int mode).
// INT32_MIN on a malformed value, with the error already reported.
enum woutput_tool_mode { WOUT_ADDR_LINES = 0, WOUT_ADDR_BYTES = 1 };

static int
get_addr_mode (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	if (!mcpc_tool_has_tpropval (tool, "mode")) return WOUT_ADDR_LINES;
	char s[16] = { 0 };
	if (!get_str (tool, ucbr, "mode", s, sizeof s, false)) return INT32_MIN;
	if (!s[0] || !strcmp (s, "lines")) return WOUT_ADDR_LINES;
	if (!strcmp (s, "bytes")) return WOUT_ADDR_BYTES;
	errf (ucbr, "'mode' must be one of: lines, bytes");
	return INT32_MIN;
}

// The line/count pair — the tools' default addressing space, shared by
// get_output and grep_output: 'line' is the first line (1-based over the ring's
// kept content; negative counts from the end, tail-style; 0 is an error),
// 'count' how many lines (absent = to the end). false with the error already
// reported.
static bool
get_line_count (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr, int64_t* out_line,
		size_t* out_count)
{
	int64_t line = 1;
	if (mcpc_tool_has_tpropval (tool, "line")) {
		int32_t v = get_i32 (tool, ucbr, "line", 1);
		if (v == INT32_MIN) return false;
		if (v == 0) {
			errf (ucbr, "'line' cannot be 0 (lines are 1-based; negative counts "
			      "from the end)");
			return false;
		}
		line = v;
	}
	size_t count = 0;		//NOTE: 0 = to the end
	if (mcpc_tool_has_tpropval (tool, "count")) {
		int32_t v = get_i32 (tool, ucbr, "count", 0);
		if (v == INT32_MIN) return false;
		if (v < 1) { errf (ucbr, "'count' must be at least 1"); return false; }
		count = (size_t) v;
	}
	*out_line = line;
	*out_count = count;
	return true;
}

static void
get_output_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	int32_t pid = 0;
	if (mcpc_tool_get_tpropval_i32 (tool, "pid", &pid) != MCPC_EC_0 || pid <= 0) {
		errf (ucbr, "'pid' is a required positive integer");
		return;
	}
	int mode = get_addr_mode (tool, ucbr);
	if (mode == INT32_MIN) return;
	int which = get_stream (tool, ucbr);
	if (which == INT32_MIN) return;

	//NOTE: the two addressing families are exclusive: lines (the default) takes
	//NOTE line/count; bytes takes offset/length/tail. The wrong family's
	//NOTE parameters are an error that says so, never silently ignored.
	int64_t line = 1;
	size_t count = 0;		//NOTE: lines mode; 0 = to the end
	int64_t off = 0;
	int64_t want = 0;		//NOTE: bytes mode; 0 = to the end
	int64_t tail = 0;		//NOTE: bytes mode; 0 = no tail request
	bool has_line = mcpc_tool_has_tpropval (tool, "line");
	bool has_count = mcpc_tool_has_tpropval (tool, "count");
	bool has_offset = mcpc_tool_has_tpropval (tool, "offset");
	bool has_length = mcpc_tool_has_tpropval (tool, "length");
	bool has_tail = mcpc_tool_has_tpropval (tool, "tail");
	if (mode == WOUT_ADDR_LINES) {
		if (has_offset || has_length || has_tail) {
			errf (ucbr, "'%s' needs mode:'bytes' (line mode is the default)",
			      has_offset ? "offset" : (has_length ? "length" : "tail"));
			return;
		}
		if (!get_line_count (tool, ucbr, &line, &count)) return;
	} else {
		if (has_line || has_count) {
			errf (ucbr, "'%s' needs line mode (the default — drop mode:'bytes')",
			      has_line ? "line" : "count");
			return;
		}
		if (has_offset) {
			int32_t v = get_i32 (tool, ucbr, "offset", 0);
			if (v == INT32_MIN) return;
			if (v < 0) { errf (ucbr, "'offset' cannot be negative"); return; }
			off = v;
		}
		if (has_length) {
			int32_t v = get_i32 (tool, ucbr, "length", 0);
			if (v == INT32_MIN) return;
			if (v < 0) { errf (ucbr, "'length' cannot be negative"); return; }
			want = v;
		}
		if (has_tail) {
			int32_t v = get_i32 (tool, ucbr, "tail", 0);
			if (v == INT32_MIN) return;
			if (v < 0) { errf (ucbr, "'tail' cannot be negative"); return; }
			tail = v;
		}
		if (has_tail && has_offset) {
			errf (ucbr, "'tail' and 'offset' cannot be combined (tail reads from "
			      "the end; offset pages from a start)");
			return;
		}
	}
	int peek = get_i32 (tool, ucbr, "peek", 0);
	if (peek == INT32_MIN) return;
	int clear = get_i32 (tool, ucbr, "clear", 0);
	if (clear == INT32_MIN) return;
	int clear_after = get_i32 (tool, ucbr, "clear_after_read", 0);
	if (clear_after == INT32_MIN) return;
	if (clear_after && peek) {
		errf (ucbr, "'clear_after_read' clears after a read; 'peek' reads no text "
		      "(use 'clear' instead)");
		return;
	}

	DWORD root = wintest_output_root_for ((DWORD) pid);
	if (!root) {
		errf (ucbr, "no captured output for pid=%d (never launched here, or its "
		      "output was already released)", (int) pid);
		return;
	}
	struct wintest_output_stats st;
	wintest_output_stats_get (root, &st);
	char head[256];
	//NOTE: seq is the entry's clear counter — a poller compares it against the
	//NOTE last value it saw: moved means the buffers were cleared under it
	//NOTE (offsets/lines restart), a total moved means new output, neither is
	//NOTE "nothing new".
	snprintf (head, sizeof head, "pid=%d running=%s seq=%llu\n", (int) root,
		  st.running ? "yes" : "no", (unsigned long long) st.seq);
	mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);

	for (int k = 0; k < 2; k++) {
		if (which >= 0 && which != k) continue;
		const char* name = k ? "stderr" : "stdout";
		if (peek) {
			//NOTE: the evicted-lines count rides along with the byte count
			//NOTE when anything was dropped, so a poller can tell how much
			//NOTE context the ring no longer holds.
			char drops[48] = "";
			if (st.evicted_lines[k])
				snprintf (drops, sizeof drops, " (%llu lines)",
					  (unsigned long long) st.evicted_lines[k]);
			snprintf (head, sizeof head,
				  "%s: %llu lines, %llu bytes written, %llu kept, %llu "
				  "dropped%s, next_line=%llu, next_offset=%llu\n",
				  name, (unsigned long long) st.lines[k],
				  (unsigned long long) st.total[k],
				  (unsigned long long) st.kept[k],
				  (unsigned long long) st.evicted[k], drops,
				  (unsigned long long) st.lines[k] + 1,
				  (unsigned long long) st.total[k]);
			mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
			continue;
		}
		if (mode == WOUT_ADDR_LINES) {
			uint64_t from = 0, to = 0;
			size_t nl = 0;
			bool clamped = false;
			uint64_t n = wintest_output_read_lines (root, k, line, count,
								wout_scratch, wout_buf,
								sizeof wout_buf, &from, &to,
								&nl, &clamped);
			if (n == (uint64_t) -1) {
				errf (ucbr, "internal: output entry vanished for pid=%d",
				      (int) root);
				return;
			}
			if (!nl) {
				snprintf (head, sizeof head,
					  "%s: no line %lld (%llu lines kept)\n", name,
					  (long long) line,
					  (unsigned long long) st.lines[k]);
				mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
				continue;
			}
			//NOTE: the first line returned, in the reply's 1-based numbering:
			//NOTE a negative line resolved against the kept count. The stats
			//NOTE are advisory (the read is the truth), so with output arriving
			//NOTE mid-call this can be off by a line or two — harmless.
			uint64_t first;
			if (line >= 1) {
				first = (uint64_t) line;
			} else {
				int64_t f = (int64_t) st.lines[k] + line + 1;
				first = f < 1 ? 1 : (uint64_t) f;
			}
			uint64_t next = first + nl;
			if (next > st.lines[k] + 1) next = st.lines[k] + 1;
			//NOTE: the partial-head note: line 1 is partial when bytes were
			//NOTE evicted at the head, and a negative line that reached behind
			//NOTE the ring clamped onto it.
			char note[128] = "";
			if (first == 1 && st.evicted[k])
				snprintf (note, sizeof note,
					  "line 1 is partial: %llu bytes across %llu lines "
					  "dropped at the head, ",
					  (unsigned long long) st.evicted[k],
					  (unsigned long long) st.evicted_lines[k]);
			else if (clamped)
				snprintf (note, sizeof note, "reached behind the ring, ");
			snprintf (head, sizeof head,
				  "%s: lines %llu..%llu of %llu kept (%sbytes %llu..%llu, "
				  "next_line=%llu)\n",
				  name, (unsigned long long) first,
				  (unsigned long long) (first + nl - 1),
				  (unsigned long long) st.lines[k], note,
				  (unsigned long long) from, (unsigned long long) to,
				  (unsigned long long) next);
			mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
			//NOTE: the text itself, straight out (see wout_buf): a ring can
			//NOTE hold WINTEST_OUTPUT_CAP bytes and textf would cut it.
			mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s\n", wout_buf);
			continue;
		}
		//NOTE: bytes mode — today's path, plus the tail's end offset: the newest
		//NOTE `tail` bytes, clamped into the kept space like any slice.
		uint64_t roff = (uint64_t) off;
		if (has_tail) {
			roff = st.total[k] > (uint64_t) tail
			       ? st.total[k] - (uint64_t) tail : 0;
			if (roff < st.evicted[k]) roff = st.evicted[k];
		}
		uint64_t from = 0, to = 0;
		uint64_t n = wintest_output_read (root, k, roff, (size_t) want,
						  wout_buf, sizeof wout_buf, &from, &to);
		if (n == (uint64_t) -1) {
			errf (ucbr, "internal: output entry vanished for pid=%d", (int) root);
			return;
		}
		uint64_t dropped = from > roff ? from - roff : 0;
		if (!n) {
			snprintf (head, sizeof head, "%s: nothing new (next_offset=%llu)\n",
				  name, (unsigned long long) to);
			mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
			continue;
		}
		//NOTE: the stream's evicted-lines tally rides along when anything was
		//NOTE dropped, so the reply says how many lines went with the bytes.
		char drops[48] = "";
		if (st.evicted_lines[k])
			snprintf (drops, sizeof drops, "/%llu lines",
				  (unsigned long long) st.evicted_lines[k]);
		snprintf (head, sizeof head,
			  "%s: %llu bytes kept of %llu written (bytes %llu..%llu, "
			  "next_offset=%llu, dropped=%llu%s%s)\n",
			  name, (unsigned long long) n, (unsigned long long) st.total[k],
			  (unsigned long long) from, (unsigned long long) to,
			  (unsigned long long) to, (unsigned long long) dropped, drops,
			  has_tail ? ", tail" : "");
		mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
		mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s\n", wout_buf);
	}

	if (clear) {
		int rc = wintest_output_clear (root, which);
		if (!rc) {
			errf (ucbr, "internal: output entry vanished for pid=%d", (int) root);
			return;
		}
		textf (ucbr, "cleared=yes%s", rc == 1 ? " (released: the app had exited and "
				"both streams are empty)" : "");
	} else if (clear_after) {
		int rc = wintest_output_clear (root, which);
		if (!rc) {
			errf (ucbr, "internal: output entry vanished for pid=%d", (int) root);
			return;
		}
		//NOTE: the reply's seq is the pre-clear one; the clear bumped it.
		textf (ucbr, "cleared_after_read=yes (seq is now %llu)%s",
		      (unsigned long long) st.seq + 1,
		      rc == 1 ? "; released: the app had exited and both streams are empty"
			      : "");
	}
}

static void
grep_output_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	int32_t pid = 0;
	if (mcpc_tool_get_tpropval_i32 (tool, "pid", &pid) != MCPC_EC_0 || pid <= 0) {
		errf (ucbr, "'pid' is a required positive integer");
		return;
	}
	char pat[256] = { 0 };
	if (!get_str (tool, ucbr, "pattern", pat, sizeof pat, true)) return;
	if (!pat[0]) { errf (ucbr, "'pattern' cannot be empty"); return; }
	int which = get_stream (tool, ucbr);
	if (which == INT32_MIN) return;
	//NOTE: the scan range is the same line space as get_output's default mode.
	int64_t line = 1;
	size_t count = 0;
	bool has_line = mcpc_tool_has_tpropval (tool, "line");
	bool has_count = mcpc_tool_has_tpropval (tool, "count");
	if ((has_line || has_count) && !get_line_count (tool, ucbr, &line, &count)) return;
	int max_lines = get_i32 (tool, ucbr, "max_lines", WOUTPUT_GREP_MAX);
	if (max_lines == INT32_MIN) return;
	if (max_lines < 1) max_lines = 1;
	if (max_lines > WOUTPUT_GREP_MAX) max_lines = WOUTPUT_GREP_MAX;

	DWORD root = wintest_output_root_for ((DWORD) pid);
	if (!root) {
		errf (ucbr, "no captured output for pid=%d (never launched here, or its "
		      "output was already released)", (int) pid);
		return;
	}
	struct wintest_output_stats st;
	wintest_output_stats_get (root, &st);
	char head[256];
	char range[64] = "";
	if (has_line || has_count) {
		if (count)
			snprintf (range, sizeof range, ", scan from line %lld, %llu lines",
				  (long long) line, (unsigned long long) count);
		else
			snprintf (range, sizeof range, ", scan from line %lld",
				  (long long) line);
	}
	snprintf (head, sizeof head, "pid=%d pattern='%s' (case-insensitive, seq=%llu%s)\n",
		  (int) root, pat, (unsigned long long) st.seq, range);
	mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);

	struct woutput_grep_result res[2];
	memset (res, 0, sizeof res);
	int nstreams = wintest_output_grep (root, pat, which, line, count, wout_scratch,
					    which == WOUT_STDERR ? NULL : &res[WOUT_STDOUT],
					    which == WOUT_STDOUT ? NULL : &res[WOUT_STDERR]);
	if (nstreams < 0) {
		errf (ucbr, "internal: output entry vanished for pid=%d", (int) root);
		return;
	}
	for (int k = 0; k < 2; k++) {
		if (which >= 0 && which != k) continue;
		const char* name = k ? "stderr" : "stdout";
		struct woutput_grep_result* r = &res[k];
		if (!r->nhits && !r->more) {
			snprintf (head, sizeof head, "%s: no matches\n", name);
			mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
			continue;
		}
		uint64_t shown = r->nhits < (size_t) max_lines ? r->nhits : (uint64_t) max_lines;
		snprintf (head, sizeof head, "%s: %llu matches%s\n", name,
			  (unsigned long long) (r->nhits + r->more),
			  shown < r->nhits + r->more ? " (capped)" : "");
		mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
		for (size_t i = 0; i < shown && i < r->nhits; i++) {
			//NOTE: "@line" feeds get_output {line:N} for the surrounding
			//NOTE context; "@off" is the same line's absolute byte offset for
			//NOTE its bytes mode — either chains into the other tool.
			mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "  @line %llu @%llu %s\n",
							     (unsigned long long) r->hits[i].line,
							     (unsigned long long) r->hits[i].off,
							     r->hits[i].text);
		}
		if (r->dropped_lines)
			mcpc_ucbr_toolcall_add_text_printf8 (ucbr,
				"  (%llu lines were lost to ring eviction at the head)\n",
				(unsigned long long) r->dropped_lines);
	}
}

//
//	debug (gdb console)
//

//NOTE: the debug tool drives the gdb attached to a launched app (debug.c).
//NOTE Like get_output it runs on the server thread and posts no agent job: a
//NOTE wedged app must not be able to block debug control — gdb stays
//NOTE responsive because mi-async is on, and every command wait is bounded.
//NOTE The commands are gdb CONSOLE commands, not MI: this box's gdb (w64devkit
//NOTE 17.2) has no MI command table at all (every -prefixed command is
//NOTE "Undefined command"), and the console forms work on every gdb anyway.

//NOTE: a command fragment the agent supplies (an expression, a breakpoint
//NOTE location, an address) is placed on gdb's command line verbatim: console
//NOTE commands take the rest of the line as their argument, so no quoting is
//NOTE applied. Reject the characters that would break the line protocol —
//NOTE control characters and newlines would split or corrupt the command.
static bool
dbg_fragment_ok (const char* s)
{
	for (const char* p = s; *p; p++) {
		unsigned char c = (unsigned char) *p;
		if (c < 0x20 || c == 0x7f) return false;
	}
	return true;
}

//NOTE: gdb answers a bad command with `^error,msg="..."`; wdebug_cmd returns 0
//NOTE for any tokenised answer, error or not. Report the error (with its msg=
//NOTE unescaped as far as a small walk manages) and let the caller stop.
//NOTE Returns true when resp is an error and was reported.
static bool
dbg_report_error (mcpc_ucbr_t* ucbr, const char* resp)
{
	if (!resp || strncmp (resp, "error", 5)) return false;
	const char* p = strstr (resp, "msg=\"");
	if (!p) {
		errf (ucbr, "gdb: %s", resp);
		return true;
	}
	p += 5;
	char msg[512];
	size_t i = 0;
	while (*p && *p != '"' && i < sizeof msg - 1) {
		if (*p == '\\' && p[1]) {
			p++;
			msg[i++] = (p[1] == 'n') ? '\n' : p[1];
		} else {
			msg[i++] = *p;
		}
		p++;
	}
	msg[i] = '\0';
	errf (ucbr, "gdb: %s", msg);
	return true;
}

// The session for a pid the agent names: exact match first (the session is
// keyed by the launch's root pid), then the live launch tree (a descendant pid
// mapped to its root, the same shape as the output tools' resolution). 0 when
// neither knows it.
static DWORD
debug_session_for (DWORD pid)
{
	if (wintest_debug_has (pid)) return pid;
	DWORD root = wintest_output_root_for (pid);
	if (root && wintest_debug_has (root)) return root;
	return 0;
}

static void
debug_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	int32_t pid_i = 0;
	if (mcpc_tool_get_tpropval_i32 (tool, "pid", &pid_i) != MCPC_EC_0 || pid_i <= 0) {
		errf (ucbr, "'pid' is a required positive integer");
		return;
	}
	DWORD pid = debug_session_for ((DWORD) pid_i);
	if (!pid) {
		errf (ucbr, "no debug session for pid=%d (launch it with debug:1)",
		      (int) pid_i);
		return;
	}

	//NOTE: the two families are exclusive, the same discipline as get_output's
	//NOTE lines/bytes: a raw gdb command line, or one action — never both, and
	//NOTE never neither.
	bool has_raw = mcpc_tool_has_tpropval (tool, "raw");
	bool has_action = mcpc_tool_has_tpropval (tool, "action");
	if (has_raw && has_action) {
		errf (ucbr, "'raw' and 'action' cannot be combined (one gdb command line, or "
		      "one action)");
		return;
	}
	if (!has_raw && !has_action) {
		errf (ucbr, "'action' is required (or 'raw' for a raw gdb command line)");
		return;
	}

	int wait_ms = get_i32 (tool, ucbr, "wait_ms", 0);
	if (wait_ms == INT32_MIN) return;
	if (wait_ms < 0) wait_ms = 0;
	if (wait_ms > 30000) wait_ms = 30000;
	int timeout_ms = get_i32 (tool, ucbr, "timeout_ms", 5000);
	if (timeout_ms == INT32_MIN) return;
	if (timeout_ms < 100) timeout_ms = 100;
	if (timeout_ms > 60000) timeout_ms = 60000;

	char resp[16384];		//NOTE: the raw reply's cap.
	char events[4096];
	char head[256];

	if (has_raw) {
		char raw[4096] = { 0 };
		if (!get_str (tool, ucbr, "raw", raw, sizeof raw, true)) return;
		if (!raw[0]) { errf (ucbr, "'raw' cannot be empty"); return; }
		char text[4096];
		int rc = wintest_debug_exec (pid, raw, resp, sizeof resp, timeout_ms,
					      text, sizeof text);
		if (rc == -1) { errf (ucbr, "the debug session vanished"); return; }
		if (rc == -2) {
			errf (ucbr, "the command could not be written (gdb gone?)");
			return;
		}
		if (rc == -3) {
			snprintf (head, sizeof head,
				  "no response within %d ms (the command may still land; "
				  "its record rides the next call's events)\n", timeout_ms);
			textf (ucbr, "%s", head);
		} else if (dbg_report_error (ucbr, resp)) {
			//NOTE: reported through the error channel; the events below
			//NOTE still ride along.
		} else {
			snprintf (head, sizeof head, "pid=%u: %s\n", (unsigned) pid, resp);
			textf (ucbr, "%s", head);
			//NOTE: the console text the command produced (the bt, print,
			//NOTE info ... answers live here, not in the '^' record).
			if (text[0]) textf (ucbr, "%s", text);
		}
		//NOTE: the async records drained so far ride along, capped.
		size_t ne = wintest_debug_drain (pid, events, sizeof events);
		if (ne) textf (ucbr, "events since the last call:\n%s", events);
		return;
	}

	char action[64] = { 0 };
	if (!get_str (tool, ucbr, "action", action, sizeof action, true)) return;

	//NOTE: the actions that move the inferior and then stop: the stop is the
	//NOTE result, so they wait for it by default (2 s) rather than answering
	//NOTE "^running" and nothing else. continue waits only when asked.
	int eff_wait = wait_ms;
	if (!mcpc_tool_has_tpropval (tool, "wait_ms")
	    && (!strcmp (action, "step") || !strcmp (action, "next")
		|| !strcmp (action, "finish") || !strcmp (action, "interrupt")))
		eff_wait = 2000;

	if (!strcmp (action, "status")) {
		struct wintest_debug_info info;
		wintest_debug_info_get (pid, &info);
		if (!info.have) { errf (ucbr, "the debug session vanished"); return; }
		snprintf (head, sizeof head,
			  "pid=%u state=%s gdb_pid=%u app_alive=%s gdb_alive=%s "
			  "stops total=%llu since_last_call=%llu\n",
			  (unsigned) pid, info.state, (unsigned) info.gdb_pid,
			  info.app_alive ? "yes" : "no", info.gdb_alive ? "yes" : "no",
			  (unsigned long long) info.stop_total,
			  (unsigned long long) info.stop_seen);
		textf (ucbr, "%s", head);
		if (info.fail[0]) textf (ucbr, "why: %s\n", info.fail);
		size_t ne = wintest_debug_drain (pid, events, sizeof events);
		if (ne) textf (ucbr, "events since the last call:\n%s", events);
		return;
	}
	if (!strcmp (action, "run")) {
		//NOTE: gdb cannot restart an attached-and-exited program; the reply
		//NOTE: sends the caller back to launch with debug:1.
		struct wintest_debug_info info;
		wintest_debug_info_get (pid, &info);
		if (info.have && info.stop_total &&
		    (!strcmp (info.state, "exited"))) {
			textf (ucbr, "the inferior exited; relaunch with debug:1 "
				  "(gdb cannot restart an attached program)");
			return;
		}
		textf (ucbr, "the app is already running under gdb; use continue/step/next/"
		      "finish/interrupt (gdb cannot restart an attached inferior)");
		return;
	}
	if (!strcmp (action, "continue")) {
		int rc = wintest_debug_exec (pid, "continue&", resp, sizeof resp,
					      timeout_ms, NULL, 0);
		if (rc) { errf (ucbr, "the continue did not complete (rc %d)", rc); return; }
		if (dbg_report_error (ucbr, resp)) return;
		if (eff_wait > 0) {
			uint64_t stops = 0;
			if (wintest_debug_wait_stop (pid, eff_wait, &stops))
				snprintf (head, sizeof head,
					  "continued; stopped (%llu stop(s) in %d ms)\n",
					  (unsigned long long) stops, eff_wait);
			else
				snprintf (head, sizeof head,
					  "continued; no stop within %d ms\n", eff_wait);
			textf (ucbr, "%s", head);
		} else {
			textf (ucbr, "continued\n");
		}
		size_t ne = wintest_debug_drain (pid, events, sizeof events);
		if (ne) textf (ucbr, "events since the last call:\n%s", events);
		return;
	}
	if (!strcmp (action, "interrupt") || !strcmp (action, "step")
	    || !strcmp (action, "next") || !strcmp (action, "finish")) {
		const char* cmd = action;	//NOTE: the console forms share the action's name
		int rc = wintest_debug_exec (pid, cmd, resp, sizeof resp, timeout_ms,
					      NULL, 0);
		if (rc) { errf (ucbr, "the %s did not complete (rc %d)", action, rc); return; }
		if (dbg_report_error (ucbr, resp)) return;
		uint64_t stops = 0;
		bool stopped = wintest_debug_wait_stop (pid, eff_wait, &stops);
		snprintf (head, sizeof head, "%s: %s\n", action,
			  stopped ? "stopped" : "no stop within the wait");
		textf (ucbr, "%s", head);
		size_t ne = wintest_debug_drain (pid, events, sizeof events);
		if (ne) textf (ucbr, "events since the last call:\n%s", events);
		return;
	}
	if (!strcmp (action, "backtrace")) {
		char text[4096];
		int rc = wintest_debug_exec (pid, "bt", resp, sizeof resp, timeout_ms,
					      text, sizeof text);
		if (rc) { errf (ucbr, "the backtrace did not complete (rc %d)", rc); return; }
		if (dbg_report_error (ucbr, resp)) return;
		if (!text[0]) {
			textf (ucbr, "no frames (the inferior may not be stopped)\n");
			return;
		}
		textf (ucbr, "pid=%u backtrace:\n%s", (unsigned) pid, text);
		return;
	}
	if (!strcmp (action, "print")) {
		char expr[2048] = { 0 };
		if (!get_str (tool, ucbr, "expr", expr, sizeof expr, true)) return;
		if (!expr[0]) { errf (ucbr, "'expr' cannot be empty"); return; }
		if (!dbg_fragment_ok (expr)) {
			errf (ucbr, "'expr' contains a control character (a newline would "
			      "split the gdb command)");
			return;
		}
		char cmd[2200];
		snprintf (cmd, sizeof cmd, "print %s", expr);
		char text[4096];
		int rc = wintest_debug_exec (pid, cmd, resp, sizeof resp, timeout_ms,
					      text, sizeof text);
		if (rc) { errf (ucbr, "the print did not complete (rc %d)", rc); return; }
		if (dbg_report_error (ucbr, resp)) return;
		//NOTE: gdb answers `print 1+1` with `$1 = 2` as console text.
		textf (ucbr, "%s\n", text[0] ? text : "(no value)");
		return;
	}
	if (!strcmp (action, "threads")) {
		char text[4096];
		int rc = wintest_debug_exec (pid, "info threads", resp, sizeof resp,
					      timeout_ms, text, sizeof text);
		if (rc) { errf (ucbr, "the thread list did not complete (rc %d)", rc); return; }
		if (dbg_report_error (ucbr, resp)) return;
		if (!text[0]) {
			textf (ucbr, "no threads reported\n");
			return;
		}
		textf (ucbr, "pid=%u threads:\n%s", (unsigned) pid, text);
		return;
	}
	if (!strcmp (action, "breakpoint")) {
		bool has_where = mcpc_tool_has_tpropval (tool, "where");
		bool has_bp = mcpc_tool_has_tpropval (tool, "bp");
		if (has_where && has_bp) {
			errf (ucbr, "'where' and 'bp' cannot be combined (set or clear)");
			return;
		}
		if (has_where) {
			char where[1024] = { 0 };
			if (!get_str (tool, ucbr, "where", where, sizeof where, true)) return;
			if (!where[0]) { errf (ucbr, "'where' cannot be empty"); return; }
			if (!dbg_fragment_ok (where)) {
				errf (ucbr, "'where' contains a control character");
				return;
			}
			char cmd[1100];
			snprintf (cmd, sizeof cmd, "break %s", where);
			char text[2048];
			int rc = wintest_debug_exec (pid, cmd, resp, sizeof resp,
						      timeout_ms, text, sizeof text);
			if (rc) { errf (ucbr, "the breakpoint was not set (rc %d)", rc); return; }
			if (dbg_report_error (ucbr, resp)) return;
			//NOTE: gdb answers `break helper` with "Breakpoint 1 at 0x...:
			//NOTE file ..., line 13." as console text.
			textf (ucbr, "%s\n", text[0] ? text : "breakpoint set");
		} else if (has_bp) {
			int32_t bp = get_i32 (tool, ucbr, "bp", 0);
			if (bp == INT32_MIN) return;
			if (bp < 1) { errf (ucbr, "'bp' must be a positive breakpoint number"); return; }
			char cmd[32];
			snprintf (cmd, sizeof cmd, "delete %d", (int) bp);
			int rc = wintest_debug_exec (pid, cmd, resp, sizeof resp,
						      timeout_ms, NULL, 0);
			if (rc) { errf (ucbr, "the breakpoint was not cleared (rc %d)", rc); return; }
			if (dbg_report_error (ucbr, resp)) return;
			textf (ucbr, "breakpoint %d cleared\n", (int) bp);
		} else {
			char text[4096];
			int rc = wintest_debug_exec (pid, "info break", resp, sizeof resp,
						      timeout_ms, text, sizeof text);
			if (rc) { errf (ucbr, "the breakpoint list did not complete (rc %d)", rc); return; }
			if (dbg_report_error (ucbr, resp)) return;
			if (!text[0]) {
				textf (ucbr, "no breakpoints\n");
				return;
			}
			textf (ucbr, "pid=%u breakpoints:\n%s", (unsigned) pid, text);
		}
		return;
	}
	if (!strcmp (action, "memory")) {
		char addr[64] = { 0 };
		if (!get_str (tool, ucbr, "addr", addr, sizeof addr, true)) return;
		if (!addr[0]) { errf (ucbr, "'addr' cannot be empty"); return; }
		if (!dbg_fragment_ok (addr)) {
			errf (ucbr, "'addr' contains a control character");
			return;
		}
		int32_t length = get_i32 (tool, ucbr, "length", 64);
		if (length == INT32_MIN) return;
		if (length < 1) length = 1;
		if (length > 4096) length = 4096;
		char cmd[128];
		snprintf (cmd, sizeof cmd, "x/%dxb %s", (int) length, addr);
		char text[8192];
		int rc = wintest_debug_exec (pid, cmd, resp, sizeof resp, timeout_ms,
					      text, sizeof text);
		if (rc) { errf (ucbr, "the memory read did not complete (rc %d)", rc); return; }
		if (dbg_report_error (ucbr, resp)) return;
		if (!text[0]) {
			textf (ucbr, "no memory reported\n");
			return;
		}
		textf (ucbr, "pid=%u memory at %s (%d bytes%s):\n%s", (unsigned) pid, addr,
		      (int) length, length == 4096 ? ", capped" : "", text);
		return;
	}
	if (!strcmp (action, "detach")) {
		if (wintest_debug_detach_pid (pid)) {
			errf (ucbr, "the debug session vanished");
			return;
		}
		textf (ucbr, "detached: the app runs on, un-debugged (every other tool keeps "
		      "working against it)\n");
		return;
	}
	if (!strcmp (action, "kill")) {
		//NOTE: the console kill (set confirm off at spawn means no prompt):
		//NOTE gdb terminates the inferior, then the session is dropped.
		wintest_debug_exec (pid, "kill", resp, sizeof resp, 2000, NULL, 0);
		wintest_debug_detach_pid (pid);
		textf (ucbr, "killed: the inferior exited and the session is dropped\n");
		return;
	}
	errf (ucbr, "unknown action '%s' (status, run, continue, interrupt, step, next, "
	      "finish, backtrace, print, breakpoint, threads, memory, detach, kill — or "
	      "'raw' for any other gdb command)", action);
}

static void
list_outputs_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	(void) tool;
	//NOTE: a stack array of every possible entry (~11 KiB on the server thread's
	//NOTE stack): the tool never posts a job, and the table is capped anyway.
	struct wintest_output_entry ents[WINTEST_MAX_TREE];
	size_t n = wintest_output_list (ents, WINTEST_MAX_TREE);
	if (!n) {
		textf (ucbr, "no captured output (nothing launched yet, or every entry "
			 "was released)");
		return;
	}
	char head[192];
	snprintf (head, sizeof head, "%llu captured output %s\n",
		  (unsigned long long) n, n == 1 ? "entry" : "entries");
	mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
	for (size_t i = 0; i < n; i++) {
		char name[64] = "";
		wintest_proc_name (ents[i].pid, name, sizeof name);
		if (name[0])
			snprintf (head, sizeof head, "pid=%lu %s running=%s seq=%llu\n",
				  (unsigned long) ents[i].pid, name,
				  ents[i].running ? "yes" : "no",
				  (unsigned long long) ents[i].seq);
		else
			snprintf (head, sizeof head, "pid=%lu running=%s seq=%llu\n",
				  (unsigned long) ents[i].pid,
				  ents[i].running ? "yes" : "no",
				  (unsigned long long) ents[i].seq);
		mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
		for (int k = 0; k < 2; k++) {
			char drops[48] = "";
			if (ents[i].evicted_lines[k])
				snprintf (drops, sizeof drops, " (%llu lines)",
					  (unsigned long long) ents[i].evicted_lines[k]);
			snprintf (head, sizeof head,
				  "  %s: %llu lines, %llu bytes written, %llu kept, %llu "
				  "dropped%s\n",
				  k ? "stderr" : "stdout",
				  (unsigned long long) ents[i].lines[k],
				  (unsigned long long) ents[i].total[k],
				  (unsigned long long) ents[i].kept[k],
				  (unsigned long long) ents[i].evicted[k], drops);
			mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", head);
		}
	}
	if (n == WINTEST_MAX_TREE)
		textf (ucbr, "table full (%d); oldest output was evicted",
		      (int) WINTEST_MAX_TREE);
}


//
//	capture
//

static void
capture_start_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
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
		errf (ucbr, "capture is already running; stop it first");
		return;
	}
	//NOTE: a recording is activity on the session even though it names no window:
	//NOTE: no app is to be closed for idleness while one is running.
	wintest_touch_all ();
	//NOTE: the initial capture, through the same grab path (front window,
	//NOTE: dedup set fresh so it always lands).
	wintest_rec_shot (REC_INIT, 0, true);
	//NOTE: the clamp is named with its own number: the tick is a constant, and a
	//NOTE message that says "200 ms" while the build ticks at something else is a
	//NOTE lie the agent then designs around.
	char clampnote[64] = "";
	if (clamped)
		snprintf (clampnote, sizeof clampnote, " (every_ms clamped to the %d ms tick)",
			  WINTEST_REC_MIN_INTERVAL);
	textf (ucbr, "capture started: every_ms=%d, before=%d, after=%d, max_frames=%d; "
	       "initial frame captured%s",
	       every_ms, before != 0, after != 0, max_frames, clampnote);
}


// The trigger's manifest name: "action#2 before" for action frames, the rest
// are single words.
static const char*
rec_trigger_desc (enum wintest_rec_trigger trig, ULONGLONG seq, bool before)
{
	static char tmp[64];
	switch (trig) {
		case REC_INIT:	return "init";
		case REC_TIME:	return "time";
		case REC_STOP:	return "stop";
		case REC_ACTION:
			snprintf (tmp, sizeof tmp, "action#%llu %s",
				  (unsigned long long) seq, before ? "before" : "after");
			return tmp;
	}
	return "?";
}


static void
capture_stop_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	(void) tool;
	if (!wintest_rec_active ()) {
		errf (ucbr, "capture is not running");
		return;
	}
	//NOTE: the final screenshot: the front window at the moment of stopping,
	//NOTE: through the same dedup path as every other frame.
	wintest_rec_shot (REC_STOP, 0, false);
	struct wintest_rec_result res;
	if (wintest_rec_stop (&res)) {
		errf (ucbr, "capture is not running");
		return;
	}

	for (size_t i = 0; i < res.nframes; i++) {
		const struct wintest_rec_frame* f = &res.frames[i];
		if (f->dup) {
			textf (ucbr,
				"frame %zu/%zu: t=+%llu ms, %s, hwnd=%llu title=\"%s\", "
				"duplicate of frame %zu (identical image; capture_frame "
				"serves a copy of it)",
				i + 1, res.nframes, (unsigned long long) (f->t - res.t0),
				rec_trigger_desc (f->trigger, f->action_seq, f->before),
				(unsigned long long) (intptr_t) f->hwnd, f->title,
				f->dup_of + 1);
			continue;
		}
		textf (ucbr,
			"frame %zu/%zu: t=+%llu ms, %s, hwnd=%llu title=\"%s\", real %dx%d, "
			"image %dx%d, %zu bytes, scale %g%s",
			i + 1, res.nframes, (unsigned long long) (f->t - res.t0),
			rec_trigger_desc (f->trigger, f->action_seq, f->before),
			(unsigned long long) (intptr_t) f->hwnd, f->title,
			f->real_w, f->real_h, f->img_w, f->img_h, f->len, f->scale,
			f->scaled_down ? ", auto-halved" : "");
	}
	if (res.nframes)
		textf (ucbr, "the %zu frame(s) are kept; fetch one with capture_frame "
		       "(1-based index, -1 = last)", res.nframes);

	for (size_t i = 0; i < res.nevents; i++) {
		const struct wintest_rec_event* e = &res.events[i];
		char corr[128] = "-";
		size_t off = 0;
		bool any = false;
		for (size_t k = 0; k < res.nframes; k++) {
			const struct wintest_rec_frame* f = &res.frames[k];
			if (f->trigger != REC_ACTION || f->action_seq != e->seq) continue;
			int n = snprintf (corr + off, sizeof corr - off, "%s%llu(%s)",
					  any ? " " : "", (unsigned long long) (k + 1),
					  f->before ? "before" : "after");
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

	textf (ucbr, "capture stopped: %zu frames (%zu of them duplicates kept as "
	       "copies of the frame they match), %zu events, %.1f MiB of images",
	       res.nframes, res.duplicates, res.nevents,
	       (double) res.total_bytes / (1024.0 * 1024.0));
	if (res.capped)
		textf (ucbr, "frame cap reached: later triggers recorded events only");
	if (res.hard_capped)
		textf (ucbr, "payload hard cap reached (%u MiB): frames stopped being added",
			(unsigned) (WINTEST_REC_HARD_BYTES >> 20));
	if (res.skipped)
		textf (ucbr, "%zu capture(s) skipped (window gone mid-flight)", res.skipped);
	//NOTE: the frames stay reachable by capture_frame until the next
	//NOTE: capture_start; the events were the caller's to print.
	wintest_rec_keep (&res);
	wintest_rec_result_free (&res);
}


static void
capture_frame_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	int index = get_i32 (tool, ucbr, "index", -1);
	if (index == INT32_MIN) return;
	size_t total = wintest_rec_frame_count ();
	if (!total) {
		errf (ucbr, "no capture session; capture_start first "
		       "(kept frames live until the next capture_start)");
		return;
	}
	size_t n;
	if (index < 0) {
		n = total;		//NOTE: -1: the last kept frame.
	} else if (index == 0) {
		errf (ucbr, "'index' is 1-based; 0 is not a frame");
		return;
	} else {
		n = (size_t) index;
	}
	if (n > total) {
		errf (ucbr, "no frame %zu; the session kept %zu", n, total);
		return;
	}
	struct wintest_rec_frame_ref f;
	//NOTE: a live session may have appended frames since the count; the
	//NOTE: getter re-checks under the recorder's lock and this only fails
	//NOTE: on OOM or a vanished frame.
	if (wintest_rec_get_frame (n, &f)) {
		errf (ucbr, "frame %zu could not be read (out of memory?)", n);
		return;
	}
	char dup[64] = "";
	if (f.dup)
		snprintf (dup, sizeof dup, ", duplicate of frame %llu (a copy of its image)",
			  (unsigned long long) (f.dup_of + 1));
	textf (ucbr, "frame %zu/%zu: t=+%llu ms, %s, hwnd=%llu title=\"%s\", real %dx%d, "
	       "image %dx%d, %zu bytes, scale %g%s%s",
	       n, total, (unsigned long long) f.t,
	       rec_trigger_desc (f.trigger, f.action_seq, f.before),
	       (unsigned long long) (intptr_t) f.hwnd, f.title,
	       f.real_w, f.real_h, f.img_w, f.img_h, f.len, f.scale,
	       f.scaled_down ? ", auto-halved" : "", dup);
	mcpc_ucbr_toolcall_add_image (ucbr, f.png, f.len, "image/png");
	free (f.png);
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
//	set_screen
//
// The virtual screen profile: what a hooked app's GetSystemMetrics and display
// enumeration answer. Session state set before launch (apps launched afterwards
// inherit it) or changed mid-session (the live blocks are rewritten and the
// running apps get the display-change notifications a real change would fire).
// Unset is the default: everything falls through to the real machine.

enum wintest_screen_action { WT_SCREEN_SET, WT_SCREEN_CLEAR, WT_SCREEN_GET };

struct wintest_screen_job {
	int action;
	int width;
	int height;
	char text[512];
};

static int
wintest_screen_job_run (void* arg)
{
	struct wintest_screen_job* j = arg;
	if (j->action == WT_SCREEN_GET) {
		int w = 0, h = 0;
		if (wintest_screen_profile_get (&w, &h))
			snprintf (j->text, sizeof j->text,
				  "virtual screen is set: %dx%d — hooked apps launched from now on "
				  "report it, and the running ones were notified of it", w, h);
		else
			snprintf (j->text, sizeof j->text,
				  "virtual screen is not set: hooked apps fall through to the "
				  "real machine's metrics and enumerations");
		return 0;
	}
	if (j->action == WT_SCREEN_CLEAR) {
		wintest_screen_profile_clear ();
		wintest_screen_notify (0, 0);
		snprintf (j->text, sizeof j->text,
			  "virtual screen cleared: hooked apps fall through to the real machine's "
			  "metrics; the running ones were notified");
		return 0;
	}
	if (wintest_screen_profile_set (j->width, j->height)) {
		snprintf (j->text, sizeof j->text,
			  "rejected: width and height must both be integers in 16..16384 pixels");
		return 0;
	}
	wintest_screen_notify (j->width, j->height);
	snprintf (j->text, sizeof j->text,
		  "virtual screen set to %dx%d: live hooked apps were rewritten and notified; "
		  "apps launched from now on inherit it", j->width, j->height);
	return 0;
}

static void
set_screen_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	char action[32] = { 0 };
	if (!get_str (tool, ucbr, "action", action, sizeof action, true)) return;
	struct wintest_screen_job j = { WT_SCREEN_SET, 0, 0, { 0 } };
	if (!strcmp (action, "set")) {
		j.action = WT_SCREEN_SET;
		int w = get_i32 (tool, ucbr, "width", 0);
		if (w == INT32_MIN) return;
		int h = get_i32 (tool, ucbr, "height", 0);
		if (h == INT32_MIN) return;
		j.width = w;
		j.height = h;
	} else if (!strcmp (action, "clear")) {
		j.action = WT_SCREEN_CLEAR;
	} else if (!strcmp (action, "get")) {
		j.action = WT_SCREEN_GET;
	} else {
		errf (ucbr, "'action' must be one of: set, clear, get");
		return;
	}
	int rc = wintest_agent_run (wintest_screen_job_run, &j, sizeof j);
	if (wedge_failure (ucbr, "set_screen", rc)) return;
	agent_failure_text (j.text, sizeof j.text, rc);
	textf (ucbr, "%s", j.text);
}


//
//	set_clipboard
//
// The app's virtual clipboard: the bytes its clipboard stubs answer from and the
// ones its writes land in, in the hook block and nowhere else — the stubs never
// fall through, so neither the tool nor the app can reach the machine's
// clipboard from here, and the user's clipboard is never the app's. set stores
// text (UTF-8, as CF_UNICODETEXT by default) or base64 bytes for an explicit
// format, in the target app's block or every hooked app's, and the write posts
// WM_CLIPBOARDUPDATE at the app's windows the way a real clipboard change
// reaches a listening one. get reads a block's clipboard back: text formats
// decoded to UTF-8, anything else base64.

enum wintest_clip_action { WT_CLIP_SET, WT_CLIP_GET };

struct wintest_clip_job {
	int action;
	HWND hwnd;		//NULL: every hooked app
	uint32_t fmt;
	uint8_t* bytes;		//set: the wire bytes — owned by the caller's frame,
				//NOT freed by the job (an abandoned one still points
				//at them, the way launch's strings are)
	size_t len;
	char* text;		//the reply: wclip_buf, as the big reads do
	size_t textcap;
};

//NOTE: the base64 the binary formats travel as: the tool's arguments and replies
//NOTE are text, and a format's bytes are opaque to it.
static const char wintest_b64_chars[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Encode len bytes into out (NUL-terminated); how many characters were written,
// or 0 when out is too small (the caller sizes it 4/3 of the data plus slack).
static size_t
wintest_b64_encode (const uint8_t* src, size_t len, char* out, size_t cap)
{
	size_t need = ((len + 2) / 3) * 4 + 1;
	if (cap < need) return 0;
	size_t k = 0;
	for (size_t i = 0; i < len; i += 3) {
		uint32_t v = (uint32_t) src[i] << 16;
		if (i + 1 < len) v |= (uint32_t) src[i + 1] << 8;
		if (i + 2 < len) v |= (uint32_t) src[i + 2];
		out[k++] = wintest_b64_chars[(v >> 18) & 0x3f];
		out[k++] = wintest_b64_chars[(v >> 12) & 0x3f];
		out[k++] = i + 1 < len ? wintest_b64_chars[(v >> 6) & 0x3f] : '=';
		out[k++] = i + 2 < len ? wintest_b64_chars[v & 0x3f] : '=';
	}
	out[k] = '\0';
	return k;
}

// Decode in into out (up to cap bytes); *len gets how many. false on anything
// that is not base64: a length that cannot stand fours, a character outside the
// alphabet, padding anywhere but the end, or more bytes than cap holds.
static bool
wintest_b64_decode (const char* in, uint8_t* out, size_t cap, size_t* len)
{
	static int tab[256];
	static bool tab_ready;
	if (!tab_ready) {
		for (int i = 0; i < 256; i++) tab[i] = -1;
		for (int i = 0; i < 64; i++) tab[(unsigned char) wintest_b64_chars[i]] = i;
		tab_ready = true;
	}
	size_t n = strlen (in);
	if (!n || n % 4) return false;
	size_t k = 0;
	for (size_t i = 0; i < n; i += 4) {
		int v0 = tab[(unsigned char) in[i]];
		int v1 = tab[(unsigned char) in[i + 1]];
		if (v0 < 0 || v1 < 0) return false;
		bool p2 = in[i + 2] == '=';
		bool p3 = in[i + 3] == '=';
		//NOTE: padding only as the trailing pair: "A===" and "AB=A" are not
		//NOTE base64, whatever a lenient decoder might say.
		if (p3 && !p2) return false;
		int v2 = p2 ? 0 : tab[(unsigned char) in[i + 2]];
		int v3 = p3 ? 0 : tab[(unsigned char) in[i + 3]];
		if (v2 < 0 || v3 < 0) return false;
		size_t take = (p2 && p3) ? 1 : p2 ? 2 : 3;
		if (k + take > cap) return false;
		uint32_t v = ((uint32_t) v0 << 18) | ((uint32_t) v1 << 12) |
			     ((uint32_t) v2 << 6) | (uint32_t) v3;
		if (take > 1) out[k++] = (uint8_t) (v >> 16);
		if (take > 2) out[k++] = (uint8_t) (v >> 8);
		if (!p3) out[k++] = (uint8_t) v;
	}
	*len = k;
	return true;
}

// UTF-8 text to the wire bytes of a text format, terminator included: the
// format's own encoding on the way out (UTF-16 for CF_UNICODETEXT, the ANSI
// code page for CF_TEXT). The bytes are malloc'd — the job writes them into the
// block as they stand — and *len is their size. false when the text does not
// convert or does not fit the block's cap.
static bool
wintest_clip_text_encode (uint32_t fmt, const char* utf8, uint8_t** out, size_t* len)
{
	int wlen = MultiByteToWideChar (CP_UTF8, 0, utf8, -1, NULL, 0);
	if (wlen <= 0) return false;
	if ((size_t) wlen * sizeof (wchar_t) > WINTEST_HOOK_CLIP_CAP) return false;
	wchar_t* w = malloc ((size_t) wlen * sizeof *w);
	if (!w) return false;
	if (MultiByteToWideChar (CP_UTF8, 0, utf8, -1, w, wlen) != wlen) {
		free (w);
		return false;
	}
	if (fmt == CF_UNICODETEXT) {
		*out = (uint8_t*) w;	//NOTE: the UTF-16 *is* the wire format: handed on.
		*len = (size_t) wlen * sizeof *w;
		return true;
	}
	int alen = WideCharToMultiByte (CP_ACP, 0, w, -1, NULL, 0, NULL, NULL);
	if (alen <= 0 || (size_t) alen > WINTEST_HOOK_CLIP_CAP) {
		free (w);
		return false;
	}
	uint8_t* a = malloc ((size_t) alen);
	if (!a) {
		free (w);
		return false;
	}
	if (WideCharToMultiByte (CP_ACP, 0, w, -1, (char*) a, alen, NULL, NULL) != alen) {
		free (w);
		free (a);
		return false;
	}
	free (w);
	*out = a;
	*len = (size_t) alen;
	return true;
}

// The wire bytes of a text format to UTF-8 text, as the tool quotes it: the
// format's own encoding on the way in, its terminator stripped (a wire detail,
// not content). How many characters were written, NUL aside; 0 when it does not
// convert or does not fit.
static size_t
wintest_clip_text_decode (uint32_t fmt, const uint8_t* bytes, size_t len, char* out,
			  size_t cap)
{
	if (fmt == CF_UNICODETEXT) {
		//NOTE: the terminator is a whole UTF-16 unit, so the zeros come off in
		//NOTE pairs: stripping single bytes would take the high byte of a last
		//NOTE ASCII character with it, the length would go odd, and the text
		//NOTE would lose its final character (measured — "…89"
		//NOTE read back as "…8"). The real API's -1 reads stop at the unit.
		while (len >= 2 && bytes[len - 1] == 0 && bytes[len - 2] == 0) len -= 2;
		if (len % 2) len -= len % 2;	//NOTE: a malformed odd length: whole units.
		if (!len) return 0;
		int mlen = WideCharToMultiByte (CP_UTF8, 0, (LPCWSTR) bytes, (int) (len / 2),
						NULL, 0, NULL, NULL);
		if (mlen <= 0 || (size_t) mlen + 1 > cap) return 0;
		if (WideCharToMultiByte (CP_UTF8, 0, (LPCWSTR) bytes, (int) (len / 2), out,
					 mlen, NULL, NULL) != mlen)
			return 0;
		out[mlen] = '\0';
		return (size_t) mlen;
	}
	//NOTE: CF_TEXT: one NUL byte at the end, and no DBCS trail byte is ever 0, so
	//NOTE the byte-wise strip is safe here. The ANSI code page's spelling, through
	//NOTE the wide middle the conversion pair wants.
	while (len && bytes[len - 1] == 0) len--;
	int wlen = MultiByteToWideChar (CP_ACP, 0, (LPCSTR) bytes, (int) len, NULL, 0);
	if (wlen <= 0) return 0;
	wchar_t* w = malloc ((size_t) wlen * sizeof *w);
	if (!w) return 0;
	if (MultiByteToWideChar (CP_ACP, 0, (LPCSTR) bytes, (int) len, w, wlen) != wlen) {
		free (w);
		return 0;
	}
	int mlen = WideCharToMultiByte (CP_UTF8, 0, w, wlen, NULL, 0, NULL, NULL);
	if (mlen <= 0 || (size_t) mlen + 1 > cap) {
		free (w);
		return 0;
	}
	if (WideCharToMultiByte (CP_UTF8, 0, w, wlen, out, mlen, NULL, NULL) != mlen) {
		free (w);
		return 0;
	}
	free (w);
	out[mlen] = '\0';
	return (size_t) mlen;
}

// Append a fixed tail to the reply at off; the new offset, or off unchanged when
// the reply is full — the walk then ends, the way list_windows' does.
static size_t
wclip_put (struct wintest_clip_job* j, size_t off, const char* s)
{
	size_t n = strlen (s);
	if (off + n + 1 > j->textcap) return off;
	memcpy (j->text + off, s, n + 1);
	return off + n;
}

static int
wintest_clip_job_run (void* a)
{
	struct wintest_clip_job* j = a;
	if (j->action == WT_CLIP_GET) {
		//NOTE: the read: the named app's block, or every hooked app's, a line
		//NOTE each — pid, title, format, length, and the content: text formats
		//NOTE decoded to UTF-8, anything else base64.
		static struct wintest_window wins[WINTEST_MAX_WINDOWS];
		ssize_t nw = wintest_list_windows (wins, WINTEST_MAX_WINDOWS);
		DWORD pids[WINTEST_MAX_TREE];
		size_t np;
		if (j->hwnd) {
			DWORD pid = 0;
			GetWindowThreadProcessId (j->hwnd, &pid);
			pids[0] = pid;
			np = 1;
		} else {
			np = wintest_hook_pids (pids, WINTEST_MAX_TREE);
		}
		size_t off = 0;
		for (size_t i = 0; i < np; i++) {
			const char* title = "?";
			for (ssize_t k = 0; k < nw; k++)
				if (wins[k].pid == pids[i]) {
					title = wins[k].title;
					break;
				}
			uint32_t fmt = 0;
			uint32_t len = 0;
			int rc = wintest_clip_get (pids[i], &fmt, &len, wclip_read,
						   sizeof wclip_read);
			char head[1024];
			int hn;
			if (rc == -1)
				hn = snprintf (head, sizeof head,
					       "clipboard pid=%u \"%s\": no hook block (the app "
					       "was not launched hooked)\n",
					       (unsigned) pids[i], title);
			else if (rc == -2)
				hn = snprintf (head, sizeof head,
					       "clipboard pid=%u \"%s\": nothing stored\n",
					       (unsigned) pids[i], title);
			else
				hn = snprintf (head, sizeof head,
					       "clipboard pid=%u \"%s\": format=%u, len=%u\n",
					       (unsigned) pids[i], title, fmt, len);
			if (hn < 0 || (size_t) hn >= j->textcap - off) break;
			memcpy (j->text + off, head, (size_t) hn);
			off += (size_t) hn;
			if (rc) continue;
			if (!len) {
				off = wclip_put (j, off, "(empty)\n");
				continue;
			}
			if (fmt == CF_UNICODETEXT || fmt == CF_TEXT) {
				size_t wr = wintest_clip_text_decode (fmt, wclip_read, len,
								      j->text + off,
								      j->textcap - off - 1);
				if (!wr)
					off = wclip_put (j, off, "(text did not convert)\n");
				else {
					off += wr;
					off = wclip_put (j, off, "\n");
				}
				continue;
			}
			size_t need = ((size_t) len + 2) / 3 * 4 + 1;
			if (j->textcap - off - 1 < need) {
				off = wclip_put (j, off, "(base64 does not fit the reply)\n");
				continue;
			}
			size_t wl = wintest_b64_encode (wclip_read, len, j->text + off,
							j->textcap - off);
			if (!wl)
				off = wclip_put (j, off, "(base64 failed)\n");
			else {
				off += wl;
				off = wclip_put (j, off, "\n");
			}
		}
		if (!off) {
			snprintf (j->text, j->textcap,
				  np ? "clipboard: nothing read"
				    : "no hooked apps to read — launch one with hook, or name "
				      "an hwnd");
			return 0;
		}
		j->text[off] = '\0';
		return 0;
	}
	//NOTE: the write: the named app's block, or every hooked app's — the bytes
	//NOTE land under each block's write lock and the app's windows hear
	//WM_CLIPBOARDUPDATE, the way a real clipboard change reaches a listener.
	if (j->hwnd) {
		DWORD pid = 0;
		GetWindowThreadProcessId (j->hwnd, &pid);
		if (wintest_clip_set (pid, j->fmt, j->bytes, j->len)) {
			snprintf (j->text, j->textcap,
				  "pid %u has no hook block — the app was not launched hooked, "
				  "and its clipboard is the machine's, which set_clipboard never "
				  "touches", (unsigned) pid);
			return 0;
		}
		snprintf (j->text, j->textcap,
			  "clipboard set for pid %u: format=%u, %llu bytes; its windows were "
			  "notified with WM_CLIPBOARDUPDATE",
			  (unsigned) pid, j->fmt, (unsigned long long) j->len);
		return 0;
	}
	int n = wintest_clip_set_all (j->fmt, j->bytes, j->len);
	if (!n) {
		snprintf (j->text, j->textcap,
			  "no hooked app to write to — launch one with hook, or name an hwnd");
		return 0;
	}
	snprintf (j->text, j->textcap,
		  "clipboard set for %d hooked app(s): format=%u, %llu bytes; their windows "
		  "were notified with WM_CLIPBOARDUPDATE",
		  n, j->fmt, (unsigned long long) j->len);
	return 0;
}

static void
set_clipboard_call (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	char action[32] = { 0 };
	if (!get_str (tool, ucbr, "action", action, sizeof action, true)) return;
	struct wintest_clip_job j = { WT_CLIP_SET, NULL, 0, NULL, 0, wclip_buf,
				      sizeof wclip_buf };
	j.text[0] = '\0';
	HWND hwnd = NULL;
	if (mcpc_tool_has_tpropval (tool, "hwnd")) {
		hwnd = get_hwnd (tool, ucbr);
		if (!hwnd) return;
		hwnd = touch_hwnd (hwnd);
	}
	j.hwnd = hwnd;
	int fmt = get_i32 (tool, ucbr, "format", CF_UNICODETEXT);
	if (fmt == INT32_MIN) return;
	if (fmt < 0) {
		errf (ucbr, "'format' is a clipboard format number and cannot be negative");
		return;
	}
	j.fmt = (uint32_t) fmt;
	if (!strcmp (action, "get")) {
		j.action = WT_CLIP_GET;
		int rc = wintest_agent_run (wintest_clip_job_run, &j, sizeof j);
		if (wedge_failure (ucbr, "set_clipboard", rc)) return;
		agent_failure_text (j.text, j.textcap, rc);
		//NOTE: straight to the reply, not through textf: the content is big
		//NOTE (see wclip_buf), and textf stages through 8 KiB.
		mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", j.text);
		return;
	}
	if (strcmp (action, "set")) {
		errf (ucbr, "'action' must be one of: set, get");
		return;
	}
	//NOTE: set's payload: one of the two, converted here so the job writes into
	//NOTE the block exactly what the block's stubs will answer back.
	bool has_text = mcpc_tool_has_tpropval (tool, "text") != 0;
	bool has_b64 = mcpc_tool_has_tpropval (tool, "data_b64") != 0;
	if (has_text == has_b64) {
		errf (ucbr, "'set' takes one of: 'text' (UTF-8, stored as 'format' — "
		       "CF_UNICODETEXT by default) or 'data_b64' (base64 bytes for an "
		       "explicit format)");
		return;
	}
	if (has_text) {
		char* text = malloc (WINTEST_HOOK_CLIP_CAP + 64);
		if (!text) {
			errf (ucbr, "out of memory");
			return;
		}
		if (!get_str (tool, ucbr, "text", text, WINTEST_HOOK_CLIP_CAP + 64, true)) {
			free (text);
			return;
		}
		if (!wintest_clip_text_encode (j.fmt, text, &j.bytes, &j.len)) {
			errf (ucbr, "the text does not fit or convert for format %u (the block "
			       "holds %d bytes)", j.fmt, WINTEST_HOOK_CLIP_CAP);
			free (text);
			return;
		}
		free (text);
	} else {
		char* b64 = malloc ((size_t) WINTEST_HOOK_CLIP_CAP * 2);
		if (!b64) {
			errf (ucbr, "out of memory");
			return;
		}
		if (!get_str (tool, ucbr, "data_b64", b64, (size_t) WINTEST_HOOK_CLIP_CAP * 2,
			      true)) {
			free (b64);
			return;
		}
		j.bytes = malloc (WINTEST_HOOK_CLIP_CAP);
		if (!j.bytes) {
			errf (ucbr, "out of memory");
			free (b64);
			return;
		}
		if (!wintest_b64_decode (b64, j.bytes, WINTEST_HOOK_CLIP_CAP, &j.len)) {
			errf (ucbr, "'data_b64' is not base64, or is longer than the %d-byte "
			       "block cap", WINTEST_HOOK_CLIP_CAP);
			free (b64);
			free (j.bytes);
			j.bytes = NULL;
			return;
		}
		free (b64);
	}
	int rc = wintest_agent_run (wintest_clip_job_run, &j, sizeof j);
	if (wedge_failure (ucbr, "set_clipboard", rc)) {
		//NOTE: abandoned at the deadline: the wedged job still points at the
		//NOTE bytes, which are left standing the way launch's strings are.
		return;
	}
	agent_failure_text (j.text, j.textcap, rc);
	mcpc_ucbr_toolcall_add_text_printf8 (ucbr, "%s", j.text);
	free (j.bytes);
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
	P_IO ("hook", "Inject the input hook into the app (default 1: on). 0 starts it unhooked "
		      "— for an app that does not like being hooked, or needs none of it; the "
		      "message path drives it as before. A 32-bit target is skipped either way, "
		      "since the hook DLL is 64-bit. An app that cannot be hooked never fails "
		      "the launch: it runs unhooked and the reply says so and why. "
		      "describe_window reports whether the hook is alive in the app and which "
		      "input APIs it uses."),
	P_IO ("debug", "Launch under gdb (default 0: off). 1 resumes the app on its normal "
		      "schedule, then gdb attaches to the running process and continues it — the "
		      "app keeps its real pid and every other tool keeps working against it; the "
		      "debug tool drives gdb from there. Neither a gdb that cannot be found nor "
		      "one that fails to attach stops the launch: the app runs un-debugged and "
		      "the reply says which failed and why."),
};

static const struct wintest_tprop shot_props[] = {
	P_JO ("hwnd", "Window handle (decimal), exactly as list_windows reports it. Required in window mode (the default); not used in desktop mode."),
	P_SO ("mode", "window (the default) or desktop: desktop composites every visible window of the session's apps onto the virtual screen's canvas — the set_screen profile, or the real desktop when none is set — drawn where each window really sits, and returns the whole picture."),
};

// Which path an input tool takes. Every input tool carries it.
#define MODE_PROP P_IO ("mode", "Which path this input takes: 0 or omitted = auto (posted " \
			"messages, plus the hook feed when this app has one); 1 = posted messages " \
			"only; 2 = the hook feed only, with no posted message at all. " \
			"describe_window says which input APIs the app reads and whether " \
			"wintest's hook is in it.")

static const struct wintest_tprop move_props[] = {
	HWND_PROP,
	P_I ("x", "Scaled-space x of the point in the window's image (0 = left edge of its screenshot)."),
	P_I ("y", "Scaled-space y of the point in the window's image (0 = top edge of its screenshot)."),
	MODE_PROP,
};

static const struct wintest_tprop click_props[] = {
	HWND_PROP,
	P_I ("x", "Scaled-space x of the point in the window's image (0 = left edge of its screenshot)."),
	P_I ("y", "Scaled-space y of the point in the window's image (0 = top edge of its screenshot)."),
	P_SO ("button", "left (default), right or middle."),
	P_IO ("clicks", "1 (default) or 2 for a double click."),
	MODE_PROP,
};

static const struct wintest_tprop drag_props[] = {
	HWND_PROP,
	P_I ("x1", "Scaled-space x of the press point in the window's image."),
	P_I ("y1", "Scaled-space y of the press point in the window's image."),
	P_I ("x2", "Scaled-space x of the release point in the window's image."),
	P_I ("y2", "Scaled-space y of the release point in the window's image."),
	P_SO ("button", "left (default), right or middle."),
	P_IO ("duration_ms", "Drag duration in milliseconds (default 300)."),
	MODE_PROP,
};

static const struct wintest_tprop scroll_props[] = {
	HWND_PROP,
	P_I ("delta", "Wheel notches: positive up, negative down. One message carries at "
		      "most 273 notches; more is clamped."),
	MODE_PROP,
};

static const struct wintest_tprop type_props[] = {
	HWND_PROP,
	P_S ("text", "UTF-8 text to type. One call types 4095 characters at most; a "
		     "longer text is refused, so send it in parts."),
	P_IO ("replace", "1 = select the target's whole content first, so the text replaces "
			 "it; 0 (default) = type at the caret, appending to it. Only an edit "
			 "replaces; on any other target it is ignored. Use it for a field that "
			 "already holds a value you want to overwrite."),
	MODE_PROP,
};

static const struct wintest_tprop keys_props[] = {
	HWND_PROP,
	P_J ("keys", "Key names in press order, e.g. [\"ctrl\",\"shift\",\"s\"]."),
	P_IO ("hold_ms", "How long the keys stay down before the releases, in ms (0 or "
			"omitted = 20, max 10000). Pass a larger value to drive an app that reads "
			"held-key state (SDL_GetKeyboardState, GetAsyncKeyState, "
			"DirectInput) — a game polling at 60 Hz needs the key down for "
			"at least one of its frames, and a 20ms tap is invisible to it. "
			"Use 150-400 for walking, or send_message WM_KEYDOWN on its own "
			"to hold a key until you post WM_KEYUP."),
	MODE_PROP,
};

static const struct wintest_tprop rect_props[] = {
	HWND_PROP,
	P_IO ("x", "Scaled-space x of the window's new top-left corner (screen space); give with 'y'."),
	P_IO ("y", "Scaled-space y of the window's new top-left corner (screen space); give with 'x'."),
	P_IO ("width", "New width in scaled pixels; give with 'height'."),
	P_IO ("height", "New height in scaled pixels; give with 'width'."),
};

static const struct wintest_tprop wstate_props[] = {
	HWND_PROP,
	P_S ("action", "minimize, maximize, restore or front (front switches which window the "
		       "desktop keeps active; a z-order reorder may not commit)."),
};

static const struct wintest_tprop desc_props[] = {
	HWND_PROP,
	P_IO ("texts", "Append the window title, its child controls' texts (WM_GETTEXT) and "
		       "a one-level UI Automation tree (default 0)."),
};

static const struct wintest_tprop close_props[] = {
	HWND_PROP,
	P_IO ("timeout_ms", "Milliseconds to wait for the window to close before terminating its process (default 3000)."),
};

static const struct wintest_tprop kill_props[] = {
	P_I ("pid", "Process id to terminate."),
};

static const struct wintest_tprop output_props[] = {
	P_I ("pid", "Any pid of the app (the launch's, a window's or a child's): it is "
		    "resolved to the launch whose captured output it is."),
	P_SO ("mode", "'lines' (default) or 'bytes'. Lines mode addresses the output by "
		      "line number ('line'/'count'); bytes mode by byte offset "
		      "('offset'/'length'/'tail'). The wrong family's parameters are an "
		      "error, never ignored."),
	P_SO ("stream", "stdout, stderr or both (default)."),
	P_IO ("line", "Lines mode: the first line to return, 1-based over the ring's kept "
		      "content (line 1 is partial when bytes were evicted at the head). "
		      "Negative counts from the end ('tail -n' style); default 1."),
	P_IO ("count", "Lines mode: how many lines to return (default: to the end)."),
	P_IO ("offset", "Bytes mode: byte offset to read from in the stream's offset space "
			"(default 0; the next_offset a previous reply reported). Bytes before "
			"the ring's head were dropped and are reported as 'dropped'."),
	P_IO ("length", "Bytes mode: maximum bytes of text to return (default: everything "
			"available). The reply's next_offset advances only as far as the "
			"returned slice, so large output is paged with repeated calls."),
	P_IO ("tail", "Bytes mode: the stream's newest N bytes instead of paging from "
		      "'offset' — the cheap 'what did it just print?' query for a chatty "
		      "app (cannot be combined with 'offset')."),
	P_IO ("peek", "1 = sizes only, no text: each stream's line count and "
		      "written/kept/dropped counts (dropped carries its line count too) "
		      "plus next_line/next_offset — the cheap 'is there anything worth "
		      "reading?' query (default 0)."),
	P_IO ("clear", "1 = drop the buffers after reading (default 0). A finished app whose "
		       "both streams are then empty is released at once; a running app keeps "
		       "capturing into its cleared rings."),
	P_IO ("clear_after_read", "1 = clear the returned streams after the text (default "
		"0): the poll-and-forget mode for a long-running app whose output nobody "
		"re-reads. A finished app left with both streams empty is released at once. "
		"Every reply carries seq — the entry's clear counter — so a poller can tell "
		"'cleared under me' (seq moved) from 'new output' (counts moved); the reply's "
		"seq is the pre-clear one."),
};

static const struct wintest_tprop grep_props[] = {
	P_I ("pid", "Any pid of the app, resolved like get_output's."),
	P_S ("pattern", "Case-insensitive substring to look for, per line (no regex)."),
	P_SO ("stream", "stdout, stderr or both (default)."),
	P_IO ("line", "Scan starts at this line (1-based over the kept content; negative "
		      "counts from the end); default 1."),
	P_IO ("count", "Scan this many lines (default: to the end)."),
	P_IO ("max_lines", "Cap on matches returned (default 256, max 256); the reply says "
			   "when more were left."),
};

static const struct wintest_tprop debug_props[] = {
	P_I ("pid", "Any pid of the app's (resolved through the launch tree, like get_output's)."),
	P_SO ("action", "One of: status, run, continue, interrupt, step (into), next (over), "
		      "finish, backtrace, print, breakpoint, threads, memory, detach, kill. "
		      "Mutually exclusive with 'raw'."),
	P_SO ("expr", "print: the C expression to evaluate (gdb's print command)."),
	P_SO ("where", "breakpoint: function name, file:line, or *address to break at (gdb's "
		       "break command). Absent with 'bp' lists the breakpoints; 'where' clears none."),
	P_IO ("bp", "breakpoint: the breakpoint number to clear (gdb's delete command)."),
	P_SO ("addr", "memory: the address to read from (hex, e.g. \"0x7ff61a2b0000\", or a "
		      "gdb expression like \"$pc\")."),
	P_IO ("length", "memory: bytes to read (default 64, max 4096; large reads are truncated)."),
	P_IO ("wait_ms", "Milliseconds to wait for the next stop after continue (default 0: "
		      "return immediately with the buffered events). step/next/finish/"
		      "interrupt wait 2000 by default — their stop IS the result."),
	P_SO ("raw", "One raw gdb command line (console-style; this gdb has no MI command "
		     "table), e.g. \"show version\" or \"info registers\". wintest assigns the "
		     "token; the reply is the raw record, the console text it produced, and the "
		     "async records drained so far. Mutually exclusive with 'action'."),
	P_IO ("timeout_ms", "Raw command's response bound (default 5000, max 60000); on "
			   "timeout the command may still land and its record rides the next "
			   "call's events."),
};

static const struct wintest_tprop wait_props[] = {
	P_IO ("pid", "Match windows of this process id."),
	P_SO ("title_contains", "Match windows whose title contains this substring."),
	P_SO ("class", "Match windows of this window class."),
	P_IO ("timeout_ms", "Milliseconds to poll (default 10000, max 120000)."),
};

static const struct wintest_tprop rec_start_props[] = {
	P_IO ("every_ms",
	       "Time trigger: one frame every this many ms, driven by the agent thread's "
	       "idle tick (200 ms); a value below the tick is clamped to it. "
	       "0 (default) disables it."),
	P_IO ("before", "Capture before every action tool call (default 1)."),
	P_IO ("after", "Capture after every action tool call (default 1)."),
	P_IO ("max_frames",
	       "Frame cap (default 120, max 500); at the cap events keep recording but frames stop."),
};

static const struct wintest_tprop frame_props[] = {
	P_IO ("index", "1-based frame number as listed in the capture_stop manifest (frame N/M); "
		       "-1 (default) = the last kept frame."),
};

static const struct wintest_tprop point_props[] = {
	HWND_PROP,
	P_I ("x", "Scaled-space x of the image point (0 = left edge of the window's screenshot)."),
	P_I ("y", "Scaled-space y of the image point (0 = top edge of the window's screenshot)."),
};

static const struct wintest_tprop send_props[] = {
	HWND_PROP,
	P_J ("msg", "Window message id in decimal (e.g. 12 = WM_SETTEXT, 273 = WM_SYSCOMMAND)."),
	P_JO ("wparam", "wparam in decimal (default 0)."),
	P_JO ("lparam", "lparam in decimal (default 0; ignored when text is given)."),
	P_SO ("text", "UTF-8 text: lparam becomes a malloc'd UTF-16 buffer of that string for the send (WM_SETTEXT style)."),
	P_IO ("timeout_ms", "Milliseconds to wait for the target thread (default 2000, max 30000)."),
};

static const struct wintest_tprop utree_props[] = {
	HWND_PROP,
	P_IO ("max_depth", "How deep to walk the tree (default 6, max 12)."),
	P_IO ("max_elements", "Element budget (default 256, max 1024); truncation is reported."),
	P_IO ("bounds", "Append each element's current screen bounding rect (real pixels) — for aiming at sub-control parts like a slider thumb (default 0, off)."),
};

static const struct wintest_tprop uact_props[] = {
	HWND_PROP,
	P_S ("pattern", "invoke, toggle, set_value, select, expand, collapse or focus."),
	P_SO ("name", "Act on the first descendant with this UI Automation Name instead of the window itself."),
	P_JO ("value", "For set_value: the new value; a string for ValuePattern, a number for RangeValuePattern (sliders)."),
};

static const struct wintest_tprop screen_props[] = {
	P_S ("action", "set, clear or get."),
	P_IO ("width", "Virtual primary-screen width in pixels (required for set; 16..16384)."),
	P_IO ("height", "Virtual primary-screen height in pixels (required for set; 16..16384)."),
};

static const struct wintest_tprop clip_props[] = {
	P_S ("action", "set or get."),
	P_JO ("hwnd", "Target the app this window belongs to; omit to reach every hooked app on the desktop."),
	P_IO ("format", "Clipboard format number for set (default 13, CF_UNICODETEXT; 1 is CF_TEXT, the ANSI code page). Text formats take 'text'; any other format's bytes travel base64 in 'data_b64'."),
	P_SO ("text", "For set: the UTF-8 text to store. The wire bytes of the format (UTF-16 for CF_UNICODETEXT, ANSI for CF_TEXT, terminator included) are built from it."),
	P_SO ("data_b64", "For set: the bytes to store, base64-encoded, for an explicit 'format'."),
};

struct wintest_toolent {
	const char* name;
	const char* desc;
	mcpc_tcallcb_t cb;
	const struct wintest_tprop* props;
	size_t nprops;
};

#define T(name, desc, cb, props)	{ name, desc, cb, props, WINTEST_COUNTOF (props) }

static const struct wintest_toolent wintest_tooltable[] = {
	T ("launch",
	  "Launch a Windows application on the private agent desktop and wait for its first "
	  "window — the window of the launched process or of any process it spawns "
	  "(launcher, exec shim, Store stub). Returns the pid and the desktop's window list.",
	  launch_call, launch_props),
	T ("list_windows",
	  "List the top-level windows of the launched apps on the agent desktop "
	  "(hwnd, pid, exe, title, class, rect). Message boxes and other windows the "
	  "apps own are included; anything else is disregarded. The topmost "
	  "window in z-order is marked [front]; that is a z-order marker, not "
	  "an activation state, and input does not need a window to be [front].",
	  list_windows_call, none_props),
	T ("screenshot",
	  "Capture the window as a PNG image (PrintWindow, works off-screen), or — with "
	  "'mode':'desktop' — composite the whole agent desktop: every visible window of "
	  "the session's apps drawn onto the virtual screen's canvas (the set_screen "
	  "profile, or the real desktop when none is set) where each window really sits, "
	  "clipped at the canvas edge. The reply's text line carries the canvas size and "
	  "the number of windows composited.",
	  screenshot_call, shot_props),
	T ("mouse_move", "Move the pointer to an image point of the window (screenshot-pixel "
	  "space; the hidden desktop has no cursor of its own).",
	  mouse_move_call, move_props),
	T ("mouse_click",
	  "Click at an image point of the window (screenshot-pixel space, 0,0 = top-left of its "
	  "screenshot). button: left|right|middle. clicks: 1 or 2 (double click). A point "
	  "outside the client area is on the window frame: the reply names what it was — "
	  "the caption's close/minimize/maximize buttons post WM_CLOSE or the matching "
	  "SC_ command, while the caption and the borders are drag gestures that wintest "
	  "does not synthesise (no cursor on the agent desktop); use hit_test to see the "
	  "code a point has, and window_state or set_window_rect for geometry.",
	  mouse_click_call, click_props),
	T ("mouse_drag",
	  "Press at image point (x1,y1), drag to (x2,y2) over duration_ms, release.",
	  mouse_drag_call, drag_props),
	T ("mouse_scroll",
	  "Scroll wheel over the window: positive delta = up, negative = down, in notches.",
	  mouse_scroll_call, scroll_props),
	T ("type_text", "Type a UTF-8 string into the window as keystrokes.", type_text_call, type_props),
	T ("press_keys",
	  "Press a key chord in order, hold it, and release in reverse. Keys go to the "
	  "focused control, or to the control last clicked on this window when the app "
	  "reports no focus. Key names: ctrl, alt, shift, "
	  "win, enter, esc, tab, space, backspace, delete, insert, home, end, pgup, pgdn, "
	  "up, down, left, right, f1..f24, or single letters/digits. For an app that "
	  "polls held-key state rather than reading events, see hold_ms.",
	  press_keys_call, keys_props),
	T ("set_window_rect",
	  "Move and/or resize the window. Give the x/y pair for a new top-left corner "
	  "(scaled screen space) and/or the width/height pair in scaled pixels; at least "
	  "one pair is required, both members of a pair.",
	  set_window_rect_call, rect_props),
	T ("window_state",
	  "Change the window's state: minimize, maximize, restore (from minimized or "
	  "maximized) or front. The front action makes the window the agent desktop's "
	  "foreground (active) window and tries to raise its z-order to the top; the "
	  "raise may not commit on a private desktop, and input and capture never "
	  "depend on it, so treat it as switching which window the desktop keeps active.",
	  window_state_call, wstate_props),
	T ("close_window",
	  "Ask the window to close (WM_CLOSE); terminates its process if it lingers.",
	  close_window_call, close_props),
	T ("kill", "Terminate a process by pid.", kill_call, kill_props),
	T ("get_output",
	  "Read what a launched app wrote to its stdout/stderr. Every launch captures both "
	  "into per-app ring buffers (64 KiB each, oldest bytes dropped at the cap); the "
	  "output outlives the app by 5 minutes, so a crashed app's last words are still "
	  "readable. Line-first by default: 'line'/'count' address the kept lines (1-based, "
	  "negative counts from the end); mode:'bytes' switches to offset/length/tail paging. "
	  "peek=1 answers with sizes only; clear=1 drops the buffers; clear_after_read=1 "
	  "clears after the text. Every reply carries seq — the entry's clear counter — so a "
	  "poller can tell 'cleared under me' from 'new output'; next_offset is the stable "
	  "anchor for paging (line numbers shift when bytes are evicted, byte offsets never "
	  "do).",
	  get_output_call, output_props),
	T ("grep_output",
	  "Search a launched app's captured stdout/stderr line by line for a "
	  "case-insensitive substring (no regex). Hits carry both their line number and "
	  "their byte offset — feed @line into get_output {line} or @off into its bytes "
	  "mode for the surrounding context. 'line'/'count' limit the scan to a line "
	  "range. For output too large or too chatty to page through. For incremental "
	  "reads: get_output's peek reports per-stream counts for change detection; "
	  "next_offset is the stable anchor (line numbers shift when bytes are evicted).",
	  grep_output_call, grep_props),
	T ("debug",
	  "Drive the gdb attached to an app launched with debug:1 (attach model: the app "
	  "keeps its real pid and every other tool keeps working against it). Actions: "
	  "status, continue (+wait_ms for the next stop), interrupt, step/next/finish "
	  "(source-level stepping; stepi via raw), backtrace, print (C expression), "
	  "breakpoint set/clear/list, threads, memory read, detach (the app runs on, "
	  "un-debugged), kill. raw passes one gdb console command line through (no MI "
	  "command table; wintest assigns the token) — the escape hatch for everything "
	  "outside the core set (registers, watchpoints, set options, disassemble...). "
	  "Replies lead with the events drained since the last call (breakpoint hits, "
	  "signals, gdb's console text) and carry the stop counters.",
	  debug_call, debug_props),
	T ("list_outputs",
	  "List every app whose stdout/stderr wintest has captured this session — pid, "
	  "exe, running state, clear counter (seq) and per-stream line/byte counts — so "
	  "a multi-app session can be surveyed without tracking pids by hand. Feed a pid "
	  "to get_output / grep_output.",
	  list_outputs_call, none_props),
	T ("wait_for_window",
	  "Poll until a window matches pid, title_contains or class (at least one).",
	  wait_for_window_call, wait_props),
	T ("describe_window",
	  "One text block about a window for debugging: identity (hwnd, pid, thread, class, "
	  "title), GWL_STYLE/GWL_EXSTYLE, owner/parent, z-order index, frame/client geometry "
	  "(scaled + real), state flags (visible, minimized, cloaked, zoomed), thread "
	  "responsiveness and the thread's focus chain plus the capture window. With "
	  "texts=1 it also appends the title, the child controls' texts (WM_GETTEXT) and "
	  "a one-level UI Automation tree.",
	  describe_window_call, desc_props),
	T ("hit_test",
	  "Which window an image point lands on, through the same mapping a click uses: the "
	  "child control under the point (hwnd, class, title, control id, client rect) or the "
	  "top-level window itself. Debug value: which control actually took the click.",
	  hit_test_call, point_props),
	T ("get_pixel",
	  "The colour at an image point of the window, read from a real capture: R, G, B and "
	  "#RRGGBB, plus the bmp size and scale. Assert colours without decoding a PNG.",
	  get_pixel_call, point_props),
	T ("send_message",
	  "Send a window message with SendMessageTimeout (SMTO_ABORTIFHUNG) and report the "
	  "app's return value and whether the send timed out. Trust note: the message goes "
	  "straight into the app and a wrong one can crash it — same level as kill. Optional "
	  "text makes lparam a UTF-16 buffer of that string (WM_SETTEXT style).",
	  send_message_call, send_props),
	T ("uia_tree",
	  "UI Automation tree under the window: per element, indent by depth, control type, "
	  "Name, Value when present and supported patterns — a coordinate-free control map, "
	  "including controls WM_GETTEXT cannot see. The pattern list says what uia_action "
	  "can do to each element; bounds=1 adds each element's screen rect, for aiming "
	  "clicks at sub-control parts like a slider thumb.",
	  uia_tree_call, utree_props),
	T ("uia_action",
	  "Apply a UI Automation pattern action to the window's element, or to the first "
	  "descendant with the given Name: invoke, toggle, set_value (ValuePattern, falling "
	  "back to RangeValuePattern for numeric controls), select, expand, collapse, focus. "
	  "Does to the app what a user's click or keypress would, without coordinates. Same "
	  "trust note as send_message: a wrong action can upset the app.",
	  uia_action_call, uact_props),
	T ("capture_start",
	  "Start a capture recording: an initial frame is taken immediately, then frames "
	  "arrive from the time trigger (every_ms) and/or action triggers (before/after "
	  "every action tool call — input, window ops, send_message, uia_action, launch, "
	  "kill). The front window is the target, identical captures become "
	  "duplicate frames (no pixels; capture_frame serves them as a copy of the frame they "
	  "match, noted in the manifest). Starting replaces any frames kept from a "
	  "previous session.",
	  capture_start_call, rec_start_props),
	T ("capture_stop",
	  "Stop the capture recording: takes one final screenshot of the front window "
	  "(through the same duplicate check), then returns the manifest — per frame (time, "
	  "trigger, window, sizes, scale, and duplicate marks) and per action event (tool, "
	  "details, rc, correlated frames) — without the images. The frames are kept; fetch "
	  "each one with capture_frame.",
	  capture_stop_call, none_props),
	T ("capture_frame",
	  "Deliver one frame of the current capture session as a PNG image, with its manifest "
	  "line: from a recording in progress or from the stopped session whose frames are "
	  "kept (until the next capture_start). index is the 1-based frame number from the "
	  "capture_stop manifest; -1 (default) is the last kept frame.",
	  capture_frame_call, frame_props),
	T ("set_screen",
	  "Set the virtual screen that hooked apps see: their GetSystemMetrics, work area and "
	  "display enumeration report this geometry instead of the real machine's. Set it before "
	  "launching (apps inherit it) or mid-session (the running apps are notified with "
	  "WM_DISPLAYCHANGE, like a real resolution change). clear puts every app back on the "
	  "real machine's metrics; get reports the current profile. The user's own screen is "
	  "never touched either way, and an app cannot change it: display-change calls from a "
	  "hooked app are refused.",
	  set_screen_call, screen_props),
	T ("set_clipboard",
	  "Send to or read from a hooked app's virtual clipboard — its own, answered from "
	  "its hook block and never the user's: the clipboard stubs never fall through, so "
	  "nothing an app reads or writes here reaches the machine's clipboard. set stores "
	  "text (UTF-8, as CF_UNICODETEXT by default) or base64 bytes for an explicit "
	  "format, in the target app's block or every hooked app's, and posts "
	  "WM_CLIPBOARDUPDATE at their windows; get reads a block's clipboard back — text "
	  "decoded, other formats base64. One format at a time, last write wins, 64 KiB "
	  "cap; rendering is immediate, so no app is ever asked to render on demand.",
	  set_clipboard_call, clip_props),
	T ("shutdown",
	  "Close every app launched on the agent desktop, destroy the desktop and stop the "
	  "server.",
	  shutdown_call, none_props),
};


//NOTE: the amalgamated mcpc/mcpc/tool.h does not declare this one (the source
//NOTE tree's tool.h does, and the symbol is in the library), so the dispatcher
//NOTE declares it here.
mcpc_errcode_t mcpc_tool_getref_name (const mcpc_tool_t* tool, const char8_t** ret,
				      size_t* ret_len);


// Every tool goes through here. An app can end while the agent is away — a
// crash, an exit of its own, a close for idleness — and MCP has no
// server-initiated message a client is obliged to read, so the news waits and
// goes out at the top of the next response instead.
static void
wintest_tool_dispatch (const mcpc_tool_t* tool, mcpc_ucbr_t* ucbr)
{
	char notes[1024];
	wintest_take_notes (notes, sizeof notes);
	if (notes[0]) textf (ucbr, "%s", notes);
	const char8_t* tname = NULL;
	size_t tnlen = 0;
	char name[64] = { 0 };
	if (mcpc_tool_getref_name (tool, &tname, &tnlen) == MCPC_EC_0 && tname &&
	    tnlen < sizeof name) {
		memcpy (name, tname, tnlen);
		name[tnlen] = '\0';
	}
	for (size_t i = 0; i < WINTEST_COUNTOF (wintest_tooltable); i++) {
		if (strcmp (wintest_tooltable[i].name, name)) continue;
		wintest_tooltable[i].cb (tool, ucbr);
		return;
	}
	errf (ucbr, "internal: no handler for tool \"%s\"", name);
}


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
	mcpc_tool_set_call_cb (t, wintest_tool_dispatch);
	return mcpc_server_add_tool (sv, t) == MCPC_EC_0;
}


int
wintest_tools_register (struct mcpc_server* sv_)
{
	mcpc_server_t* sv = (mcpc_server_t*) sv_;
	wintest_sv = sv;

	mcpc_server_set_instructions (sv,
		"wintest launches Windows applications on a private desktop away from the "
		"user's screen and input devices, and drives them with synthesized input and "
		"off-screen captures. Apps never see the user's cursor, keyboard, clipboard or "
		"real screen, and never appear on it. "
		"With it you can: launch apps and wait for their first window; inspect the "
		"session (window list, geometry, state and styles, the UI control tree, what "
		"lies under a screen point, pixel colors); manipulate windows (move, resize, "
		"minimize, maximize, restore, activate); drive input (pointer move, click, "
		"drag, scroll; text and key-chord typing, including held keys for apps that "
		"poll key state); send window messages directly and invoke UI control "
		"actions; capture a still or record a sequence of frames around the actions; "
		"read a launched app's stdout and stderr, which stay readable for 5 minutes "
		"after it exits; debug a launched app under gdb — breakpoints, stepping, "
		"backtraces and memory reads while the app keeps its real pid and every other "
		"tool keeps working against it; and give hooked apps a virtual clipboard and a "
		"virtual screen — their clipboard writes and display changes stay inside the "
		"session. "
		"Coordinates are in screenshot-pixel space (the space images and reported "
		"rects use); every image comes with a text line giving its size, the "
		"window's real size and the scale factor. "
		"An app untouched for 5 minutes is closed by wintest (and terminated if it "
		"does not go away); whatever happened to the apps since the last call — a "
		"crash, an exit of its own, an idle close — is reported in a leading 'note:' "
		"line of the next response.");

	for (size_t i = 0; i < WINTEST_COUNTOF (wintest_tooltable); i++)
		if (!add_tool (sv, &wintest_tooltable[i])) return -1;
	return 0;
}
