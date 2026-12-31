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
	for (size_t i = 0; i < WINTEST_OUTPUT_CAP / chunk + 2; i++)
		woutput_ring_append (&s, (const uint8_t*) "x", chunk);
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
	woutput_grep_scan (&s, "error", 5, scratch, &res);
	CHECK (res.nhits == 2);
	CHECK (res.more == 0);
	CHECK (!strcmp (res.hits[0].text, "Error: device lost"));
	CHECK (res.hits[0].off == strlen ("first line\n"));
	CHECK (!strcmp (res.hits[1].text, "error: retrying"));
	//NOTE: the \r of the CRLF line is trimmed and the match still lands.
	woutput_grep_scan (&s, "SECOND", 6, scratch, &res);
	CHECK (res.nhits == 1);
	CHECK (!strcmp (res.hits[0].text, "second line"));
	//NOTE: a pattern with no hit.
	woutput_grep_scan (&s, "zzz", 3, scratch, &res);
	CHECK (res.nhits == 0 && res.more == 0);
	//NOTE: the final line without a newline counts when it matches.
	woutput_grep_scan (&s, "newline", 7, scratch, &res);
	CHECK (res.nhits == 1);
	CHECK (!strcmp (res.hits[0].text, "last line no newline"));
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
	woutput_grep_scan (&s, "hit", 3, scratch, &res);
	CHECK (res.nhits == WOUTPUT_GREP_MAX);
	CHECK (res.more == 10);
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
	test_expired ();
	test_cleared_empty ();
	test_grep_scan ();
	test_grep_cap ();
	test_sanitize ();
	if (fails) {
		fprintf (stderr, "test_output: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_output: OK\n");
	return 0;
}
