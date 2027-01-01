// wintest debug sessions: gdb (the GNU debugger) attached to the apps wintest
// launches, driven through its machine interface. `launch debug:1` resumes the
// app on its normal schedule, then this file spawns gdb on the agent desktop,
// gdb attaches to the running process and wintest continues it — the app keeps
// its real pid, its launch-job membership, its hook injection and its output
// capture, and the `debug` tool controls it from here.
//
//NOTE: attach, never run-model: gdb running the app itself would change the
//NOTE pid the session knows, move the output-capture pipes behind gdb's stdio
//NOTE handles and make hook injection unreliable (see the plan's decision log).
//NOTE "launch debug:1" is therefore literally the app running normally, with a
//NOTE debugger parked next to it.
//
//NOTE: resume-then-attach, not attach-while-suspended: attaching to a
//NOTE CREATE_SUSPENDED process is broken on this stack (probed 2026-12-31 —
//NOTE the process state comes up garbage and the inferior dies right after
//NOTE -exec-continue), so wintest resumes on its normal schedule and gdb
//NOTE attaches a moment later; the app stops only for the few hundred ms of
//NOTE gdb startup + attach, then is auto-continued.
//
//NOTE: nothing here ever writes to wintest's own stdout or stderr beyond the
//NOTE lifecycle notes (see output.c's rule): the server's stdout *is* the
//NOTE JSON-RPC stream, and its stderr is an undrained pipe a chatty writer
//NOTE could block. gdb's own stderr goes to NUL; its stdout is the MI stream
//NOTE and is parsed here, never forwarded.
//
//NOTE: one reader thread per session (overlapped ReadFile + stop event, the
//NOTE output.c pattern) drains the MI stream into token-correlated response
//NOTE slots and a bounded async event ring; the tool layer (server thread)
//NOTE issues commands with bounded waits and drains the ring. A wedged
//NOTE inferior must never wedge the server: mi-async is on, every wait is
//NOTE bounded, and gdb itself stays responsive.

#include "wintest.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


//
//	config
//

// The event ring's cap: async records (stops, thread/library churn, console
// text) kept per session. At the cap the oldest is dropped and counted, the
// way output.c's rings do.
#ifndef WINTEST_DEBUG_EVENTS
	#define WINTEST_DEBUG_EVENTS	64
#endif

// One event record's text cap. gdb emits `~` console lines and `&` log records
// of arbitrary length; a truncated record still says what happened, and the
// bound is what keeps one fat line from eating the ring.
#define WDEBUG_EVENT_CAP	512

// The reader's read chunk: overlapped ReadFile into this much stack per call.
#define WDEBUG_READ_CHUNK	4096

// The join budget in teardown (output.c's rule): a reader cancelled through
// its stop event ends within one syscall; this only guards against a thread
// that will not, which would otherwise hang the caller.
#define WDEBUG_JOIN_MS		2000

// The bounded waits: how long the attach handshake and a plain command wait
// for gdb before giving up. The inferior being wedged never costs these —
// mi-async keeps gdb answering even with a hung program.
#ifndef WINTEST_DEBUG_ATTACH_MS
	#define WINTEST_DEBUG_ATTACH_MS	8000
#endif
#ifndef WINTEST_DEBUG_CMD_MS
	#define WINTEST_DEBUG_CMD_MS	5000
#endif


//
//	the MI record parser — pure over bytes, so tst/test_debug.c pins it
//	without a gdb anywhere
//

// One MI line's parts. `kind` is the leading record char ('^', '*', '=', '~',
// '@', '&') or 0 when the line has none (console output to tolerate). `token`
// is the parsed token ("", when the line has none). `body` is the rest with
// the kind char and token prefix removed.
struct wdebug_rec {
	char kind;
	char token[16];
	char body[400];
};

// Parse one MI line (no newline) into rec. Token: the digits before the first
// record char (MI allows any token text; wintest sends decimal counters and
// only ever compares strings). Kind: the first of '^*=~@&' after the token;
// when it is not the first char, the chars before it (after the token) are
// console text and go to the body as-is. Returns false when the line is empty.
// Pure.
static bool
wdebug_parse (const char* line, struct wdebug_rec* rec)
{
	memset (rec, 0, sizeof *rec);
	if (!line || !line[0]) return false;
	size_t i = 0;
	while (line[i] >= '0' && line[i] <= '9' && i < sizeof rec->token - 1) {
		rec->token[i] = line[i];
		i++;
	}
	if (line[i] && strchr ("^*=~@&", line[i])) {
		rec->kind = line[i];
		i++;
	}
	size_t o = 0;
	while (line[i] && o < sizeof rec->body - 1)
		rec->body[o++] = line[i++];
	rec->body[o] = '\0';
	return true;
}

// Unescape one MI C-string body (gdb's "..." quoting): \n \t \r \\ \" and \xNN
// byte escapes; any other char after a backslash is taken literally, and a
// lone \x is the literal 'x'. Writes at most cap-1 chars plus the NUL and
// returns the chars written. Pure.
static size_t
wdebug_unescape (const char* s, char* out, size_t cap)
{
	if (!out || !cap) return 0;
	size_t o = 0;
	for (size_t i = 0; s[i] && o + 1 < cap; i++) {
		if (s[i] != '\\') {
			out[o++] = s[i];
			continue;
		}
		i++;
		char c = s[i];
		if (c == '\0') break;			//NOTE: trailing backslash
		switch (c) {
			case 'n': out[o++] = '\n'; break;
			case 't': out[o++] = '\t'; break;
			case 'r': out[o++] = '\r'; break;
			case 'x': {
				int v = 0;
				int digits = 0;
				for (int k = 0; k < 2; k++) {
					char h = s[i + 1 + (size_t) k];
					int d;
					if (h >= '0' && h <= '9') d = h - '0';
					else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
					else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
					else break;
					v = v * 16 + d;
					digits++;
				}
				if (!digits) {
					out[o++] = 'x';	//NOTE: a lone \x is literal
					break;
				}
				if (o + 1 < cap) out[o++] = (char) v;
				i += (size_t) digits;
				break;
			}
			default: out[o++] = c; break;	//NOTE: \\ and \" land here
		}
	}
	out[o] = '\0';
	return o;
}

// Pull the value of key="..." out of a record body (MI's key="value" tuples),
// unescaping as it goes. *dst must hold cap bytes. Returns the chars written
// or (size_t) -1 when the key is not in the body. Pure.
static ssize_t
wdebug_field (const char* body, const char* key, char* dst, size_t cap)
{
	size_t klen = strlen (key);
	const char* p = body;
	while ((p = strstr (p, key)) != NULL) {
		//NOTE: the key must stand alone: not glued to a longer word on
		//NOTE either side (a "line" lookup must not match "online=").
		bool left_ok = (p == body)
			       || (!isalnum ((unsigned char) p[-1]) && p[-1] != '_');
		const char* after = p + klen;
		bool right_ok = *after == '=';
		if (left_ok && right_ok) {
			const char* q = strchr (after, '"');
			if (!q) return -1;
			q++;
			const char* e = q;
			while (*e && *e != '"')
				e += (*e == '\\' && e[1]) ? 2 : 1;
			size_t len = (size_t) (e - q);
			//NOTE: bounded by cap - 1 through the unescape; the slice
			//NOTE is copied into a stack buffer first so escapes do not
			//NOTE run past the record.
			char tmp[400];
			if (len >= sizeof tmp) len = sizeof tmp - 1;
			memcpy (tmp, q, len);
			tmp[len] = '\0';
			return (ssize_t) wdebug_unescape (tmp, dst, cap);
		}
		p += klen;
	}
	return -1;
}


//
//	the event ring — bounded, drop-oldest with a dropped counter
//

struct wdebug_event {
	char kind;			// the record's kind char, or 0 for a synthetic note
	char text[WDEBUG_EVENT_CAP];
};

struct wdebug_ring {
	struct wdebug_event ev[WINTEST_DEBUG_EVENTS];
	size_t n;			// events held
	size_t head;			// write cursor, one past the newest slot used
	uint64_t dropped;		// events dropped at the head since forever
	uint64_t dropped_seq;		// dropped events since the last drain
};

// Push one event; at the cap the oldest goes and the counters move. The text
// is truncated to WDEBUG_EVENT_CAP - 1. Pure.
static void
wdebug_ring_push (struct wdebug_ring* r, char kind, const char* text)
{
	if (r->n >= WINTEST_DEBUG_EVENTS) {
		//NOTE: drop-oldest: free the slot at the head cursor's back, which
		//NOTE is the oldest kept event.
		size_t oldest = (r->head + WINTEST_DEBUG_EVENTS - r->n) % WINTEST_DEBUG_EVENTS;
		r->dropped++;
		r->dropped_seq++;
		r->ev[oldest].kind = 0;
		r->n--;
	}
	size_t idx = r->head;
	struct wdebug_event* e = &r->ev[idx];
	e->kind = kind;
	size_t i = 0;
	for (; text[i] && i < WDEBUG_EVENT_CAP - 1; i++)
		e->text[i] = text[i];
	e->text[i] = '\0';
	r->n++;
	r->head = (r->head + 1) % WINTEST_DEBUG_EVENTS;
}

//NOTE: the ring holds events in insertion order read through (head - n ..
//NOTE head) mod cap; wdebug_ring_at is that read, wdebug_ring_drain the
//NOTE consume-everything the replies do (they also reset dropped_seq).

// The event at logical index 0 (oldest kept) .. n - 1, read through the
// wrap-around. NULL out of range. Pure.
static const struct wdebug_event*
wdebug_ring_at (const struct wdebug_ring* r, size_t i)
{
	if (!r || i >= r->n) return NULL;
	size_t idx = (r->head + WINTEST_DEBUG_EVENTS - r->n + i) % WINTEST_DEBUG_EVENTS;
	return &r->ev[idx];
}

// Copy every held event out as one "<kind> <text>" line per event into buf
// (the replies' drain); returns the bytes written, truncated at cap. The ring
// is cleared — a drain reports what has not been reported. Pure over the ring.
static size_t
wdebug_ring_drain (struct wdebug_ring* r, char* buf, size_t cap)
{
	size_t o = 0;
	for (size_t i = 0; i < r->n; i++) {
		const struct wdebug_event* e = wdebug_ring_at (r, i);
		if (!e) break;
		int k = snprintf (buf + o, cap - o, "%c %s",
				   e->kind ? e->kind : '?', e->text);
		if (k < 0 || (size_t) k >= cap - o) break;
		o += (size_t) k;
		if (o + 1 < cap) buf[o++] = '\n';
		else break;
	}
	r->n = 0;
	r->head = 0;
	r->dropped_seq = 0;
	return o;
}


//
//	the session table
//

// The session's lifecycle state (see the struct's note below).
enum wintest_debug_state {
	WD_ATTACHING,			// gdb spawned, attach handshake in flight
	WD_RUNNING,			// the inferior runs (we continued it)
	WD_STOPPED,			// gdb reports a trap (breakpoint, signal, step)
	WD_EXITED,			// the inferior exited: terminal, kept for status
	WD_FAILED			// the session could not start: terminal, kept
};

struct wintest_debug {
	DWORD pid;			// the app's real pid (the key the tool names)
	DWORD gdb_pid;			// the gdb process behind this session
	HANDLE hproc;			// gdb's process handle (SYNCHRONIZE | TERMINATE)
	HANDLE wr;			// the command pipe's write end (gdb's stdin)
	HANDLE rd;			// the MI pipe's read end (gdb's stdout)
	HANDLE thr;			// the reader thread
	HANDLE stop;			// manual-reset event: teardown signals it
	OVERLAPPED ov;			// the pending read's overlapped (ov.hEvent its event)
	HANDLE gjob;			// a handle of the app's launch job (ours to close)
	enum wintest_debug_state state;
	char fail[256];			// why FAILED ("" otherwise)
	uint64_t stop_total;		// *stopped records seen since the session started
	uint64_t stop_seen;		// stops since the last drain (the replies reset it)
	uint64_t token_next;		// the next command token to assign
	struct wdebug_ring ring;
	//NOTE: the pending command: one in flight at a time per session (the tool
	//NOTE layer serialises calls, and a second caller gets the session lock's
	//NOTE queue, not a second gdb). The reader fills text and signals ev when
	//NOTE the response record with the token lands.
	char pending_token[16];
	char pending_text[16384];
	size_t pending_len;
	bool pending_done;
	//NOTE: the console text the command in flight produced: gdb answers a
	//NOTE console command (bt, print, info threads, x/...) with '~' records
	//NOTE that arrive BEFORE its tokenised '^done'. The reader appends them
	//NOTE here while a command is pending; wdebug_cmd hands them to the
	//NOTE caller as the command's output. Capped, with a truncation note.
	char pending_out[8192];
	size_t pending_out_len;
	bool pending_out_trunc;
	HANDLE pending_ev;
};

static struct wintest_debug wdebug[WINTEST_MAX_DEBUG];

//NOTE: one critical section of its own, not the session's (wsession_cs in
//NOTE desktop.c): this table has its own lifetime and its readers must never
//NOTE queue behind a tool holding the session lock across a slow Win32 call.
//NOTE Held only for bounded memcpys and table edits — never across a wait:
//NOTE the reader thread blocks on its overlapped read outside it.
static CRITICAL_SECTION wdebug_cs;
static bool wdebug_cs_ready;

static void
wdebug_lock (void)
{
	if (!wdebug_cs_ready) {
		InitializeCriticalSection (&wdebug_cs);
		wdebug_cs_ready = true;
	}
	EnterCriticalSection (&wdebug_cs);
}

static void
wdebug_unlock (void)
{
	LeaveCriticalSection (&wdebug_cs);
}


//
//	gdb discovery
//

// The gdb override main.c's --gdb= stores (static, NULL when not given). The
// setter lives with the public API below the test seam; the tests reach the
// variable directly.
static const char* wdebug_gdb_override;

// Does this UTF-8 path name a file that is there? The resolution's existence
// check: GetFileAttributesW through the W API, like everything else here. A
// path too long to convert counts as not there — nothing to debug with.
static bool
wdebug_path_exists (const char* utf8)
{
	wchar_t wbuf[32768];
	int n = MultiByteToWideChar (CP_UTF8, 0, utf8, -1, wbuf,
				     (int) (sizeof wbuf / sizeof *wbuf));
	if (n <= 0 || (size_t) n >= sizeof wbuf / sizeof *wbuf) return false;
	return GetFileAttributesW (wbuf) != INVALID_FILE_ATTRIBUTES;
}

// The WINTEST_GDB_PATH value as UTF-8, or false when unset or empty: the env
// source of the resolution, existence-checked like the --gdb= override. Read
// through the W API and converted here, so the notes can quote it as-is.
static bool
wdebug_env_gdb (char* out, size_t cap)
{
	const wchar_t* w = _wgetenv (L"WINTEST_GDB_PATH");
	if (!w || !*w) return false;
	int n = WideCharToMultiByte (CP_UTF8, 0, w, -1, out, (int) cap, NULL, NULL);
	if (n <= 0 || (size_t) n >= cap) return false;
	return true;
}

// Resolve the gdb path: the --gdb= override, then WINTEST_GDB_PATH, then
// PATH's gdb.exe — every candidate existence-checked, first hit wins, and a
// candidate that names no file falls through to the next like any other miss
// (the launch's notes name every configured source that missed, so they fire
// only when all of them miss; an override "used as given" without a check
// would make those notes dead code). The CLI override beats the env var: a
// --gdb= hit returns before the env is read, so a bogus WINTEST_GDB_PATH
// behind a working --gdb= is never even noticed. Returns true when found,
// with the path in out (a caller-owned buffer; MAX_PATH is not enough for
// long installs, so 32768 at the call site). cli_miss (when not NULL) reports
// a --gdb= that was given and named no file; env_miss (when not NULL) receives
// the WINTEST_GDB_PATH value that was set and named no file, for the note.
// Pure resolution: no process touched, no environment written.
static bool
wdebug_find (char* out, size_t cap, bool* cli_miss, char* env_miss, size_t env_cap)
{
	if (cli_miss) *cli_miss = false;
	if (env_miss && env_cap) env_miss[0] = '\0';
	if (wdebug_gdb_override && *wdebug_gdb_override) {
		if (strlen (wdebug_gdb_override) >= cap) return false;
		if (wdebug_path_exists (wdebug_gdb_override)) {
			snprintf (out, cap, "%s", wdebug_gdb_override);
			return true;
		}
		if (cli_miss) *cli_miss = true;
		//NOTE: the miss falls through — a gdb that is there is a gdb,
		//NOTE however it was found.
	}
	char env[32768];
	if (wdebug_env_gdb (env, sizeof env)) {
		if (strlen (env) >= cap) return false;
		if (wdebug_path_exists (env)) {
			snprintf (out, cap, "%s", env);
			return true;
		}
		if (env_miss && env_cap) {
			size_t len = strlen (env);
			if (len >= env_cap) len = env_cap - 1;
			memcpy (env_miss, env, len);
			env_miss[len] = '\0';
		}
		//NOTE: the env miss falls through too.
	}
	wchar_t wpath[32768];
	if (SearchPathW (NULL, L"gdb.exe", L".exe", (DWORD) (sizeof wpath / sizeof *wpath),
			 wpath, NULL)) {
		int n = WideCharToMultiByte (CP_UTF8, 0, wpath, -1, out, (int) cap - 1,
					     NULL, NULL);
		if (n > 0 && (size_t) n < cap) return true;
	}
	return false;
}


//
//	the reader thread — output.c's pattern over gdb's MI stdout
//

static void wdebug_dispatch (struct wintest_debug*, const char* line);

static DWORD WINAPI
wdebug_reader (LPVOID arg)
{
	struct wintest_debug* d = (struct wintest_debug*) arg;
	//NOTE: per-thread, not static: sessions' readers run at once and a shared
	//NOTE chunk/line buffer would have them overwrite each other's bytes.
	uint8_t chunk[WDEBUG_READ_CHUNK];
	char line[448];		//NOTE: WDEBUG_EVENT_CAP + the record's own bound:
				//NOTE every record is truncated into its body by the
				//NOTE parser, so a longer line still parses its head.
	size_t linelen = 0;
	for (;;) {
		if (d->stop && WaitForSingleObject (d->stop, 0) == WAIT_OBJECT_0) break;
		DWORD got = 0;
		BOOL pending = ReadFile (d->rd, chunk, sizeof chunk, &got, &d->ov);
		if (!pending) {
			DWORD err = GetLastError ();
			if (err != ERROR_IO_PENDING) {
				//NOTE: the pipe ended (gdb died or exited): the
				//NOTE session is terminal either way.
				wdebug_lock ();
				if (d->state != WD_EXITED && d->state != WD_FAILED) {
					d->state = WD_FAILED;
					snprintf (d->fail, sizeof d->fail,
						  "gdb's MI stream ended (err %lu)",
						  (unsigned long) err);
				}
				wdebug_unlock ();
				break;
			}
			//NOTE: measured 2026-12-31 — only a PENDING read may wait on
			//NOTE the completion event. A read that completes synchronously
			//NOTE (data already in the pipe — gdb's startup records land
			//NOTE here every time) does NOT set the auto-reset event, so
			//NOTE waiting on it wedged the reader forever: the session saw
			//NOTE exactly the first 29 bytes (=thread-group-added) and then
			//NOTE silence, however many records gdb wrote after that.
			HANDLE hs[2] = { d->ov.hEvent, d->stop };
			DWORD w = WaitForMultipleObjects (2, hs, FALSE, INFINITE);
			if (w == WAIT_OBJECT_0 + 1) {	//NOTE: the stop event
				CancelIoEx (d->rd, &d->ov);
				DWORD dummy = 0;
				GetOverlappedResult (d->rd, &d->ov, &dummy, TRUE);
				break;
			}
			if (!GetOverlappedResult (d->rd, &d->ov, &got, FALSE)) break;
		}
		//NOTE: got is valid here either way: synchronously from the ReadFile
		//NOTE above, or from GetOverlappedResult after the wait.
		if (!got) continue;		//NOTE: a zero-byte completion: keep reading
		//NOTE: split into lines; a partial line at the chunk's end stays in
		//NOTE linelen for the next chunk (MI records are lines).
		//NOTE: measured 2026-12-31 — the terminator must NOT be appended: an
		//NOTE earlier shape flushed on '\n' then fell through and stored the
		//NOTE '\n' itself, so every record after the first began with a stray
		//NOTE newline, failed the kind scan (kind 0), and dispatch dropped it.
		//NOTE The session then saw exactly one record (=thread-group-added) and
		//NOTE nothing else: no *stopped, no ^done, stuck in "attaching" forever.
		for (DWORD i = 0; i < got; i++) {
			char c = (char) chunk[i];
			if (c == '\r') continue;		//NOTE: the CR of a CRLF: ignore
			if (c == '\n') {			//NOTE: end of line: flush, do not append
				line[linelen] = '\0';
				if (linelen) wdebug_dispatch (d, line);
				linelen = 0;
				continue;
			}
			if (linelen >= sizeof line - 1) {
				//NOTE: an over-long record: dispatch the head held so far
				//NOTE and start the next line from c (the tail is kept,
				//NOTE not dropped — the parser truncates the body anyway).
				line[linelen] = '\0';
				if (linelen) wdebug_dispatch (d, line);
				linelen = 0;
			}
			line[linelen++] = c;
		}
	}
	return 0;
}


//
//	record dispatch — the reader's classifier
//

// Format one `*stopped` record's body into a line the event ring holds: the
// reason first, then where (the frame tuple's func/file/line when present).
// Pure over the body, so the tests pin it against captured fixtures.
static void
wdebug_fmt_stop (const char* body, char* out, size_t cap)
{
	char reason[64] = { 0 };
	wdebug_field (body, "reason", reason, sizeof reason);
	char func[128] = { 0 };
	char file[160] = { 0 };
	char line[24] = { 0 };
	bool has_func = wdebug_field (body, "func", func, sizeof func) >= 0 && func[0];
	//NOTE: an empty file= (gdb prints it for frames without a source file)
	//NOTE suppresses the "(file:line)" part rather than printing " ()".
	bool has_file = wdebug_field (body, "file", file, sizeof file) >= 0 && file[0];
	wdebug_field (body, "line", line, sizeof line);
	if (!strcmp (reason, "exited") || !strcmp (reason, "exited-normally")
	    || !strcmp (reason, "exited-signalled")) {
		snprintf (out, cap, "the inferior exited");
		return;
	}
	const char* what = "stopped";
	if (!strcmp (reason, "breakpoint-hit")) what = "breakpoint hit";
	else if (!strcmp (reason, "end-stepping-range")) what = "step finished";
	else if (!strcmp (reason, "signal-received")) {
		char sig[32] = { 0 };
		wdebug_field (body, "signal-name", sig, sizeof sig);
		snprintf (out, cap, "signal %s%s%s", sig[0] ? sig : "?",
			  has_func ? " at " : "", has_func ? func : "");
		if (has_file) {
			size_t n = strlen (out);
			if (n + 1 < cap) out[n++] = ' ';
			if (n + strlen (file) + 1 < cap)
				snprintf (out + n, cap - n, "(%s%s%s)", file,
					  line[0] ? ":" : "", line);
		}
		return;
	} else if (reason[0]) what = reason;
	if (has_func)
		snprintf (out, cap, "%s at %s", what, func);
	else
		snprintf (out, cap, "%s", what);
	if (has_file) {
		size_t n = strlen (out);
		if (n + 1 < cap) out[n++] = ' ';
		if (n + 1 < cap)
			snprintf (out + n, cap - n, "(%s%s%s)", file,
				  line[0] ? ":" : "", line);
	}
}

// True when an `=` record is startup churn the notes should not carry: the
// library/thread bookkeeping gdb emits in a storm on attach. Pure.
static bool
wdebug_is_noise (const char* body)
{
	static const char* const noise[] = {
		"library-loaded,", "dll-symbols-loaded,", "obj-files-loaded,",
		"thread-created,", "thread-exited,", "thread-group-added,",
		"thread-group-exited,", "breakpoint-modified,",
	};
	for (size_t i = 0; i < WINTEST_COUNTOF (noise); i++)
		if (!strncmp (body, noise[i], strlen (noise[i]))) return true;
	return false;
}

// One record from the stream: feed the pending command's slot when its token
// matches, else classify it as an async record (state moves, event ring).
// Runs on the reader thread; the lock is held only for bounded copies.
static void
wdebug_dispatch (struct wintest_debug* d, const char* line)
{
	struct wdebug_rec rec;
	if (!wdebug_parse (line, &rec)) return;
	wdebug_lock ();
	//NOTE: a response to the command in flight: hand it over, done. Only the
	//NOTE '^' result records answer a command; the stream records ('~','@','&')
	//NOTE that may carry the same token are the command's output, handled below.
	if (rec.kind == '^' && rec.token[0] && !d->pending_done
	    && !strcmp (rec.token, d->pending_token)) {
		d->pending_len = strlen (rec.body);
		if (d->pending_len >= sizeof d->pending_text)
			d->pending_len = sizeof d->pending_text - 1;
		memcpy (d->pending_text, rec.body, d->pending_len);
		d->pending_text[d->pending_len] = '\0';
		d->pending_done = true;
		wdebug_unlock ();
		SetEvent (d->pending_ev);
		return;
	}
	//NOTE: startup results (-ex commands at spawn) carry no token of ours.
	if (rec.kind == '^' && !rec.token[0]) {
		wdebug_unlock ();
		return;
	}
	if (rec.kind == '*') {
		if (!strncmp (rec.body, "stopped", 7)) {
			char fmt[256];
			wdebug_fmt_stop (rec.body + 7, fmt, sizeof fmt);
			bool exited = !strncmp (rec.body + 7, ",reason=\"exited", 15)
				      || !strcmp (rec.body + 7, ",reason=\"exited-normally\"")
				      || !strcmp (rec.body + 7, ",reason=\"exited-signalled\"");
			d->stop_total++;
			d->stop_seen++;
			d->state = exited ? WD_EXITED : WD_STOPPED;
			wdebug_ring_push (&d->ring, '*', fmt);
			//NOTE: the inferior is gone: gdb is of no use now and may
			//NOTE linger; terminate it (bounded syscall, no wait) and
			//NOTE let its pipe close end the reader.
			if (exited && d->hproc) {
				TerminateProcess (d->hproc, 0);
				if (d->state != WD_FAILED) d->state = WD_EXITED;
			}
			wdebug_unlock ();
			return;
		}
		if (!strncmp (rec.body, "running", 7)) {
			bool was_stopped = d->state == WD_STOPPED;
			if (d->state != WD_EXITED && d->state != WD_FAILED)
				d->state = WD_RUNNING;
			if (was_stopped) wdebug_ring_push (&d->ring, '*', "resumed");
			wdebug_unlock ();
			return;
		}
		if (!strncmp (rec.body, "exited", 6)) {
			d->state = WD_EXITED;
			if (d->hproc) TerminateProcess (d->hproc, 0);
			wdebug_ring_push (&d->ring, '*', "the inferior exited");
			wdebug_unlock ();
			return;
		}
	}
	if (rec.kind == '=' && wdebug_is_noise (rec.body)) {
		wdebug_unlock ();
		return;
	}
	//NOTE: a '~' console record that belongs to the command in flight is that
	//NOTE command's output, not an async event: it rides pending_out (the caller
	//NOTE gets it as the command's text). With no command pending it is async
	//NOTE console output and rides the event ring as before. The record carries
	//NOTE no token on this gdb; a tokenised '~' (other builds) matches too.
	if (rec.kind == '~' && d->pending_token[0] && !d->pending_done
	    && (!rec.token[0] || !strcmp (rec.token, d->pending_token))) {
		char text[WDEBUG_EVENT_CAP];
		wdebug_unescape (rec.body, text, sizeof text);
		//NOTE: gdb quotes the console string (~"text"); drop the surrounding
		//NOTE quotes so the accumulator holds the console text itself, not
		//NOTE the MI quoting. The edge quotes are the delimiters; any interior
		//NOTE \" arrived unescaped above and stays.
		size_t tlen = strlen (text);
		if (tlen >= 2 && text[0] == '"' && text[tlen - 1] == '"') {
			memmove (text, text + 1, tlen - 2);
			text[tlen - 2] = '\0';
		}
		size_t clean = strlen (text);
		if (d->pending_out_len + clean + 1 < sizeof d->pending_out) {
			memcpy (d->pending_out + d->pending_out_len, text, clean);
			d->pending_out_len += clean;
			d->pending_out[d->pending_out_len] = '\0';
		} else {
			d->pending_out_trunc = true;	//NOTE: the tail is lost
		}
		wdebug_unlock ();
		return;
	}
	if (rec.kind) {
		char text[WDEBUG_EVENT_CAP];
		if (rec.kind == '~' || rec.kind == '@' || rec.kind == '&')
			wdebug_unescape (rec.body, text, sizeof text);
		else
			snprintf (text, sizeof text, "%s", rec.body);
		wdebug_ring_push (&d->ring, rec.kind, text);
	}
	wdebug_unlock ();
}


//
//	the command path — one command in flight per session, bounded waits
//

// Send one command (console-style or MI) and wait for its response record.
// Returns 0 with the record's body in out (NUL-terminated), or negative:
// -1 no such session, -2 the write failed, -3 the response did not arrive
// within timeout_ms (a late one lands in the event ring, never in the next
// command's slot: tokens are unique per session). When text/textcap are given,
// the console text the command produced (its '~' records) is copied there too —
// that is where bt, print, info threads, x/... answers live, not in the '^' body.
static int
wdebug_cmd (struct wintest_debug* d, const char* cmd, char* out, size_t cap,
	    int timeout_ms, char* text, size_t textcap)
{
	if (!d || !d->pid) return -1;
	if (out && cap) out[0] = '\0';
	if (text && textcap) text[0] = '\0';
	//NOTE: arm the pending slot under the lock, write and wait outside it:
	//NOTE a WriteFile to a full pipe and the response wait must never hold
	//NOTE the lock (the reader needs it to deliver).
	wdebug_lock ();
	if (d->pending_done) {
		//NOTE: a previous command timed out and its late response landed;
		//NOTE it is already in the event ring's way, so just clear the flag.
		d->pending_done = false;
		d->pending_len = 0;
	}
	if (d->pending_token[0]) {
		wdebug_unlock ();
		return -2;	//NOTE: one at a time; the caller serialises anyway
	}
	snprintf (d->pending_token, sizeof d->pending_token, "%llu",
		  (unsigned long long) (++d->token_next));
	//NOTE: a fresh command starts with an empty output accumulator.
	d->pending_out_len = 0;
	d->pending_out[0] = '\0';
	d->pending_out_trunc = false;
	char line[16512];
	//NOTE: the trailing blank line was a flush kick — removed again: the
	//NOTE live-flush probe of 2026-12-31 showed gdb's MI output arrives live
	//NOTE through a pipe with or without it (979 bytes at t=1 s), so there is
	//NOTE no buffering stall to kick.
	int n = snprintf (line, sizeof line, "%s %s\n", d->pending_token, cmd);
	if (n <= 0 || (size_t) n >= sizeof line) {
		d->pending_token[0] = '\0';
		wdebug_unlock ();
		return -2;
	}
	HANDLE wr = d->wr;
	wdebug_unlock ();
	DWORD wrote = 0;
	if (!WriteFile (wr, line, (DWORD) n, &wrote, NULL) || wrote != (DWORD) n) {
		wdebug_lock ();
		d->pending_token[0] = '\0';
		wdebug_unlock ();
		return -2;
	}
	if (WaitForSingleObject (d->pending_ev, (DWORD) timeout_ms) != WAIT_OBJECT_0) {
		//NOTE: timed out: disarm the slot. A late response arrives with
		//NOTE this token and no pending matches it, so the reader rings it
		//NOTE as an event rather than confusing the next command.
		wdebug_lock ();
		d->pending_token[0] = '\0';
		wdebug_unlock ();
		return -3;
	}
	wdebug_lock ();
	d->pending_token[0] = '\0';
	if (out && cap) {
		size_t len = d->pending_len < cap - 1 ? d->pending_len : cap - 1;
		memcpy (out, d->pending_text, len);
		out[len] = '\0';
	}
	d->pending_len = 0;
	//NOTE: the console text the command produced rides out too (bt, print,
	//NOTE info threads, x/... answers live here, not in the '^' body).
	if (text && textcap) {
		static const char note[] = "\n(output truncated)";
		size_t len = d->pending_out_len;
		if (d->pending_out_trunc) {
			size_t nlen = sizeof note - 1;
			if (len > textcap - 1 - nlen) len = textcap - 1 - nlen;
			memcpy (text, d->pending_out, len);
			memcpy (text + len, note, nlen);
			text[len + nlen] = '\0';
		} else {
			if (len > textcap - 1) len = textcap - 1;
			memcpy (text, d->pending_out, len);
			text[len] = '\0';
		}
	}
	d->pending_out_len = 0;
	d->pending_out_trunc = false;
	wdebug_unlock ();
	return 0;
}


//
//	the session table API
//

//NOTE: the public table API is one definition per build: the test binary links
// obj/src/debug.o *and* includes this file for the pure functions, so under
// WDEBUG_TEST_INTERNALS (defined by tst/test_debug.c only) everything below
// the banner — the table's entry points — is left out and the linked object
// stays the single source of those symbols.
#ifndef WDEBUG_TEST_INTERNALS

void
wintest_debug_set_gdb (const char* path)
{
	wdebug_gdb_override = path;
}

bool
wintest_debug_probe_gdb (char* out, size_t cap)
{
	return wdebug_find (out, cap, NULL, NULL, 0);
}

// The entry for pid, or NULL. The caller holds the lock. Slots are never
// moved (a freed entry is pid == 0), so a pointer stays valid for as long as
// its entry does — the command path relies on that while it waits outside
// the lock.
static struct wintest_debug*
wdebug_find_locked (DWORD pid)
{
	for (size_t i = 0; i < WINTEST_MAX_DEBUG; i++)
		if (wdebug[i].pid == pid) return &wdebug[i];
	return NULL;
}

// Tear one entry down completely: stop the reader, terminate gdb, close every
// handle and free the slot. The caller has already decided the session is
// over (detach, kill, failed attach, cleanup); the entry is left zeroed and
// its slot reusable. Bounded joins only (output.c's rule: a thread that will
// not end takes its own handle with it rather than hanging the caller).
static void
wdebug_free_entry (struct wintest_debug* d)
{
	if (!d || !d->pid) return;
	if (d->stop) {
		SetEvent (d->stop);
		if (d->rd) CancelIoEx (d->rd, &d->ov);
	}
	if (d->thr) {
		WaitForSingleObject (d->thr, WDEBUG_JOIN_MS);
		CloseHandle (d->thr);
		d->thr = NULL;
	}
	if (d->hproc) {
		//NOTE: deterministic, not just job-kill: the plan's teardown rule
		//NOTE is that no gdb.exe outlives its session, however it ended.
		TerminateProcess (d->hproc, 0);
		CloseHandle (d->hproc);
		d->hproc = NULL;
	}
	if (d->rd) { CloseHandle (d->rd); d->rd = NULL; }
	if (d->wr) { CloseHandle (d->wr); d->wr = NULL; }
	if (d->stop) { CloseHandle (d->stop); d->stop = NULL; }
	if (d->pending_ev) { CloseHandle (d->pending_ev); d->pending_ev = NULL; }
	if (d->ov.hEvent) { CloseHandle (d->ov.hEvent); d->ov.hEvent = NULL; }
	if (d->gjob) { CloseHandle (d->gjob); d->gjob = NULL; }
	memset (d, 0, sizeof *d);
}

// The entry's slot under pressure: a terminal one first (its session is over
// and only status is left to read), else the oldest live one. The caller
// holds the lock. Returns the freed entry or NULL when the table is empty.
static struct wintest_debug*
wdebug_evict_locked (void)
{
	struct wintest_debug* victim = NULL;
	for (size_t i = 0; i < WINTEST_MAX_DEBUG; i++) {
		if (!wdebug[i].pid) continue;
		if (wdebug[i].state == WD_EXITED || wdebug[i].state == WD_FAILED) {
			victim = &wdebug[i];
			break;
		}
		if (!victim) victim = &wdebug[i];
	}
	if (!victim) return NULL;
	fprintf (stderr, "wintest: debug table full (%d); dropping the session for "
		 "pid=%lu\n", (int) WINTEST_MAX_DEBUG, (unsigned long) victim->pid);
	wdebug_free_entry (victim);
	return victim;
}

// The state's name for replies and status.
static const char*
wdebug_state_name (enum wintest_debug_state st)
{
	switch (st) {
		case WD_ATTACHING: return "attaching";
		case WD_RUNNING:   return "running";
		case WD_STOPPED:   return "stopped";
		case WD_EXITED:    return "exited";
		case WD_FAILED:    return "failed";
	}
	return "?";
}


// Resolve pid to its session (exact match on the launch's root pid). The
// tool layer resolves any pid of the app through desktop.c's tree mapping
// first (the same shape as wintest_output_root_for) and asks wintest_debug_has
// about the root; the pointer never leaves this file (the struct is private).
static struct wintest_debug*
wdebug_for (DWORD pid)
{
	wdebug_lock ();
	struct wintest_debug* d = wdebug_find_locked (pid);
	wdebug_unlock ();
	return d;
}

bool
wintest_debug_has (DWORD pid)
{
	return wdebug_for (pid) != NULL;
}


// Start a debug session: spawn gdb on the agent desktop, attach it to pid
// (the app is already running — resume-then-attach, see the file header) and
// continue it. `job`, when not NULL, is the launch's job object: gdb joins it
// (a duplicated handle we own and close at teardown) so the server's death
// takes gdb with it (KILL_ON_JOB_CLOSE). Called from the launch job on the
// agent thread, after the app's ResumeThread.
// Returns 0 when the session is attached and the app runs, -1 when gdb could
// not be found anywhere (the app runs un-debugged and the launch reply says
// so), -2 when the attach failed (the app keeps running un-debugged; the
// entry stays FAILED for status).
// note/notecap (when not NULL) receive the launch reply's one-line debug note
// for the two ways a --gdb= override can be wrong: when it names no file and
// a gdb that is there was used instead ("--gdb=X not found — using Y instead"
// — the agent expecting a particular version learns it did not get the one it
// asked for), and when it names no file and no gdb is there at all (the reply
// then says the server's --gdb configuration is wrong). Empty otherwise.
static void wintest_debug_set_fail (struct wintest_debug* d, const char* fmt, ...);

int
wintest_debug_start (DWORD pid, HANDLE job, char* note, size_t notecap)
{
	if (!pid) return -2;
	const char* ov = wdebug_gdb_override;
	bool cli_miss = false;
	char env_miss[512];
	env_miss[0] = '\0';
	char gdb[32768];
	bool found = wdebug_find (gdb, sizeof gdb, &cli_miss, env_miss, sizeof env_miss);
	//NOTE: the configured sources that missed, as the notes name them: with
	//NOTE their paths for the head, their names alone for the tail. A hit at
	//NOTE any source stops the walk, so both stay empty on a clean resolve.
	bool env_given_missed = env_miss[0] != '\0';
	bool both = cli_miss && env_given_missed;
	char miss[512], srcs[64];
	if (both) {
		snprintf (miss, sizeof miss, "--gdb=%s and WINTEST_GDB_PATH=%s", ov, env_miss);
		snprintf (srcs, sizeof srcs, "--gdb and WINTEST_GDB_PATH");
	} else if (cli_miss) {
		snprintf (miss, sizeof miss, "--gdb=%s", ov);
		snprintf (srcs, sizeof srcs, "--gdb");
	} else if (env_given_missed) {
		snprintf (miss, sizeof miss, "WINTEST_GDB_PATH=%s", env_miss);
		snprintf (srcs, sizeof srcs, "WINTEST_GDB_PATH");
	} else {
		miss[0] = '\0';
		srcs[0] = '\0';
	}
	if (!found) {
		//NOTE: the old pre-probe's log line, kept here so operators still
		//NOTE see it: the launch goes on either way (the reply carries the
		//NOTE news to the agent).
		fprintf (stderr, "wintest: debug: launch asked for gdb but none was found "
			 "(--gdb=, WINTEST_GDB_PATH, or PATH); the app runs un-debugged\n");
		if (note && notecap && miss[0])
			snprintf (note, notecap,
				  "the %s configured for this server %s not found, and "
				  "there is no gdb.exe on PATH either — the app runs "
				  "un-debugged; the server's %s %s wrong",
				  miss, both ? "were" : "was", srcs,
				  both ? "configurations are" : "configuration is");
		return -1;
	}
	//NOTE: a configured source that named no file: the session runs on a gdb
	//NOTE that is there instead — say so, with the path, so an agent expecting
	//NOTE a particular version learns it did not get the one it asked for.
	if (note && notecap && miss[0])
		snprintf (note, notecap, "%s not found — using %s instead", miss, gdb);

	//NOTE: two pipes, because the directions are separate: gdb's stdin is our
	//NOTE command channel (we hold its write end), its stdout the MI record
	//NOTE stream (we hold its read end); its stderr goes to NUL (gdb's
	//NOTE diagnostics are ours to parse from the MI stream, and an undrained
	//NOTE stderr pipe could block it — output.c's rule). The child ends are
	//NOTE inheritable for gdb only; the ends we do not hold are closed right
	//NOTE after CreateProcess, so no grandchild keeps a pipe alive.
	HANDLE cmd_rd = INVALID_HANDLE_VALUE, cmd_wr = INVALID_HANDLE_VALUE;
	HANDLE mi_rd = INVALID_HANDLE_VALUE, mi_wr = INVALID_HANDLE_VALUE;
	if (!CreatePipe (&cmd_rd, &cmd_wr, NULL, 0)
	    || !CreatePipe (&mi_rd, &mi_wr, NULL, 0)) {
		if (cmd_rd != INVALID_HANDLE_VALUE) CloseHandle (cmd_rd);
		if (cmd_wr != INVALID_HANDLE_VALUE) CloseHandle (cmd_wr);
		if (mi_rd != INVALID_HANDLE_VALUE) CloseHandle (mi_rd);
		if (mi_wr != INVALID_HANDLE_VALUE) CloseHandle (mi_wr);
		return -2;
	}
	SetHandleInformation (cmd_rd, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	SetHandleInformation (mi_wr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
	SetHandleInformation (cmd_wr, HANDLE_FLAG_INHERIT, 0);
	SetHandleInformation (mi_rd, HANDLE_FLAG_INHERIT, 0);
	//NOTE: gdb's console output goes nowhere — everything we need arrives as
	//NOTE records on mi_rd; stderr is noise (and the pipe would fill).
	HANDLE nul = CreateFileW (L"NUL:", GENERIC_READ | GENERIC_WRITE,
				   FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				   OPEN_EXISTING, 0, NULL);
	if (nul != INVALID_HANDLE_VALUE)
		SetHandleInformation (nul, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

	wdebug_lock ();
	//NOTE: a pid the system reused for a new launch: the old session is stale
	//NOTE by definition — drop it rather than refuse.
	struct wintest_debug* ex = wdebug_find_locked (pid);
	if (ex) wdebug_free_entry (ex);
	struct wintest_debug* d = wdebug_find_locked (0);
	if (!d) d = wdebug_evict_locked ();
	if (!d) {
		wdebug_unlock ();
		if (nul != INVALID_HANDLE_VALUE) CloseHandle (nul);
		CloseHandle (cmd_rd);
		CloseHandle (cmd_wr);
		CloseHandle (mi_rd);
		CloseHandle (mi_wr);
		return -2;
	}
	memset (d, 0, sizeof *d);
	d->pid = pid;
	d->state = WD_ATTACHING;
	d->token_next = 0;
	d->pending_ev = CreateEventW (NULL, FALSE, FALSE, NULL);
	d->ov.hEvent = CreateEventW (NULL, FALSE, FALSE, NULL);
	d->stop = CreateEventW (NULL, TRUE, FALSE, NULL);
	if (!d->pending_ev || !d->ov.hEvent || !d->stop) {
		wdebug_free_entry (d);
		wdebug_unlock ();
		if (nul != INVALID_HANDLE_VALUE) CloseHandle (nul);
		CloseHandle (cmd_rd);
		CloseHandle (cmd_wr);
		CloseHandle (mi_rd);
		CloseHandle (mi_wr);
		return -2;
	}
	d->rd = mi_rd;
	d->wr = cmd_wr;
	//NOTE: gdb joins the app's launch job through a handle of our own: the
	//NOTE launch table keeps the original and closes it at cleanup, so sharing
	//NOTE the value would close it twice.
	if (job) {
		HANDLE dup = NULL;
		if (DuplicateHandle (GetCurrentProcess (), job, GetCurrentProcess (),
				    &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
			d->gjob = dup;
	}
	wdebug_unlock ();

	//NOTE: the command line: mi2 pinned (see the plan's decision log), no
	//NOTE init files, async on, and the two settings that keep `kill` and
	//NOTE long outputs from prompting or paging.
	const char* const args[] = {
		"--interpreter=mi2", "-q", "-nx",
		"-ex", "set mi-async on",
		"-ex", "set confirm off",
		"-ex", "set pagination off",
	};
	wchar_t* wcmd = wintest_launch_cmdline (gdb, args, WINTEST_COUNTOF (args));
	if (!wcmd) {
		wdebug_lock ();
		wdebug_free_entry (d);
		wdebug_unlock ();
		if (nul != INVALID_HANDLE_VALUE) CloseHandle (nul);
		CloseHandle (cmd_rd);
		CloseHandle (cmd_wr);
		CloseHandle (mi_rd);
		CloseHandle (mi_wr);
		return -2;
	}
	STARTUPINFOW si = { 0 };
	si.cb = sizeof si;
	si.lpDesktop = (LPWSTR) wintest_lp_desktop;
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdInput = cmd_rd;		//NOTE: our commands arrive as gdb's stdin
	si.hStdOutput = mi_wr;		//NOTE: gdb's stdout IS the MI stream
	if (nul != INVALID_HANDLE_VALUE) si.hStdError = nul;
	PROCESS_INFORMATION pi = { 0 };
	BOOL ok = CreateProcessW (NULL, wcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
	free (wcmd);
	if (nul != INVALID_HANDLE_VALUE) CloseHandle (nul);
	//NOTE: the ends gdb inherited: close our copies so the pipes die with the
	//NOTE last holder (a held read end would keep the MI pipe alive after
	//NOTE gdb exited, and the reader would never see EOF).
	CloseHandle (cmd_rd);
	CloseHandle (mi_wr);
	if (!ok) {
		DWORD err = GetLastError ();
		fprintf (stderr, "wintest: debug: cannot start gdb '%s' (err %lu)\n",
			 gdb, (unsigned long) err);
		wdebug_lock ();
		wdebug_free_entry (d);
		wdebug_unlock ();
		CloseHandle (cmd_wr);
		CloseHandle (mi_rd);
		return -2;
	}
	CloseHandle (pi.hThread);
	d->gdb_pid = pi.dwProcessId;
	d->hproc = pi.hProcess;
	//NOTE: gdb joins the app's launch job now, through the handle of our own we
	//NOTE duplicated above (the caller's if the duplicate failed): the launch
	//NOTE job is KILL_ON_JOB_CLOSE, so a hard server death takes gdb too. The
	//NOTE deterministic TerminateProcess at teardown is the primary guarantee —
	//NOTE this covers the crash case. Tolerated failure: a job that refuses the
	//NOTE assignment still dies with the session through the terminate path.
	{
		HANDLE gjob = d->gjob ? d->gjob : job;
		if (gjob && !AssignProcessToJobObject (gjob, pi.hProcess)) {
			DWORD aerr = GetLastError ();
			fprintf (stderr, "wintest: debug: gdb (pid=%lu) could not join "
				 "the launch job (err %lu); it still dies with the "
				 "session through the terminate path\n",
				 (unsigned long) d->gdb_pid, (unsigned long) aerr);
		}
	}
	//NOTE: the reader takes ownership of the MI read end and the stop event;
	//NOTE start it before the first command so nothing is missed.
	d->thr = CreateThread (NULL, 0, wdebug_reader, d, 0, NULL);
	if (!d->thr) {
		fprintf (stderr, "wintest: debug: cannot start the reader for pid=%lu\n",
			 (unsigned long) pid);
		wdebug_lock ();
		wdebug_free_entry (d);
		wdebug_unlock ();
		CloseHandle (pi.hProcess);
		CloseHandle (cmd_wr);
		CloseHandle (mi_rd);
		return -2;
	}

	//NOTE: attach. The console command works directly in mi2 (probed: the
	//NOTE -gdb-* MI forms do not exist on this build). Its result may arrive
	//NOTE tokenised or not — either way the handshake's real signal is the
	//NOTE state: gdb stops the inferior on attach, so wait for the state to
	//NOTE leave ATTACHING rather than trusting one record. The response may
	//NOTE well time out while gdb reads the inferior's symbols; the state
	//NOTE wait below covers that.
	char resp[512];
	{
		char cmd[64];
		snprintf (cmd, sizeof cmd, "attach %lu", (unsigned long) pid);
		int crc = wdebug_cmd (d, cmd, resp, sizeof resp, WINTEST_DEBUG_ATTACH_MS,
				      NULL, 0);
		if (crc == -3)
			fprintf (stderr, "wintest: debug: attach of pid=%lu did not answer "
				 "within %d ms; waiting for the stop anyway\n",
				 (unsigned long) pid, (int) WINTEST_DEBUG_ATTACH_MS);
	}
	ULONGLONG deadline = GetTickCount64 () + WINTEST_DEBUG_ATTACH_MS;
	while (GetTickCount64 () < deadline) {
		wdebug_lock ();
		int st = d->state;
		wdebug_unlock ();
		if (st == WD_STOPPED || st == WD_RUNNING || st == WD_FAILED
		    || st == WD_EXITED) break;
		Sleep (20);
	}
	wdebug_lock ();
	int state = d->state;
	wdebug_unlock ();
	if (state == WD_FAILED || state == WD_EXITED) {
		//NOTE: the attach failed (a fast-exiting app, a gdb that died):
		//NOTE the app keeps running un-debugged — it was resumed long ago
		//NOTE and the launch is not ours to undo. The entry stays FAILED
		//NOTE so the launch reply and status can say why.
		if (d->stop) SetEvent (d->stop);
		if (d->rd) CancelIoEx (d->rd, &d->ov);
		if (d->thr) {
			WaitForSingleObject (d->thr, WDEBUG_JOIN_MS);
			CloseHandle (d->thr);
			d->thr = NULL;
		}
		if (d->hproc) {
			TerminateProcess (d->hproc, 0);
			CloseHandle (d->hproc);
			d->hproc = NULL;
		}
		if (d->gjob) { CloseHandle (d->gjob); d->gjob = NULL; }
		//NOTE: the pipes go too — the reader is joined, and a held end would
		//NOTE keep the pipe alive. The events and the entry stay: the FAILED
		//NOTE entry's status is reported until the session cleanup drops it.
		if (d->rd) { CloseHandle (d->rd); d->rd = NULL; }
		if (d->wr) { CloseHandle (d->wr); d->wr = NULL; }
		wintest_debug_set_fail (d, "the attach did not complete (gdb state %s)",
				       wdebug_state_name (state));
		return -2;
	}
	//NOTE: the app runs normally from here: gdb's attach left it stopped, and
	//NOTE one `continue&` (console, backgrounded — the MI -exec-continue form
	//NOTE does not exist on this build) puts it on its schedule. A timeout here
	//NOTE is not fatal (the continue may land after the wait); the state settles
	//NOTE on its own.
	wdebug_cmd (d, "continue&", resp, sizeof resp, WINTEST_DEBUG_CMD_MS, NULL, 0);
	fprintf (stderr, "wintest: debug: pid=%lu under gdb (pid=%lu), session %s\n",
		 (unsigned long) pid, (unsigned long) d->gdb_pid,
		 wdebug_state_name (state));
	return 0;
}

static void
wintest_debug_set_fail (struct wintest_debug* d, const char* fmt, ...)
{
	//NOTE: the varargs land in the entry's fail[] under the lock; the forward
	//NOTE declaration above serves wintest_debug_start's failure path.
	va_list ap;
	wdebug_lock ();
	va_start (ap, fmt);
	vsnprintf (d->fail, sizeof d->fail, fmt, ap);
	va_end (ap);
	wdebug_unlock ();
}

bool
wintest_debug_wait_stop (DWORD pid, int timeout_ms, uint64_t* new_stops)
{
	if (new_stops) *new_stops = 0;
	wdebug_lock ();
	struct wintest_debug* d = wdebug_find_locked (pid);
	if (!d) {
		wdebug_unlock ();
		return false;
	}
	uint64_t before = d->stop_seen;
	wdebug_unlock ();
	ULONGLONG deadline = GetTickCount64 () + (ULONGLONG) timeout_ms;
	for (;;) {
		wdebug_lock ();
		uint64_t now = d->stop_seen;
		wdebug_unlock ();
		if (now != before) {
			if (new_stops) *new_stops = now - before;
			return true;
		}
		if (GetTickCount64 () >= deadline) return false;
		Sleep (20);
	}
}

int
wintest_debug_exec (DWORD pid, const char* cmd, char* out, size_t cap,
		    int timeout_ms, char* text, size_t textcap)
{
	struct wintest_debug* d = wdebug_for (pid);
	if (!d) return -1;
	return wdebug_cmd (d, cmd, out, cap, timeout_ms, text, textcap);
}

void
wintest_debug_info_get (DWORD pid, struct wintest_debug_info* out)
{
	memset (out, 0, sizeof *out);
	wdebug_lock ();
	struct wintest_debug* d = wdebug_find_locked (pid);
	if (!d) {
		wdebug_unlock ();
		return;
	}
	out->have = true;
	out->gdb_pid = d->gdb_pid;
	snprintf (out->state, sizeof out->state, "%s", wdebug_state_name (d->state));
	snprintf (out->fail, sizeof out->fail, "%s", d->fail);
	out->stop_total = d->stop_total;
	out->stop_seen = d->stop_seen;
	out->nevents = d->ring.n;
	out->dropped = d->ring.dropped;
	wdebug_unlock ();
	//NOTE: liveness outside the lock, the OpenProcess pattern (output.c): a
	//NOTE dead pid simply fails to open.
	HANDLE h = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (h) {
		out->app_alive = WaitForSingleObject (h, 0) != WAIT_OBJECT_0;
		CloseHandle (h);
	}
	if (out->gdb_pid) {
		h = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, out->gdb_pid);
		if (h) {
			out->gdb_alive = WaitForSingleObject (h, 0) != WAIT_OBJECT_0;
			CloseHandle (h);
		}
	}
}

size_t
wintest_debug_drain (DWORD pid, char* buf, size_t cap)
{
	if (!buf || !cap) return 0;
	buf[0] = '\0';
	wdebug_lock ();
	struct wintest_debug* d = wdebug_find_locked (pid);
	if (!d) {
		wdebug_unlock ();
		return 0;
	}
	//NOTE: the dropped counter is read before the drain resets it: the note
	//NOTE says how many events the caller missed since the last call.
	uint64_t dropped = d->ring.dropped_seq;
	uint64_t stops = d->stop_seen;
	size_t o = wdebug_ring_drain (&d->ring, buf, cap);
	if (dropped && o + 1 < cap) {
		int k = snprintf (buf + o, cap - o,
				  "(%llu event(s) dropped at the ring's cap since the "
				  "last call)", (unsigned long long) dropped);
		if (k > 0 && (size_t) k < cap - o) {
			o += (size_t) k;
			if (o + 1 < cap) buf[o++] = '\n';
		}
	}
	if (stops && o + 1 < cap) {
		int k = snprintf (buf + o, cap - o,
				  "(%llu stop(s) since the last call)",
				  (unsigned long long) stops);
		if (k > 0 && (size_t) k < cap - o) {
			o += (size_t) k;
			if (o + 1 < cap) buf[o++] = '\n';
		}
	}
	d->stop_seen = 0;
	wdebug_unlock ();
	return o;
}

int
wintest_debug_detach_pid (DWORD pid)
{
	wdebug_lock ();
	struct wintest_debug* d = wdebug_find_locked (pid);
	if (!d) {
		wdebug_unlock ();
		return -1;
	}
	//NOTE: a clean detach first: the app keeps running, un-debugged, and gdb
	//NOTE lets go of it. Best effort — the terminate below is what makes it
	//NOTE deterministic.
	int st = d->state;
	wdebug_unlock ();
	if (st == WD_RUNNING || st == WD_STOPPED) {
		char resp[256];
		wdebug_cmd (d, "detach", resp, sizeof resp, 1000, NULL, 0);
	}
	wdebug_lock ();
	if (wdebug_find_locked (pid) == d) wdebug_free_entry (d);
	wdebug_unlock ();
	return 0;
}

void
wintest_debug_detach_all (void)
{
	for (size_t i = 0; i < WINTEST_MAX_DEBUG; i++) {
		wdebug_lock ();
		struct wintest_debug* d = &wdebug[i];
		if (!d->pid) {
			wdebug_unlock ();
			continue;
		}
		//NOTE: no console detach here: the session is ending, and the
		//NOTE terminate is the guarantee (the plan's teardown rule).
		wdebug_free_entry (d);
		wdebug_unlock ();
	}
}

#endif	//NOTE: !WDEBUG_TEST_INTERNALS — end of the public table API.
