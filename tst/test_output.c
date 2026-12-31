// Unit tests for output capture (output.c): the ring logic, the expiry and
// expedited-release predicates, the grep scan and the sanitizer — all pure over
// their structs, so none of this needs a process or a desktop. The pipe/reader
// machinery is exercised end-to-end by hand (smoke/echo.exe through wintest).

#include "wintest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

#define CHECK(cond)								\
	do {									\
		if (!(cond)) {							\
			fprintf (stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);	\
			fails++;							\
		}								\
	} while (0)

//NOTE: the ring/grep/sanitizer functions are file-local in output.c; the tests
// reach them through a test-only seam: output.c compiles its internals into a
// namespace this TU can see (WOUTPUT_TEST_INTERNALS), and the public table API
// is excluded here so the linked obj/src/output.o stays the single definition.
#define WOUTPUT_TEST_INTERNALS 1
#include "../src/output.c"

static struct wintest_output_stream
make_stream (void)
{
	struct wintest_output_stream s;
	memset (&s, 0, sizeof s);
	s.ring = malloc (WINTEST_OUTPUT_CAP);
	return s;
}

static void
test_ring_append_slice (void)
{
	struct wintest_output_stream s = make_stream ();
	CHECK (s.ring);
	const char* text = "hello world\n";
	woutput_ring_append (&s, (const uint8_t*) text, strlen (text));
	CHECK (s.len == strlen (text));
	CHECK (s.total == strlen (text));
	CHECK (s.evicted == 0);
	uint64_t from = 0, to = 0;
	size_t n = woutput_ring_slice (&s, 0, 0, &from, &to);
	CHECK (n == strlen (text));
	CHECK (from == 0 && to == strlen (text));
	char buf[64];
	//NOTE: head is the write cursor after the append (one past the last byte);
	//NOTE the bytes sit below it, wrapping when they crossed the ring's end.
	size_t start = s.head >= n ? s.head - n : WINTEST_OUTPUT_CAP + s.head - n;
	size_t first = WINTEST_OUTPUT_CAP - start;
	if (first > n) first = n;
	memcpy (buf, s.ring + start, first);
	if (n > first) memcpy (buf + first, s.ring, n - first);
	buf[n] = '\0';
	CHECK (!strcmp (buf, text));
	free (s.ring);
}

static void
test_ring_eviction (void)
{
	struct wintest_output_stream s = make_stream ();
	//NOTE: fill past the cap in chunks smaller than it: the head must drop and
	//NOTE total/evicted must account for every byte written.
	size_t chunk = 4096;
	//NOTE: a real chunk-sized buffer, not a short literal: the append reads
	//NOTE `chunk` bytes from it, and GCC's array-bounds pass flags a literal.
	static char chunkbuf[4096];
	memset (chunkbuf, 'x', sizeof chunkbuf);
	for (size_t i = 0; i < WINTEST_OUTPUT_CAP / chunk + 2; i++)
		woutput_ring_append (&s, (const uint8_t*) chunkbuf, chunk);
	CHECK (s.len == WINTEST_OUTPUT_CAP);
	CHECK (s.total > WINTEST_OUTPUT_CAP);
	CHECK (s.evicted == s.total - s.len);
	//NOTE: a slice from behind the head starts at the head and reports the drop.
	uint64_t from = 0, to = 0;
	size_t n = woutput_ring_slice (&s, 0, 100, &from, &to);
	CHECK (n == 100);
	CHECK (from == s.evicted);
	CHECK (to == s.evicted + 100);
	//NOTE: a slice past the end clamps to the end and is empty.
	n = woutput_ring_slice (&s, s.total + 5, 0, &from, &to);
	CHECK (n == 0 && from == s.total && to == s.total);
	free (s.ring);
}

// The byte pattern the integrity test fills the ring with: a function of the
// ABSOLUTE stream offset, so any clobbered or stale byte shows as a mismatch.
static unsigned char
ring_pattern (uint64_t abs)
{
	return (unsigned char) ((abs / 4096 * 7 + (abs % 4096) / 97) % 251);
}

//NOTE: the regression test for the eviction content bug (found 2026-12-31):
//NOTE the drop loop used to advance head before the new chunk was written, so
//NOTE kept bytes were clobbered and evicted ones read back. The old tests could
//NOTE not see it — uniform fill bytes and offset-only slice checks. This one
//NOTE fills with a per-offset pattern and compares the whole linear copy:
//NOTE aligned appends that wrap the ring, an unaligned drop, and one append
//NOTE larger than the entire ring.
static void
test_ring_content_integrity (void)
{
	struct wintest_output_stream s = make_stream ();
	CHECK (s.ring);
	char scratch[WINTEST_OUTPUT_CAP + 1];
	uint64_t written = 0;
	static char chunk[4096];
	for (size_t r = 0; r < WINTEST_OUTPUT_CAP / sizeof chunk + 4; r++) {
		for (size_t i = 0; i < sizeof chunk; i++)
			chunk[i] = (char) ring_pattern (written + i);
		woutput_ring_append (&s, (const uint8_t*) chunk, sizeof chunk);
		written += sizeof chunk;
	}
	//NOTE: an unaligned append: the drop lands mid-chunk, not on a boundary.
	size_t part = 137;
	for (size_t i = 0; i < part; i++)
		chunk[i] = (char) ring_pattern (written + i);
	woutput_ring_append (&s, (const uint8_t*) chunk, part);
	written += part;
	//NOTE: one append larger than the whole ring: only its tail is kept.
	static char big[WINTEST_OUTPUT_CAP + 4096];
	for (uint64_t i = 0; i < sizeof big; i++)
		big[i] = (char) ring_pattern (written + i);
	woutput_ring_append (&s, (const uint8_t*) big, sizeof big);
	written += sizeof big;
	CHECK (s.len == WINTEST_OUTPUT_CAP);
	CHECK (s.evicted == written - s.len);
	size_t len = woutput_ring_linear (&s, scratch);
	CHECK (len == s.len);
	size_t bad = 0;
	size_t first_bad = (size_t) -1;
	for (size_t i = 0; i < len; i++) {
		unsigned char want = ring_pattern (s.evicted + i);
		if ((unsigned char) scratch[i] != want) {
			if (bad == 0) first_bad = i;
			bad++;
		}
	}
	if (bad)
		fprintf (stderr, "  ring integrity: %lu bad byte(s), first at %lu\n",
			 (unsigned long) bad, (unsigned long) first_bad);
	CHECK (bad == 0);
	free (s.ring);
}

// The evicted-lines tally: every dropped byte's '\n' is a complete line the
// ring no longer holds. The oracle is an absolute copy of everything appended:
// after each append, evicted_lines must equal the newline count over
// [0, evicted) — which also pins that only dropped bytes count (a mid-line
// drop past the last '\n' adds nothing).
static uint64_t
nl_count (const char* p, size_t n)
{
	uint64_t nl = 0;
	for (size_t i = 0; i < n; i++)
		if (p[i] == '\n') nl++;
	return nl;
}

static void
test_ring_evicted_lines (void)
{
	struct wintest_output_stream s = make_stream ();
	CHECK (s.ring);
	//NOTE: the absolute stream the ring mirrors, for the oracle.
	static char all[3 * WINTEST_OUTPUT_CAP + 8192];
	size_t have = 0;
	// Phase 1: irregular-length lines ("abc..\n"), enough to rotate the ring
	// well past the cap — drops land mid-line, so complete terminators are
	// counted and a partial head line adds nothing.
	char line[104];
	for (int i = 0; i < 2400; i++) {
		size_t body = 1 + (i * 37) % 100;	//NOTE: 1..100, never repeating
		for (size_t j = 0; j < body; j++)
			line[j] = (char) ('a' + (i + j) % 26);
		line[body] = '\n';
		woutput_ring_append (&s, (const uint8_t*) line, body + 1);
		memcpy (all + have, line, body + 1);
		have += body + 1;
		CHECK (s.evicted_lines == nl_count (all, s.evicted));
	}
	CHECK (s.evicted != 0);		//NOTE: the rotation really started
	// Phase 2: one append larger than the whole ring. Its skipped prefix is
	// dropped without ever entering the ring: its newlines count exactly.
	static char big[WINTEST_OUTPUT_CAP + 5000];
	for (size_t i = 0; i < sizeof big; i++)
		big[i] = (i % 100 == 99) ? '\n' : 'x';	//NOTE: a '\n' every 100 bytes
	size_t skipped = sizeof big - WINTEST_OUTPUT_CAP;
	woutput_ring_append (&s, (const uint8_t*) big, sizeof big);
	memcpy (all + have, big, sizeof big);
	have += sizeof big;
	CHECK (s.evicted_lines == nl_count (all, s.evicted));
	// Phase 2b: the same oversized append into an empty ring — the eviction
	// loop drops nothing, so the tally is exactly the skipped prefix's
	// newlines (the over-cap branch on its own).
	struct wintest_output_stream s2 = make_stream ();
	CHECK (s2.ring);
	woutput_ring_append (&s2, (const uint8_t*) big, sizeof big);
	CHECK (s2.evicted == skipped);
	CHECK (s2.evicted_lines == nl_count (big, skipped));
	free (s2.ring);
	// Phase 3: a stream whose dropped bytes hold no terminator — the tally
	// must not move even as bytes are dropped.
	struct wintest_output_stream s3 = make_stream ();
	CHECK (s3.ring);
	char flat[512];
	memset (flat, 'q', sizeof flat);
	for (size_t i = 0; i < WINTEST_OUTPUT_CAP; i += sizeof flat)
		woutput_ring_append (&s3, (const uint8_t*) flat, sizeof flat);
	CHECK (s3.evicted == 0 && s3.evicted_lines == 0);
	woutput_ring_append (&s3, (const uint8_t*) flat, sizeof flat);
	CHECK (s3.evicted == sizeof flat);
	CHECK (s3.evicted_lines == 0);	//NOTE: dropped 'q's, no terminators lost
	free (s3.ring);
	free (s.ring);
}

static void
test_expired (void)
{
	struct wintest_output e;
	memset (&e, 0, sizeof e);
	//NOTE: a running entry never expires.
	CHECK (!woutput_expired (&e, 1000000, WINTEST_OUTPUT_KEEP_MS));
	e.done_tick = 5000;
	CHECK (!woutput_expired (&e, 5000 + WINTEST_OUTPUT_KEEP_MS - 1,
				 WINTEST_OUTPUT_KEEP_MS));
	CHECK (woutput_expired (&e, 5000 + WINTEST_OUTPUT_KEEP_MS, WINTEST_OUTPUT_KEEP_MS));
}

static void
test_cleared_empty (void)
{
	struct wintest_output e;
	memset (&e, 0, sizeof e);
	//NOTE: running: kept however empty the rings are.
	CHECK (!woutput_cleared_empty (&e));
	e.done_tick = 1;
	CHECK (woutput_cleared_empty (&e));		//NOTE: finished and both rings empty
	e.streams[WOUT_STDOUT].len = 3;
	CHECK (!woutput_cleared_empty (&e));		//NOTE: one stream still holds bytes
	e.streams[WOUT_STDOUT].len = 0;
	CHECK (woutput_cleared_empty (&e));		//NOTE: empty again: release
}

static void
test_grep_scan (void)
{
	struct wintest_output_stream s = make_stream ();
	char scratch[WINTEST_OUTPUT_CAP + 1];
	struct woutput_grep_result res;
	const char* text =
		"first line\n"
		"Error: device lost\n"
		"second line\r\n"
		"error: retrying\n"
		"last line no newline";
	woutput_ring_append (&s, (const uint8_t*) text, strlen (text));
	woutput_grep_scan (&s, "error", 5, 1, 0, scratch, &res);
	CHECK (res.nhits == 2);
	CHECK (res.more == 0);
	CHECK (!strcmp (res.hits[0].text, "Error: device lost"));
	CHECK (res.hits[0].off == strlen ("first line\n"));
	CHECK (res.hits[0].line == 2);		//NOTE: 1-based over the kept content
	CHECK (!strcmp (res.hits[1].text, "error: retrying"));
	CHECK (res.hits[1].line == 4);
	//NOTE: the \r of the CRLF line is trimmed and the match still lands.
	woutput_grep_scan (&s, "SECOND", 6, 1, 0, scratch, &res);
	CHECK (res.nhits == 1);
	CHECK (!strcmp (res.hits[0].text, "second line"));
	CHECK (res.hits[0].line == 3);
	//NOTE: a pattern with no hit.
	woutput_grep_scan (&s, "zzz", 3, 1, 0, scratch, &res);
	CHECK (res.nhits == 0 && res.more == 0);
	//NOTE: the final line without a newline counts when it matches.
	woutput_grep_scan (&s, "newline", 7, 1, 0, scratch, &res);
	CHECK (res.nhits == 1);
	CHECK (!strcmp (res.hits[0].text, "last line no newline"));
	CHECK (res.hits[0].line == 5);
	//NOTE: the scan range limits which lines are searched: "line" matches lines
	//NOTE 1, 3 and 5; the range 2..4 holds only line 3's.
	woutput_grep_scan (&s, "line", 4, 2, 3, scratch, &res);
	CHECK (res.nhits == 1);			//NOTE: line 3 only — not 1 or 5
	CHECK (res.hits[0].line == 3);
	CHECK (!strcmp (res.hits[0].text, "second line"));
	//NOTE: a range that excludes every match yields none.
	woutput_grep_scan (&s, "error", 5, 1, 1, scratch, &res);
	CHECK (res.nhits == 0);
	//NOTE: a negative start scans from the end: -2 is line 4 of 5.
	woutput_grep_scan (&s, "retrying", 8, -2, 0, scratch, &res);
	CHECK (res.nhits == 1);
	CHECK (res.hits[0].line == 4);
	free (s.ring);
}

static void
test_grep_cap (void)
{
	struct wintest_output_stream s = make_stream ();
	char scratch[WINTEST_OUTPUT_CAP + 1];
	struct woutput_grep_result res;
	//NOTE: more matching lines than the cap: hits stop at WOUTPUT_GREP_MAX and
	//NOTE the rest are counted in `more`.
	static char line[64];
	for (int i = 0; i < WOUTPUT_GREP_MAX + 10; i++) {
		int n = snprintf (line, sizeof line, "hit %d\n", i);
		woutput_ring_append (&s, (const uint8_t*) line, (size_t) n);
	}
	woutput_grep_scan (&s, "hit", 3, 1, 0, scratch, &res);
	CHECK (res.nhits == WOUTPUT_GREP_MAX);
	CHECK (res.more == 10);
	free (s.ring);
}

static void
test_line_range (void)
{
	//NOTE: the tools' default addressing space, pinned over a linear copy:
	//NOTE counting, 1-based ranges, negative-from-end, clamping, past-the-end.
	char lin[256];
	//NOTE: three terminated lines.
	const char* t3 = "alpha\nbeta\ngamma\n";
	memcpy (lin, t3, strlen (t3));
	CHECK (woutput_count_lines (lin, strlen (t3)) == 3);
	size_t start, end, nl;
	bool clamped;
	//NOTE: line 2 alone: "beta\n".
	CHECK (woutput_line_range (lin, strlen (t3), 2, 1, &start, &end, &nl, &clamped));
	CHECK (nl == 1 && !clamped);
	CHECK (end - start == strlen ("beta\n"));
	CHECK (!memcmp (lin + start, "beta\n", end - start));
	//NOTE: from line 2 to the end: "beta\ngamma\n".
	CHECK (woutput_line_range (lin, strlen (t3), 2, 0, &start, &end, &nl, &clamped));
	CHECK (nl == 2 && end - start == strlen ("beta\ngamma\n"));
	//NOTE: the last line, and a negative start from the end (-1 is the last).
	CHECK (woutput_line_range (lin, strlen (t3), 3, 0, &start, &end, &nl, &clamped));
	CHECK (nl == 1 && !memcmp (lin + start, "gamma\n", end - start));
	CHECK (woutput_line_range (lin, strlen (t3), -1, 0, &start, &end, &nl, &clamped));
	CHECK (nl == 1 && !memcmp (lin + start, "gamma\n", end - start));
	CHECK (woutput_line_range (lin, strlen (t3), -2, 1, &start, &end, &nl, &clamped));
	CHECK (nl == 1 && !memcmp (lin + start, "beta\n", end - start));
	//NOTE: a negative start behind the ring clamps to line 1 and says so.
	CHECK (woutput_line_range (lin, strlen (t3), -99, 0, &start, &end, &nl, &clamped));
	CHECK (clamped && start == 0 && nl == 3);
	//NOTE: past the end is not a range.
	CHECK (!woutput_line_range (lin, strlen (t3), 4, 0, &start, &end, &nl, &clamped));
	CHECK (!woutput_line_range (lin, strlen (t3), 99, 0, &start, &end, &nl, &clamped));
	//NOTE: an empty buffer has no lines at all.
	CHECK (woutput_count_lines (lin, 0) == 0);
	CHECK (!woutput_line_range (lin, 0, 1, 0, &start, &end, &nl, &clamped));
	//NOTE: a final line without a newline counts, and a count that runs past
	//NOTE the end stops at it.
	const char* t2 = "alpha\nbeta";
	memcpy (lin, t2, strlen (t2));
	CHECK (woutput_count_lines (lin, strlen (t2)) == 2);
	CHECK (woutput_line_range (lin, strlen (t2), 2, 5, &start, &end, &nl, &clamped));
	CHECK (nl == 1 && end - start == strlen ("beta"));
	CHECK (!memcmp (lin + start, "beta", end - start));
	CHECK (woutput_line_range (lin, strlen (t2), -1, 0, &start, &end, &nl, &clamped));
	CHECK (nl == 1 && !memcmp (lin + start, "beta", end - start));
	//NOTE: CRLF lines count like any other; the \r is content here (the grep
	//NOTE scan trims it for matching, the range walk does not need to).
	const char* tcrlf = "one\r\ntwo\r\n";
	memcpy (lin, tcrlf, strlen (tcrlf));
	CHECK (woutput_count_lines (lin, strlen (tcrlf)) == 2);
	CHECK (woutput_line_range (lin, strlen (tcrlf), 1, 1, &start, &end, &nl, &clamped));
	CHECK (nl == 1 && end - start == strlen ("one\r\n"));
	//NOTE: the tail formula the bytes-mode `tail` uses over a wrapped ring:
	//NOTE off = max(evicted, total - n) slices exactly the newest n bytes.
	struct wintest_output_stream s = make_stream ();
	static char chunk[8192];
	memset (chunk, 'x', sizeof chunk);
	for (int i = 0; i < 10; i++)
		woutput_ring_append (&s, (const uint8_t*) chunk, sizeof chunk);
	CHECK (s.evicted > 0);
	uint64_t from = 0, to = 0;
	size_t n = woutput_ring_slice (&s, s.total - 100, 0, &from, &to);
	CHECK (n == 100 && from == s.total - 100);
	//NOTE: a tail bigger than the ring: the offset behind the head clamps to the
	//NOTE head, so the slice is the whole ring (the tool clamps roff into the
	//NOTE kept space the same way before slicing). NOTE the unsigned wrap: the
	//NOTE request is "total - 2*cap", which underflows — clamp it like the tool
	//NOTE does, on the request itself, not after the underflow.
	uint64_t big = s.total > (WINTEST_OUTPUT_CAP * 2)
		       ? s.total - (WINTEST_OUTPUT_CAP * 2) : 0;
	uint64_t roff = big < s.evicted ? s.evicted : big;
	n = woutput_ring_slice (&s, roff, 0, &from, &to);
	CHECK (n == s.len && from == s.evicted && to == s.total);
	free (s.ring);
}

static void
test_sanitize (void)
{
	char out[64];
	//NOTE: valid UTF-8 passes through untouched.
	const char* ok = "héllo wörld ✓\n";
	CHECK (woutput_sanitize_b ((const uint8_t*) ok, strlen (ok), out, sizeof out)
		== strlen (ok));
	CHECK (!strcmp (out, ok));
	//NOTE: a NUL byte becomes U+FFFD (ef bf bd). The expected bytes are spelled
	//NOTE as an array, not a string literal: "\xbdb" would read as one
	//NOTE out-of-range hex escape and silently change the expectation. The array
	//NOTE carries its own terminator so the length is exact.
	static const char want_nul[] = { 'a', (char) 0xEF, (char) 0xBF, (char) 0xBD, 'b', '\0' };
	const uint8_t nul[] = { 'a', 0x00, 'b' };
	woutput_sanitize_b (nul, sizeof nul, out, sizeof out);
	CHECK (!memcmp (out, want_nul, sizeof want_nul));
	//NOTE: a truncated multibyte sequence at the end becomes one U+FFFD.
	static const char want_trunc[] = { 'a', (char) 0xEF, (char) 0xBF, (char) 0xBD, '\0' };
	const uint8_t trunc[] = { 'a', (uint8_t) 0xC3 };
	woutput_sanitize_b (trunc, sizeof trunc, out, sizeof out);
	CHECK (!memcmp (out, want_trunc, sizeof want_trunc));
	//NOTE: a stray continuation byte is invalid too — one U+FFFD for the byte.
	const uint8_t stray[] = { 'a', (uint8_t) 0x80, 'b' };
	woutput_sanitize_b (stray, sizeof stray, out, sizeof out);
	CHECK (!memcmp (out, want_nul, sizeof want_nul));
	//NOTE: a surrogate encoded as UTF-8 is invalid: each of its three bytes is
	//NOTE rejected on its own, so it becomes three U+FFFD (the decoder reports
	//NOTE one bad byte at a time for well-formed-but-invalid sequences).
	const uint8_t surr[] = { (uint8_t) 0xED, (uint8_t) 0xA0, (uint8_t) 0x80 };
	woutput_sanitize_b (surr, sizeof surr, out, sizeof out);
	CHECK (!strcmp (out, "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"));
}

int
main (void)
{
	test_ring_append_slice ();
	test_ring_eviction ();
	test_ring_content_integrity ();
	test_ring_evicted_lines ();
	test_expired ();
	test_cleared_empty ();
	test_grep_scan ();
	test_grep_cap ();
	test_line_range ();
	test_sanitize ();
	if (fails) {
		fprintf (stderr, "test_output: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_output: OK\n");
	return 0;
}
