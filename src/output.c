// wintest output capture: every launched app's stdout/stderr go to anonymous
// pipes (src/desktop.c hands the write ends to CreateProcessW); this file owns
// the read ends, drains them into per-app ring buffers on reader threads, and
// serves get_output/grep_output from those rings.
//
//NOTE: nothing here ever writes to wintest's own stdout or stderr: the server's
//NOTE stdout *is* the JSON-RPC stream (an app's text there once came back as the
//NOTE answer to an unrelated tool call, measured 2026-12-29), and its stderr is
//NOTE an undrained pipe a chatty writer could block (see wsession_cs in
//NOTE desktop.c). Diagnostics about capture itself are the exception and go to
//NOTE stderr like every other wintest note.
//
//NOTE: lifetime is deliberately independent of the launch tree's (wlaunch[] in
//NOTE desktop.c): an entry outlives its app so a crashed app's output can still
//NOTE be inspected. After both streams EOF the entry retires to pure data —
//NOTE pipes, threads and events gone, only the two rings left — and is dropped
//NOTE WINTEST_OUTPUT_KEEP_MS after the exit, or at once when an explicit clear
//NOTE leaves a finished entry with both streams empty.

#include "wintest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


//
//	config
//

// The ring cap per stream: what one app's stdout (or stderr) may hold. At the
// cap the oldest bytes are dropped and the entry reports how many. The value
// and the keep time live in wintest.h so the tools and the tests see them too.

// The reader's read chunk: overlapped ReadFile into this much stack per call.
#define WOUTPUT_READ_CHUNK	8192

//NOTE: the join budget in detach. A reader cancelled through its stop event and
//NOTE CancelIoEx ends within one syscall; this is only the guard against a
//NOTE thread that will not, which would otherwise hang teardown (the reaper and
//NOTE shutdown run on threads that must not wait).
#define WOUTPUT_JOIN_MS		2000


//
//	the table
//

struct wintest_output_stream {
	HANDLE thr;			// reader thread (NULL once retired)
	HANDLE stop;			// manual-reset event: detach signals it
	OVERLAPPED ov;			// the pending read's overlapped (ov.hEvent is its event)
	HANDLE rd;			// pipe read end (NULL once retired)
	uint8_t* ring;			// WINTEST_OUTPUT_CAP bytes, drop-oldest at the head
	size_t len;			// bytes currently in the ring
	size_t head;			// write cursor: one past the newest byte; the oldest
					// kept byte is at (head - len) mod cap
	uint64_t total;			// bytes ever written (the offset space get_output pages in)
	uint64_t evicted;		// bytes dropped at the head (== total - len while capturing)
	uint64_t evicted_lines;		// '\n' bytes among the dropped ones: how many
					// complete lines the ring no longer holds
	bool done;			// this stream EOF'd (or was cancelled)
};

struct wintest_output {
	DWORD pid;			// the launch's root pid (the key)
	ULONGLONG done_tick;		// when both streams EOF'd (the app's exit); 0 while running
	uint64_t seq;			// clear counter: bumped by every wintest_output_clear, so a
					// poller can tell "cleared under me" (seq moved) from
					// "new output" (total moved) from "nothing" (neither)
	struct wintest_output_stream streams[2];	// [0] stdout, [1] stderr
};

static struct wintest_output woutput[WINTEST_MAX_TREE];
static size_t woutput_n;

//NOTE: one critical section of its own, not the session's (wsession_cs in
//NOTE desktop.c): this table has its own lifetime and its readers must never
//NOTE queue behind a tool holding the session lock across a slow Win32 call.
//NOTE Held only for bounded memcpys and table edits — never across a wait:
//NOTE the reader threads block on their overlapped reads outside it, exactly
//NOTE like the audio watcher's rule (see wintest_app_pids).
static CRITICAL_SECTION woutput_cs;
static bool woutput_cs_ready;

static void
woutput_lock (void)
{
	if (!woutput_cs_ready) {
		InitializeCriticalSection (&woutput_cs);
		woutput_cs_ready = true;
	}
	EnterCriticalSection (&woutput_cs);
}

static void
woutput_unlock (void)
{
	LeaveCriticalSection (&woutput_cs);
}


//
//	ring logic — plain functions over the stream, no handles, so tst/test_output.c
//	can pin them without a process or a desktop
//

// Count the '\n' bytes in p[0..n) — the evicted-lines tally at the drop sites.
static uint64_t
woutput_nl_count (const uint8_t* p, size_t n)
{
	uint64_t nl = 0;
	for (size_t i = 0; i < n; i++)
		if (p[i] == '\n') nl++;
	return nl;
}

// Count the '\n' bytes in the ring's s[0..n) — a range that may wrap past the
// end (the freed range at the head straddles it whenever the ring has rotated).
static uint64_t
woutput_ring_nl (const struct wintest_output_stream* s, size_t start, size_t n)
{
	size_t first = WINTEST_OUTPUT_CAP - start;
	if (first > n) first = n;
	uint64_t nl = woutput_nl_count (s->ring + start, first);
	if (n > first) nl += woutput_nl_count (s->ring, n - first);
	return nl;
}

// Append n bytes to the ring, dropping the oldest when it is full. total and
// evicted move with what was written and dropped; len/head describe the ring;
// evicted_lines counts the '\n' bytes among the dropped ones, so a reply can
// say how many lines were lost and not just how many bytes.
static void
woutput_ring_append (struct wintest_output_stream* s, const uint8_t* data, size_t n)
{
	if (!s->ring || !n) return;
	size_t cap = WINTEST_OUTPUT_CAP;
	//NOTE: a single append can be larger than the whole ring (the read chunk is
	//NOTE smaller today, but the cap is overridable): keep only its tail. The
	//NOTE skipped prefix is dropped bytes, so its newlines are lost lines.
	if (n > cap) {
		s->evicted_lines += woutput_nl_count (data, n - cap);
		data += n - cap;
		s->evicted += n - cap;
		n = cap;
	}
	while (s->len + n > cap) {
		size_t drop = s->len + n - cap;
		//NOTE: the bytes being freed are the ring's oldest `drop`, at
		//NOTE [head - len, head - len + drop) mod cap (head is still the
		//NOTE write cursor; len is still pre-drop). Count their newlines
		//NOTE before len moves on.
		size_t oldest = (s->head + WINTEST_OUTPUT_CAP - s->len) % WINTEST_OUTPUT_CAP;
		s->evicted_lines += woutput_ring_nl (s, oldest, drop);
		//NOTE: eviction frees the oldest slots but must NOT move head: head is
		//NOTE the write cursor, and when the ring is full it points AT the oldest
		//NOTE byte, so the memcpy below writes the new bytes into exactly the
		//NOTE slots being freed (wrapping over them). Advancing head here used to
		//NOTE write one `drop` bytes too far — clobbering kept bytes and reading
		//NOTE evicted ones back as if they were kept (content-corruption bug
		//NOTE found 2026-12-31; pinned by test_ring_content_integrity).
		s->len -= drop;
		s->evicted += drop;
	}
	if (s->head + n <= cap) {
		memcpy (s->ring + s->head, data, n);
	} else {
		size_t first = cap - s->head;
		memcpy (s->ring + s->head, data, first);
		memcpy (s->ring, data + first, n - first);
	}
	s->len += n;
	s->total += n;
	//NOTE: head is the write cursor — one past the newest byte. The oldest kept
	//NOTE byte sits at (head - len) mod cap; a reader of the ring must use that,
	//NOTE not head itself (the first version of this file did, and read empty).
	s->head = (s->head + n) % cap;
}

// Copy out the bytes from absolute offset `off` up to `want` of them (want == 0
// means "to the end"). Returns the number copied; *from_off is where the slice
// actually starts (>= off when bytes were dropped at the head, and never past
// the end — a request behind or past it clamps) and *to_off is one past its
// last byte (the next page's offset).
static size_t
woutput_ring_slice (struct wintest_output_stream* s, uint64_t off, size_t want,
		    uint64_t* from_off, uint64_t* to_off)
{
	uint64_t start = off > s->evicted ? off : s->evicted;
	if (start > s->total) start = s->total;
	uint64_t end = s->total;
	if (want && start + want < end) end = start + want;
	*from_off = start;
	*to_off = end;
	return (size_t) (end - start);
}

// The keep-timer predicate: a finished entry (done_tick set) whose output has
// been kept long enough. A running entry (done_tick == 0) never expires.
static bool
woutput_expired (const struct wintest_output* e, ULONGLONG now, ULONGLONG keep_ms)
{
	if (!e->done_tick) return false;
	return now - e->done_tick >= keep_ms;
}

// The expedited-release predicate: an explicit clear leaves a finished entry
// with both streams empty — nothing left to retain, the timer is not consulted.
static bool
woutput_cleared_empty (const struct wintest_output* e)
{
	return e->done_tick != 0 && !e->streams[WOUT_STDOUT].len
	       && !e->streams[WOUT_STDERR].len;
}


//
//	line addressing — the tools' default space over the ring's kept bytes
//
//	Lines are split on '\n' with a trailing '\r' trimmed (the grep rule); a
//	final line without a newline counts. Numbering is 1-based over what the
//	ring holds: line 1 is the first kept line — partial when bytes were
//	evicted at the head, but still line 1 (the reply says so). A negative
//	`line` counts from the end (tail-style): -1 is the last kept line.
//NOTE: line numbers move as the ring rotates (they are a view over the kept
//NOTE bytes, not a stable space like [evicted, total)); the byte offsets a
//NOTE reply reports remain the anchor when one is needed.

// Copy the ring's kept bytes linearly (oldest to newest) into scratch
// (NUL-terminated); returns the kept length. scratch must hold at least
// WINTEST_OUTPUT_CAP + 1 bytes. The oldest kept byte is at (head - len) mod cap
// — head is the write cursor, one past the newest byte.
static size_t
woutput_ring_linear (const struct wintest_output_stream* s, char* scratch)
{
	if (!s->ring || !s->len) {
		if (scratch) scratch[0] = '\0';
		return 0;
	}
	size_t oldest = (s->head + WINTEST_OUTPUT_CAP - s->len) % WINTEST_OUTPUT_CAP;
	size_t first = WINTEST_OUTPUT_CAP - oldest;
	if (first > s->len) first = s->len;
	memcpy (scratch, s->ring + oldest, first);
	if (s->len > first) memcpy (scratch + first, s->ring, s->len - first);
	scratch[s->len] = '\0';
	return s->len;
}

// Count the lines in a linear copy: every '\n' ends a line, and trailing
// newlines end lines too — "a\n\n" is two lines ("a" and ""), the way a text
// editor counts them. A final line without a newline adds one. 0 for an empty
// buffer.
static size_t
woutput_count_lines (const char* lin, size_t len)
{
	size_t n = 0;
	for (size_t i = 0; i < len; i++)
		if (lin[i] == '\n') n++;
	//NOTE: a trailing run of newlines ends no extra line beyond its own count:
	//NOTE "a\n" is one line, "a\n\n" is two — the last '\n' already ended the
	//NOTE final (empty) line, so only a non-newline tail adds one.
	if (len && lin[len - 1] != '\n') n++;
	return n;
}

// The byte range [start, end) of lines [line, line+count) of a linear copy
// (count == 0 means "to the end"); *nl is how many lines the range holds and
// *clamped_head says the request reached behind the ring (clamped to line 1).
// Returns false when the start line is past the last line — the caller answers
// "no line N". Byte offsets are within the copy; the caller adds evicted.
static bool
woutput_line_range (const char* lin, size_t len, int64_t line, size_t count,
		    size_t* start, size_t* end, size_t* nl, bool* clamped_head)
{
	size_t lines = woutput_count_lines (lin, len);
	if (clamped_head) *clamped_head = false;
	if (!lines) {
		if (start) *start = 0;
		if (end) *end = 0;
		if (nl) *nl = 0;
		return false;
	}
	//NOTE: a negative line counts from the end: -1 is the last line.
	int64_t first = line;
	if (first < 0) {
		first = (int64_t) lines + line + 1;
		if (first < 1) {
			first = 1;
			if (clamped_head) *clamped_head = true;
		}
	}
	if (first > (int64_t) lines) return false;	//NOTE: past the end
	size_t f = (size_t) first - 1;			//NOTE: 0-based line index
	//NOTE: walk to the first byte of line f, then to the end of line f+count-1
	//NOTE (or the buffer's end when count runs past the last line).
	size_t i = 0;
	for (size_t l = 0; l < f; l++) {
		while (i < len && lin[i] != '\n') i++;
		if (i >= len) break;
		i++;					//NOTE: past the '\n'
	}
	*start = i;
	size_t want = count ? count : (size_t) -1;	//NOTE: 0 = to the end
	size_t e = i;
	for (size_t l = 0; l < want && e < len; l++) {
		while (e < len && lin[e] != '\n') e++;
		if (e < len) e++;			//NOTE: include the '\n'
	}
	*end = e;
	//NOTE: the lines the range really holds: count the '\n's it spans plus a
	//NOTE final unterminated one, so a clamped or short range reports honestly.
	size_t got = 0;
	bool ends_nl = false;
	for (size_t k = i; k < e; k++) {
		if (lin[k] == '\n') { got++; ends_nl = true; }
	}
	if (e > i && !ends_nl) got++;
	*nl = got;
	return true;
}


//
//	sanitizer
//

// UTF-8 decode one code point at *p (n bytes left). Returns its length in bytes
// (1..4) and stores the code point, or 0 when the sequence is invalid or runs
// past the buffer. *bad, when not NULL, receives how many bytes are invalid —
// one for a stray byte, the whole truncated tail for a cut-off sequence — so
// the caller replaces exactly what was wrong and not more.
static size_t
woutput_utf8_decode (const uint8_t* p, size_t n, uint32_t* cp, size_t* bad)
{
	if (bad) *bad = 1;
	uint8_t b = p[0];
	if (b < 0x80) { *cp = b; return 1; }
	if (b < 0xC2) return 0;			// continuation or overlong lead
	size_t need;
	if (b < 0xE0) { need = 1; *cp = b & 0x1Fu; }
	else if (b < 0xF0) { need = 2; *cp = b & 0x0Fu; }
	else if (b < 0xF5) { need = 3; *cp = b & 0x07u; }
	else return 0;				// past U+10FFFF's encodable range
	if (n < need + 1) {			//NOTE: truncated tail: the whole rest is bad
		if (bad) *bad = n;
		return 0;
	}
	for (size_t i = 1; i <= need; i++) {
		if (p[i] < 0x80 || p[i] > 0xBF) return 0;
		*cp = (*cp << 6) | (p[i] & 0x3Fu);
	}
	//NOTE: surrogates and overlongs are invalid UTF-8 even when well-formed.
	if (*cp < 0x80 || (*cp >= 0xD800 && *cp <= 0xDFFF)) return 0;
	return need + 1;
}

// Sanitize n raw bytes into out (NUL-terminated): valid UTF-8 passes through,
// invalid sequences and NUL bytes become U+FFFD. Other control characters are
// left alone — mcpc's JSON escaper handles them on the way out. Returns the
// number of chars written (excluding the terminator); out may be shorter than
// 4n + 1 only if the caller passed cap, in which case the result is truncated.
static size_t
woutput_sanitize_b (const uint8_t* src, size_t n, char* out, size_t cap)
{
	if (!out || !cap) return 0;
	size_t o = 0;
	for (size_t i = 0; i < n; ) {
		uint32_t cp;
		size_t bad = 1;
		size_t len = woutput_utf8_decode (src + i, n - i, &cp, &bad);
		if (!len || cp == 0) {
			//NOTE: an invalid byte (or a NUL) becomes one U+FFFD and the
			//NOTE walk advances by exactly the bytes that were invalid — a
			//NOTE truncated multibyte tail is one replacement, not several.
			cp = 0xFFFD;
			i += bad;
		} else {
			i += len;
		}
		//NOTE: U+FFFD is 3 bytes; the truncation check keeps out[] honest.
		if (cp < 0x80) {
			if (o + 1 >= cap) break;
			out[o++] = (char) cp;
		} else if (cp < 0x800) {
			if (o + 2 >= cap) break;
			out[o++] = (char) (0xC0 | (cp >> 6));
			out[o++] = (char) (0x80 | (cp & 0x3F));
		} else if (cp < 0x10000) {
			if (o + 3 >= cap) break;
			out[o++] = (char) (0xE0 | (cp >> 12));
			out[o++] = (char) (0x80 | ((cp >> 6) & 0x3F));
			out[o++] = (char) (0x80 | (cp & 0x3F));
		} else {
			if (o + 4 >= cap) break;
			out[o++] = (char) (0xF0 | (cp >> 18));
			out[o++] = (char) (0x80 | ((cp >> 12) & 0x3F));
			out[o++] = (char) (0x80 | ((cp >> 6) & 0x3F));
			out[o++] = (char) (0x80 | (cp & 0x3F));
		}
	}
	out[o] = '\0';
	return o;
}


//
//	grep scan — pure over the ring slice, so the tests pin it directly
//

// ASCII-folded substring search: case-insensitive over A-Z/a-z, bytes outside
// compared as-is (UTF-8 text matches itself; no locale, no regex — see the NOTE
// on woutput_grep below).
static bool
woutput_line_has (const char* line, size_t len, const char* pat, size_t plen)
{
	if (!plen) return true;
	if (len < plen) return false;
	for (size_t i = 0; i + plen <= len; i++) {
		size_t j = 0;
		while (j < plen) {
			unsigned char a = (unsigned char) line[i + j];
			unsigned char b = (unsigned char) pat[j];
			if (a >= 'A' && a <= 'Z') a += 32;
			if (b >= 'A' && b <= 'Z') b += 32;
			if (a != b) break;
			j++;
		}
		if (j == plen) return true;
	}
	return false;
}

// Scan the ring's kept bytes line by line for lines containing pat, within the
// scan range [line, line+count) (count == 0 means "to the end"; a negative
// line counts from the end — the same rules as woutput_line_range). Lines are
// split on '\n' with a trailing '\r' trimmed; when bytes were evicted at the
// head the first (partial) line is skipped and counted as dropped — but it
// still counts as line 1 in the numbering hits carry. The last line without a
// newline counts when it matches.
// scratch must hold at least WINTEST_OUTPUT_CAP + 1 bytes: the ring is copied
// into it linearly first so hit texts can point at NUL-terminated lines.
static void
woutput_grep_scan (struct wintest_output_stream* s, const char* pat, size_t plen,
		   int64_t line, size_t count, char* scratch,
		   struct woutput_grep_result* res)
{
	memset (res, 0, sizeof *res);
	if (!s->ring || !s->len) return;
	size_t len = woutput_ring_linear (s, scratch);
	size_t lines = woutput_count_lines (scratch, len);
	//NOTE: resolve the scan range to 1-based line numbers; past-the-end means
	//NOTE no line is in range and the walk simply matches nothing.
	int64_t first = line;
	if (first < 0) {
		first = (int64_t) lines + line + 1;
		if (first < 1) first = 1;
	}
	int64_t last = count ? first + (int64_t) count - 1 : (int64_t) lines;
	if (last > (int64_t) lines) last = (int64_t) lines;
	size_t i = 0;
	bool firstline = true;
	uint64_t lineno = 0;
	while (i < len) {
		size_t j = i;
		while (j < len && scratch[j] != '\n') j++;
		size_t linelen = j - i;
		if (linelen && scratch[i + linelen - 1] == '\r') linelen--;
		lineno++;
		bool partial_head = firstline && s->evicted != 0;
		firstline = false;
		bool in_range = (int64_t) lineno >= first && (int64_t) lineno <= last;
		if (in_range && !partial_head
		    && woutput_line_has (scratch + i, linelen, pat, plen)) {
			if (res->nhits < WOUTPUT_GREP_MAX) {
				scratch[i + linelen] = '\0';
				res->hits[res->nhits].line = lineno;
				res->hits[res->nhits].off = s->evicted + i;
				res->hits[res->nhits].text = scratch + i;
				res->nhits++;
			} else {
				res->more++;
			}
		}
		if (j >= len) break;		//NOTE: the last line had no newline
		i = j + 1;
	}
	if (s->evicted != 0) res->dropped_lines = s->evicted_lines;
}


//
//	the reader threads
//

struct woutput_reader_arg {
	struct wintest_output* entry;
	int which;			// WOUT_STDOUT / WOUT_STDERR
};

// Mark the stream done and, when that was the last one, retire the entry to its
// rings: done_tick stamps the exit moment and the pipes/threads/events go. Runs
// under the lock (the reader calls it after its read ended).
static void
woutput_stream_done (struct wintest_output* e, int which)
{
	struct wintest_output_stream* s = &e->streams[which];
	if (s->done) return;
	s->done = true;
	if (!e->streams[WOUT_STDOUT].done || !e->streams[WOUT_STDERR].done) return;
	e->done_tick = GetTickCount64 ();
	for (int k = 0; k < 2; k++) {
		struct wintest_output_stream* t = &e->streams[k];
		if (t->rd) { CloseHandle (t->rd); t->rd = NULL; }
		if (t->stop) { CloseHandle (t->stop); t->stop = NULL; }
		if (t->thr) { CloseHandle (t->thr); t->thr = NULL; }
	}
}

static DWORD WINAPI
woutput_reader (LPVOID arg)
{
	struct woutput_reader_arg* ra = (struct woutput_reader_arg*) arg;
	struct wintest_output* e = ra->entry;
	int which = ra->which;
	struct wintest_output_stream* s = &e->streams[which];
	free (ra);
	//NOTE: per-thread, not static: two readers of different entries run at once
	//NOTE and a shared chunk would have them overwrite each other's bytes.
	uint8_t chunk[WOUTPUT_READ_CHUNK];
	for (;;) {
		//NOTE: stop first: detach may have signalled while a read was in
		//NOTE flight; CancelIoEx below ends it and the loop exits.
		if (s->stop && WaitForSingleObject (s->stop, 0) == WAIT_OBJECT_0) break;
		DWORD got = 0;
		bool pending = ReadFile (s->rd, chunk, sizeof chunk, &got, &s->ov);
		if (!pending) {
			DWORD err = GetLastError ();
			if (err != ERROR_IO_PENDING) {
				woutput_lock ();
				woutput_stream_done (e, which);
				woutput_unlock ();
				break;
			}
		}
		HANDLE hs[2] = { s->ov.hEvent, s->stop };
		DWORD w = WaitForMultipleObjects (2, hs, FALSE, INFINITE);
		if (w == WAIT_OBJECT_0 + 1) {	//NOTE: the stop event
			CancelIoEx (s->rd, &s->ov);
			GetOverlappedResult (s->rd, &s->ov, &got, TRUE);
			break;
		}
		if (!GetOverlappedResult (s->rd, &s->ov, &got, FALSE)) {
			woutput_lock ();
			woutput_stream_done (e, which);
			woutput_unlock ();
			break;
		}
		if (!got) continue;		//NOTE: a zero-byte completion: keep reading
		woutput_lock ();
		woutput_ring_append (s, chunk, got);
		woutput_unlock ();
	}
	return 0;
}


//
//	the table API
//

//NOTE: the public table API is one definition per build: the test binary links
// obj/src/output.o *and* includes this file for the pure functions, so under
// WOUTPUT_TEST_INTERNALS (defined by tst/test_output.c only) everything below
// the banner — the table, its lock and every wintest_output_* entry point — is
// left out and the linked object stays the single source of those symbols.
#ifndef WOUTPUT_TEST_INTERNALS

static struct wintest_output*
woutput_find (DWORD pid)
{
	for (size_t i = 0; i < woutput_n; i++)
		if (woutput[i].pid == pid) return &woutput[i];
	return NULL;
}

// Free one entry's rings and remove it from the table. The caller holds the lock.
static void
woutput_free_entry (size_t idx)
{
	struct wintest_output* e = &woutput[idx];
	for (int k = 0; k < 2; k++) free (e->streams[k].ring);
	for (size_t i = idx; i + 1 < woutput_n; i++) woutput[i] = woutput[i + 1];
	woutput_n--;
}

// Detach one stream's live machinery: stop event, cancel, bounded join, close.
// Safe on a retired stream (nothing left). The caller holds the lock.
static void
woutput_stream_detach (struct wintest_output_stream* s)
{
	if (s->stop) {
		SetEvent (s->stop);
		if (s->rd) CancelIoEx (s->rd, &s->ov);
	}
	if (s->thr) {
		//NOTE: bounded: a reader that will not end takes its thread with it
		//NOTE rather than hanging the reaper or shutdown (see WOUTPUT_JOIN_MS).
		WaitForSingleObject (s->thr, WOUTPUT_JOIN_MS);
		CloseHandle (s->thr);
		s->thr = NULL;
	}
	if (s->rd) { CloseHandle (s->rd); s->rd = NULL; }
	if (s->stop) { CloseHandle (s->stop); s->stop = NULL; }
	s->done = true;
}

int
wintest_output_attach (DWORD pid, HANDLE out_rd, HANDLE err_rd)
{
	if (!pid || !out_rd || !err_rd) return -1;
	woutput_lock ();
	//NOTE: a pid the system reused for a new launch: the old entry is stale by
	//NOTE definition — drop it rather than refuse the capture.
	struct wintest_output* ex = woutput_find (pid);
	if (ex) {
		for (int k = 0; k < 2; k++) woutput_stream_detach (&ex->streams[k]);
		woutput_free_entry ((size_t) (ex - woutput));
	}
	if (woutput_n >= WINTEST_MAX_TREE) {
		//NOTE: table pressure: evict the oldest finished entry first (its
		//NOTE keep-timer is all it has left), else the oldest entry at all.
		ssize_t victim = -1;
		for (size_t i = 0; i < woutput_n; i++)
			if (woutput[i].done_tick) { victim = (ssize_t) i; break; }
		if (victim < 0) victim = 0;
		fprintf (stderr, "wintest: output table full (%d); evicting pid=%lu's captured "
			 "output\n", (int) WINTEST_MAX_TREE,
			 (unsigned long) woutput[(size_t) victim].pid);
		for (int k = 0; k < 2; k++)
			woutput_stream_detach (&woutput[(size_t) victim].streams[k]);
		woutput_free_entry ((size_t) victim);
	}
	struct wintest_output* e = &woutput[woutput_n++];
	memset (e, 0, sizeof *e);
	e->pid = pid;
	//NOTE: seq starts at 1 so a zeroed stats/entry struct's seq (0) can mean
	//NOTE "no entry" to callers; every clear bumps it from there.
	e->seq = 1;
	int rc = 0;
	for (int k = 0; k < 2; k++) {
		struct wintest_output_stream* s = &e->streams[k];
		s->rd = k ? err_rd : out_rd;
		s->ring = malloc (WINTEST_OUTPUT_CAP);
		if (!s->ring) { rc = -1; break; }
		s->stop = CreateEventW (NULL, TRUE, FALSE, NULL);
		s->ov.hEvent = CreateEventW (NULL, FALSE, FALSE, NULL);
		if (!s->stop || !s->ov.hEvent) { rc = -1; break; }
		struct woutput_reader_arg* ra = malloc (sizeof *ra);
		if (!ra) { rc = -1; break; }
		ra->entry = e;
		ra->which = k;
		s->thr = CreateThread (NULL, 0, woutput_reader, ra, 0, NULL);
		if (!s->thr) { free (ra); rc = -1; break; }
	}
	if (rc) {
		//NOTE: capture failure is never a launch failure: tear the half-made
		//NOTE entry down and let desktop.c fall back to no capture.
		for (int k = 0; k < 2; k++) {
			struct wintest_output_stream* s = &e->streams[k];
			woutput_stream_detach (s);
			if (s->ov.hEvent) { CloseHandle (s->ov.hEvent); s->ov.hEvent = NULL; }
			free (s->ring);
			s->ring = NULL;
		}
		woutput_free_entry ((size_t) (e - woutput));
		woutput_unlock ();
		return rc;
	}
	woutput_unlock ();
	return 0;
}

void
wintest_output_detach_pid (DWORD pid)
{
	woutput_lock ();
	struct wintest_output* e = woutput_find (pid);
	if (!e) { woutput_unlock (); return; }
	size_t idx = (size_t) (e - woutput);
	for (int k = 0; k < 2; k++) {
		woutput_stream_detach (&e->streams[k]);
		if (e->streams[k].ov.hEvent) {
			CloseHandle (e->streams[k].ov.hEvent);
			e->streams[k].ov.hEvent = NULL;
		}
	}
	woutput_free_entry (idx);
	woutput_unlock ();
}

void
wintest_output_detach_all (void)
{
	woutput_lock ();
	while (woutput_n) {
		size_t idx = woutput_n - 1;
		struct wintest_output* e = &woutput[idx];
		for (int k = 0; k < 2; k++) {
			woutput_stream_detach (&e->streams[k]);
			if (e->streams[k].ov.hEvent) {
				CloseHandle (e->streams[k].ov.hEvent);
				e->streams[k].ov.hEvent = NULL;
			}
		}
		woutput_free_entry (idx);
	}
	woutput_unlock ();
}

// The keep-timer sweep, from the agent thread's idle tick (desktop.c): drop
// every finished entry kept long enough. Runs entries' detach off the lock's
// wait path — the bounded join is the only wait, and a retired entry has no
// threads at all, so this is normally just frees.
void
wintest_output_tick (ULONGLONG now)
{
	woutput_lock ();
	for (size_t i = 0; i < woutput_n; ) {
		struct wintest_output* e = &woutput[i];
		if (!woutput_expired (e, now, WINTEST_OUTPUT_KEEP_MS)) { i++; continue; }
		for (int k = 0; k < 2; k++) {
			woutput_stream_detach (&e->streams[k]);
			if (e->streams[k].ov.hEvent) {
				CloseHandle (e->streams[k].ov.hEvent);
				e->streams[k].ov.hEvent = NULL;
			}
		}
		woutput_free_entry (i);
	}
	woutput_unlock ();
}


//
//	serving the tools
//

// Count the lines in one stream's ring without copying it: walk the kept bytes
// from the oldest (at (head - len) mod cap) counting '\n' ends, plus one for a
// final unterminated line. Bounded (the ring is at most WINTEST_OUTPUT_CAP)
// and only for stats/list, so the per-byte modulo is fine.
static uint64_t
woutput_ring_count_lines (const struct wintest_output_stream* s)
{
	if (!s->ring || !s->len) return 0;
	size_t oldest = (s->head + WINTEST_OUTPUT_CAP - s->len) % WINTEST_OUTPUT_CAP;
	uint64_t n = 0;
	bool ends_nl = false;
	for (size_t k = 0; k < s->len; k++) {
		if (s->ring[(oldest + k) % WINTEST_OUTPUT_CAP] == '\n') { n++; ends_nl = true; }
	}
	if (s->len && !ends_nl) n++;
	return n;
}

// Fill stats for pid (resolved by the caller through wintest_output_root_for).
// `running` is answered with OpenProcess on the root pid — the same pattern
// wintest_proc_name uses; a dead pid simply fails to open.
void
wintest_output_stats_get (DWORD pid, struct wintest_output_stats* out)
{
	memset (out, 0, sizeof *out);
	woutput_lock ();
	struct wintest_output* e = woutput_find (pid);
	if (e) {
		out->seq = e->seq;
		for (int k = 0; k < 2; k++) {
			out->total[k] = e->streams[k].total;
			out->kept[k] = e->streams[k].len;
			out->evicted[k] = e->streams[k].evicted;
			out->evicted_lines[k] = e->streams[k].evicted_lines;
			out->lines[k] = woutput_ring_count_lines (&e->streams[k]);
		}
	}
	woutput_unlock ();
	HANDLE h = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (h) {
		out->running = WaitForSingleObject (h, 0) != WAIT_OBJECT_0;
		CloseHandle (h);
	}
}

// Copy the slice [off, off+want) of one stream into buf (NUL-terminated,
// sanitized). Returns the bytes copied, or (uint64_t) -1 when pid is unknown.
// *from_off/*to_off report where the slice really starts/ends (see
// woutput_ring_slice); *dropped is how many earliest bytes the caller missed.
uint64_t
wintest_output_read (DWORD pid, int which, uint64_t off, size_t want, char* buf,
		     size_t cap, uint64_t* from_off, uint64_t* to_off)
{
	if (which != WOUT_STDOUT && which != WOUT_STDERR) return (uint64_t) -1;
	woutput_lock ();
	struct wintest_output* e = woutput_find (pid);
	if (!e) { woutput_unlock (); return (uint64_t) -1; }
	struct wintest_output_stream* s = &e->streams[which];
	uint64_t fo, to;
	size_t n = woutput_ring_slice (s, off, want, &fo, &to);
	//NOTE: the slice may wrap the ring; sanitize it in up to two passes into the
	//NOTE caller's buffer (the raw slice is at most WINTEST_OUTPUT_CAP bytes and
	//NOTE cap is sized for it). The oldest kept byte is at (head - len) mod cap.
	size_t oldest = (s->head + WINTEST_OUTPUT_CAP - s->len) % WINTEST_OUTPUT_CAP;
	size_t start = (oldest + (size_t) (fo - s->evicted)) % WINTEST_OUTPUT_CAP;
	size_t first = WINTEST_OUTPUT_CAP - start;
	if (first > n) first = n;
	size_t w1 = woutput_sanitize_b (s->ring + start, first, buf, cap);
	if (n > first) {
		size_t w2 = woutput_sanitize_b (s->ring, n - first, buf + w1, cap - w1);
		w1 += w2;
	}
	buf[w1] = '\0';
	if (from_off) *from_off = fo;
	if (to_off) *to_off = to;
	woutput_unlock ();
	return n;
}

// Copy lines [line, line+count) of one stream (count == 0 means "to the end";
// a negative line counts from the end — tail-style) into buf (NUL-terminated,
// sanitized). scratch must hold WINTEST_OUTPUT_CAP + 1 bytes: the ring is
// copied linearly into it first, so the sanitize is one pass with no wrap
// logic. *from_off/*to_off are the slice's absolute byte offsets (the byte
// space's anchor); *nl is how many lines the slice holds; *clamped_head says a
// negative line reached behind the ring (clamped to line 1).
// Returns the bytes copied, (uint64_t) -1 when pid is unknown, or 0 with *nl
// set to 0 when the start line is past the end — the tool answers "no line N".
uint64_t
wintest_output_read_lines (DWORD pid, int which, int64_t line, size_t count,
			   char* scratch, char* buf, size_t cap,
			   uint64_t* from_off, uint64_t* to_off, size_t* nl,
			   bool* clamped_head)
{
	if (which != WOUT_STDOUT && which != WOUT_STDERR) return (uint64_t) -1;
	if (nl) *nl = 0;
	if (clamped_head) *clamped_head = false;
	woutput_lock ();
	struct wintest_output* e = woutput_find (pid);
	if (!e) { woutput_unlock (); return (uint64_t) -1; }
	struct wintest_output_stream* s = &e->streams[which];
	size_t len = woutput_ring_linear (s, scratch);
	size_t start, end, nlines;
	bool clamped;
	if (!woutput_line_range (scratch, len, line, count, &start, &end, &nlines,
				 &clamped)) {
		woutput_unlock ();
		return 0;		//NOTE: the start line is past the end
	}
	if (clamped_head) *clamped_head = clamped;
	size_t w = woutput_sanitize_b ((const uint8_t*) scratch + start, end - start,
				       buf, cap);
	if (from_off) *from_off = s->evicted + start;
	if (to_off) *to_off = s->evicted + end;
	if (nl) *nl = nlines;
	woutput_unlock ();
	return w;
}

// Empty one stream's ring and reset its offset space. The seq bumps on every
// clear — it is the "offsets/lines may be stale" marker a poller watches (ring
// appends do not bump it: total/lines already move there). Returns 0 when pid
// is unknown, 1 when the entry was released on the spot (finished + both empty),
// 2 when it stays for the timer.
int
wintest_output_clear (DWORD pid, int which)
{
	woutput_lock ();
	struct wintest_output* e = woutput_find (pid);
	if (!e) { woutput_unlock (); return 0; }
	e->seq++;
	if (which == WOUT_STDOUT || which == WOUT_STDERR) {
		struct wintest_output_stream* s = &e->streams[which];
		s->len = 0;
		s->head = 0;
		s->total = 0;
		s->evicted = 0;
		s->evicted_lines = 0;
	} else {
		for (int k = 0; k < 2; k++) {
			e->streams[k].len = 0;
			e->streams[k].head = 0;
			e->streams[k].total = 0;
			e->streams[k].evicted = 0;
			e->streams[k].evicted_lines = 0;
		}
	}
	bool release = woutput_cleared_empty (e);
	if (release) {
		size_t idx = (size_t) (e - woutput);
		for (int k = 0; k < 2; k++) {
			woutput_stream_detach (&e->streams[k]);
			if (e->streams[k].ov.hEvent) {
				CloseHandle (e->streams[k].ov.hEvent);
				e->streams[k].ov.hEvent = NULL;
			}
		}
		woutput_free_entry (idx);
	}
	woutput_unlock ();
	return release ? 1 : 2;
}

// Grep one stream's ring (which == -1 means both, stdout first) within the
// scan range [line, line+count) — count == 0 means "to the end", a negative
// line counts from the end. scratch must hold WINTEST_OUTPUT_CAP + 1 bytes.
// Fills res per stream: for `both`, the two results are concatenated by the
// caller — this fills res for the streams named. Hits carry both their line
// number (1-based over the kept content) and their byte offset.
// Returns the number of streams scanned, or -1 when pid is unknown.
int
wintest_output_grep (DWORD pid, const char* pat, int which, int64_t line, size_t count,
		     char* scratch, struct woutput_grep_result* res0,
		     struct woutput_grep_result* res1)
{
	size_t plen = strlen (pat);
	woutput_lock ();
	struct wintest_output* e = woutput_find (pid);
	if (!e) { woutput_unlock (); return -1; }
	int n = 0;
	for (int k = 0; k < 2; k++) {
		if (which >= 0 && which != k) continue;
		struct woutput_grep_result* res = k ? res1 : res0;
		woutput_grep_scan (&e->streams[k], pat, plen, line, count, scratch, res);
		n++;
	}
	woutput_unlock ();
	return n;
}

// The root pid an output entry is keyed by, for a pid the agent knows: exact
// match first (entries outlive their trees), else 0 — desktop.c's tree scan
// maps descendants before calling in here.
DWORD
wintest_output_root (DWORD pid)
{
	woutput_lock ();
	struct wintest_output* e = woutput_find (pid);
	DWORD root = e ? e->pid : 0;
	woutput_unlock ();
	return root;
}

bool
wintest_output_has (DWORD pid)
{
	woutput_lock ();
	bool has = woutput_find (pid) != NULL;
	woutput_unlock ();
	return has;
}

// Fill out[] with up to cap entries of the table's inventory (pid, seq,
// running, done, per-stream lines/total/kept/evicted) and return how many were
// filled — list_outputs' whole job. `running` is answered with OpenProcess
// outside the lock, per the never-wait-under-lock rule (stats_get's pattern).
size_t
wintest_output_list (struct wintest_output_entry* out, size_t cap)
{
	if (!out || !cap) return 0;
	size_t n = 0;
	woutput_lock ();
	size_t have = woutput_n < cap ? woutput_n : cap;
	for (size_t i = 0; i < have; i++) {
		struct wintest_output* e = &woutput[i];
		struct wintest_output_entry* o = &out[n++];
		o->pid = e->pid;
		o->seq = e->seq;
		o->done = e->done_tick != 0;
		o->running = false;		//NOTE: answered below, outside the lock
		for (int k = 0; k < 2; k++) {
			o->lines[k] = woutput_ring_count_lines (&e->streams[k]);
			o->total[k] = e->streams[k].total;
			o->kept[k] = e->streams[k].len;
			o->evicted[k] = e->streams[k].evicted;
			o->evicted_lines[k] = e->streams[k].evicted_lines;
		}
	}
	woutput_unlock ();
	for (size_t i = 0; i < n; i++) {
		HANDLE h = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, out[i].pid);
		if (h) {
			out[i].running = WaitForSingleObject (h, 0) != WAIT_OBJECT_0;
			CloseHandle (h);
		}
	}
	return n;
}

#endif	//NOTE: !WOUTPUT_TEST_INTERNALS — end of the public table API.
