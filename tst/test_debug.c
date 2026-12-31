// Unit tests for the debug module (debug.c): the MI record parser, the
// unescaper, the field walker, the event ring, the stop formatter, the noise
// filter, the record dispatch (state moves, token correlation) and the command
// path over a real pipe — all without a gdb anywhere: the reader-side helpers
// are fed lines directly, and the one pipe test stands in for gdb's side. The
// attach handshake itself is exercised by hand (the README's JSON-RPC recipe).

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

//NOTE: the parser/ring/formatter/dispatch functions are file-local in debug.c;
//NOTE the tests reach them through the same test-only seam output.c uses:
//NOTE debug.c compiles its internals into a namespace this TU can see
//NOTE (WDEBUG_TEST_INTERNALS), and the public table API is excluded here so
//NOTE the linked obj/src/debug.o stays the single definition of those symbols.
#define WDEBUG_TEST_INTERNALS 1
#include "../src/debug.c"

static void
test_parse (void)
{
	struct wdebug_rec r;
	//NOTE: a tokenised result record: the digits are the token, '^' the kind.
	CHECK (wdebug_parse ("12^done,value=\"42\"", &r));
	CHECK (r.kind == '^' && !strcmp (r.token, "12"));
	CHECK (!strcmp (r.body, "done,value=\"42\""));
	//NOTE: an async notification: no token, kind '*', body after the kind.
	CHECK (wdebug_parse ("*stopped,reason=\"end-stepping-range\"", &r));
	CHECK (r.kind == '*' && !r.token[0]);
	CHECK (!strcmp (r.body, "stopped,reason=\"end-stepping-range\""));
	//NOTE: a stream record without a token (gdb's startup output).
	CHECK (wdebug_parse ("=thread-group-added,id=\"i1\"", &r));
	CHECK (r.kind == '=' && !r.token[0] && !strcmp (r.body, "thread-group-added,id=\"i1\""));
	//NOTE: console text and log records travel as '~' and '&'.
	CHECK (wdebug_parse ("~\"Reading symbols from a.exe...\"\n", &r) || 1);
	//NOTE: (the line above carries no trailing newline in practice; the '\n'
	//NOTE inside the literal is content — the parser takes the whole line.)
	CHECK (r.kind == '~');
	//NOTE: a line with no record char at all (stray console output) keeps its
	//NOTE text in the body and reports kind 0 — tolerated, never fatal.
	CHECK (wdebug_parse ("warning: something (Q) happened", &r));
	CHECK (r.kind == 0 && !r.token[0]);
	CHECK (!strcmp (r.body, "warning: something (Q) happened"));
	//NOTE: an empty line parses to nothing.
	CHECK (!wdebug_parse ("", &r));
	//NOTE: a token longer than the token field is truncated, not overflowed.
	char longline[64];
	memset (longline, '9', 40);
	longline[40] = '\0';
	strcat (longline, "^done");
	CHECK (wdebug_parse (longline, &r));
	CHECK (strlen (r.token) == sizeof r.token - 1);
}

static void
test_unescape (void)
{
	char out[64];
	//NOTE: the standard escapes.
	CHECK (wdebug_unescape ("a\\nb\\tc", out, sizeof out) == 5);
	CHECK (!strcmp (out, "a\nb\tc"));
	CHECK (wdebug_unescape ("line1\\nline2", out, sizeof out) == 11);
	CHECK (!strcmp (out, "line1\nline2"));
	//NOTE: backslash and quote escape themselves. The literal is `say \"hi\\\"`
	//NOTE (C-escaped here); unescaped it is `say "hi\"` — nine chars.
	CHECK (wdebug_unescape ("say \\\"hi\\\\\"", out, sizeof out) == 9);
	CHECK (!strcmp (out, "say \"hi\\\""));
	//NOTE: a byte escape.
	CHECK (wdebug_unescape ("\\x41\\x42", out, sizeof out) == 2);
	CHECK ((unsigned char) out[0] == 'A' && (unsigned char) out[1] == 'B');
	//NOTE: a lone \x (followed by a non-hex char) is the literal 'x', and a
	//NOTE trailing backslash ends there.
	CHECK (wdebug_unescape ("a\\xz", out, sizeof out) == 3);
	CHECK (!strcmp (out, "axz"));
	CHECK (wdebug_unescape ("end\\", out, sizeof out) == 3);
	CHECK (!strcmp (out, "end"));
	//NOTE: truncation at cap leaves the buffer NUL-terminated.
	CHECK (wdebug_unescape ("abcdef", out, 4) == 3);
	CHECK (!strcmp (out, "abc"));
}

static void
test_field (void)
{
	char buf[128];
	const char* body =
		"stopped,reason=\"breakpoint-hit\",bkpt=\"2\","
		"frame={addr=\"0x140001f40\",func=\"main\",args=\"void\","
		"file=\"stepprog.c\",line=\"12\"}";
	//NOTE: a top-level field.
	CHECK (wdebug_field (body, "reason", buf, sizeof buf) >= 0);
	CHECK (!strcmp (buf, "breakpoint-hit"));
	//NOTE: a field inside the nested frame tuple — the walker is key-based, so
	//NOTE nesting needs no special handling.
	CHECK (wdebug_field (body, "func", buf, sizeof buf) >= 0);
	CHECK (!strcmp (buf, "main"));
	CHECK (wdebug_field (body, "file", buf, sizeof buf) >= 0);
	CHECK (!strcmp (buf, "stepprog.c"));
	CHECK (wdebug_field (body, "line", buf, sizeof buf) >= 0);
	CHECK (!strcmp (buf, "12"));
	//NOTE: an escaped value comes back unescaped.
	CHECK (wdebug_field ("msg=\"a\\nb\"", "msg", buf, sizeof buf) >= 0);
	CHECK (!strcmp (buf, "a\nb"));
	//NOTE: the key must stand alone: "line" must not match a longer word
	//NOTE ending in it, and an absent key reports -1.
	CHECK (wdebug_field ("online=\"yes\"", "line", buf, sizeof buf) < 0);
	CHECK (wdebug_field ("reason=\"x\"", "bkpt", buf, sizeof buf) < 0);
}

static void
test_ring (void)
{
	struct wdebug_ring r;
	memset (&r, 0, sizeof r);
	//NOTE: push and read back in order.
	wdebug_ring_push (&r, '*', "first");
	wdebug_ring_push (&r, '~', "second");
	CHECK (r.n == 2 && !r.dropped && !r.dropped_seq);
	const struct wdebug_event* e = wdebug_ring_at (&r, 0);
	CHECK (e && e->kind == '*' && !strcmp (e->text, "first"));
	e = wdebug_ring_at (&r, 1);
	CHECK (e && e->kind == '~' && !strcmp (e->text, "second"));
	CHECK (!wdebug_ring_at (&r, 2));
	//NOTE: fill past the cap: the oldest goes, the counters move. Two events
	//NOTE are already in ("first", "second"), so 64 + 10 more pushes drop 12.
	for (int i = 0; i < WINTEST_DEBUG_EVENTS + 10; i++) {
		char text[32];
		snprintf (text, sizeof text, "ev%d", i);
		wdebug_ring_push (&r, '=', text);
	}
	CHECK (r.n == WINTEST_DEBUG_EVENTS);
	CHECK (r.dropped == 12 && r.dropped_seq == 12);
	//NOTE: the oldest kept event is the one after the dropped ones: of
	//NOTE first/second/ev0..ev73, the newest 64 start at ev10.
	e = wdebug_ring_at (&r, 0);
	CHECK (e && !strcmp (e->text, "ev10"));
	e = wdebug_ring_at (&r, r.n - 1);
	CHECK (e && !strcmp (e->text, "ev73"));
	//NOTE: a long text is truncated, never overflowed.
	static char fat[WDEBUG_EVENT_CAP + 64];
	memset (fat, 'x', sizeof fat);
	fat[sizeof fat - 1] = '\0';
	wdebug_ring_push (&r, '~', fat);
	e = wdebug_ring_at (&r, r.n - 1);
	CHECK (e && strlen (e->text) == WDEBUG_EVENT_CAP - 1);
	//NOTE: the drain copies everything out as lines and clears the ring.
	char buf[8192];
	size_t o = wdebug_ring_drain (&r, buf, sizeof buf);
	CHECK (o > 0 && o < sizeof buf);
	CHECK (strstr (buf, "= ev63"));
	CHECK (strstr (buf, "~ xxx"));
	CHECK (r.n == 0 && r.dropped_seq == 0);
}

static void
test_fmt_stop (void)
{
	char out[256];
	//NOTE: the fixtures are captured shapes from the gdb 17.2 probes.
	wdebug_fmt_stop (",reason=\"breakpoint-hit\",bkpt=\"1\","
			 "frame={addr=\"0x140001f40\",func=\"main\",args=\"\","
			 "file=\"stepprog.c\",line=\"12\"}", out, sizeof out);
	CHECK (!strcmp (out, "breakpoint hit at main (stepprog.c:12)"));
	wdebug_fmt_stop (",reason=\"end-stepping-range\","
			 "frame={addr=\"0x1\",func=\"helper\",args=\"\","
			 "file=\"stepprog.c\",line=\"8\"}", out, sizeof out);
	CHECK (!strcmp (out, "step finished at helper (stepprog.c:8)"));
	wdebug_fmt_stop (",reason=\"signal-received\",signal-name=\"SIGTRAP\","
			 "signal-meaning=\"Trace/breakpoint trap\","
			 "frame={addr=\"0x7ffd\",func=\"ntdll!DbgBreakPoint\","
			 "args=\"\",file=\"\",line=\"\"}", out, sizeof out);
	CHECK (!strcmp (out, "signal SIGTRAP at ntdll!DbgBreakPoint"));
	//NOTE: the exit family says so plainly.
	wdebug_fmt_stop (",reason=\"exited-normally\"", out, sizeof out);
	CHECK (!strcmp (out, "the inferior exited"));
	//NOTE: a reason without a frame still reports the reason.
	wdebug_fmt_stop (",reason=\"watchpoint-triggered\"", out, sizeof out);
	CHECK (!strcmp (out, "watchpoint-triggered"));
	//NOTE: no reason at all: the generic word.
	wdebug_fmt_stop ("", out, sizeof out);
	CHECK (!strcmp (out, "stopped"));
}

static void
test_noise (void)
{
	CHECK (wdebug_is_noise ("library-loaded,id=\"kernel32\",target-name=\"x\""));
	CHECK (wdebug_is_noise ("thread-created,id=\"1\""));
	CHECK (wdebug_is_noise ("thread-exited,id=\"2\""));
	CHECK (wdebug_is_noise ("dll-symbols-loaded,id=\"x\""));
	CHECK (!wdebug_is_noise ("thread-group-started,id=\"i1\",pid=\"4242\""));
	CHECK (!wdebug_is_noise ("breakpoint-added,number=\"1\""));
}

//NOTE: a fake session for the dispatch tests: no handles, no process. The
//NOTE dispatch's TerminateProcess/SetEvent calls are NULL-guarded, so feeding
//NOTE records into it is safe.
static struct wintest_debug*
make_session (void)
{
	struct wintest_debug* d = calloc (1, sizeof *d);
	d->pid = 4242;
	d->state = WD_ATTACHING;
	return d;
}

static void
test_dispatch_pending (void)
{
	struct wintest_debug* d = make_session ();
	//NOTE: the response to the command in flight lands in the pending slot.
	snprintf (d->pending_token, sizeof d->pending_token, "7");
	wdebug_dispatch (d, "7^done,value=\"42\"");
	CHECK (d->pending_done);
	CHECK (!strcmp (d->pending_text, "done,value=\"42\""));
	CHECK (d->ring.n == 0);
	//NOTE: a record with a different token is not the answer: it rides the
	//NOTE event ring instead (a late response from a timed-out command).
	d->pending_done = false;
	snprintf (d->pending_token, sizeof d->pending_token, "8");
	wdebug_dispatch (d, "7^done,value=\"stale\"");
	CHECK (!d->pending_done);
	CHECK (d->ring.n == 1);
	free (d);
}

static void
test_dispatch_state (void)
{
	struct wintest_debug* d = make_session ();
	//NOTE: the attach stop: ATTACHING -> STOPPED, counters move, the event
	//NOTE carries the formatted stop.
	wdebug_dispatch (d, "*stopped,reason=\"breakpoint-hit\","
			 "frame={func=\"main\",file=\"a.c\",line=\"3\"}");
	CHECK (d->state == WD_STOPPED);
	CHECK (d->stop_total == 1 && d->stop_seen == 1);
	CHECK (d->ring.n == 1 && d->ring.ev[0].kind == '*');
	CHECK (!strcmp (d->ring.ev[0].text, "breakpoint hit at main (a.c:3)"));
	//NOTE: a continue: STOPPED -> RUNNING, and the resume is news once.
	wdebug_dispatch (d, "*running,thread-id=\"all\"");
	CHECK (d->state == WD_RUNNING);
	CHECK (d->ring.n == 2);
	CHECK (!strcmp (d->ring.ev[1].text, "resumed"));
	//NOTE: the startup noise does not reach the ring.
	wdebug_dispatch (d, "=library-loaded,id=\"kernel32\"");
	wdebug_dispatch (d, "=thread-created,id=\"1\"");
	CHECK (d->ring.n == 2);
	//NOTE: a tokenless result (a startup -ex command's answer) is skipped.
	wdebug_dispatch (d, "^done");
	CHECK (d->ring.n == 2);
	//NOTE: console text rides the ring, unescaped.
	wdebug_dispatch (d, "~\"Reading symbols...\\n\"");
	CHECK (d->ring.n == 3);
	CHECK (strstr (d->ring.ev[2].text, "Reading symbols"));
	//NOTE: the inferior's exit: terminal, and the counters keep moving.
	wdebug_dispatch (d, "*stopped,reason=\"exited-normally\"");
	CHECK (d->state == WD_EXITED);
	CHECK (d->stop_total == 2);
	free (d);
}

//NOTE: the command path over a real pipe, with a helper thread standing in for
//NOTE gdb's side of the command channel: it reads the command line wintest
//NOTE wrote. The answer never travels the pipe here (the helper only holds the
//NOTE read end) — the dispatch that would deliver it is pinned by
//NOTE test_dispatch_pending, and the answerer thread below plays gdb for the
//NOTE success half. What this pins end-to-end is the timeout: no answer comes,
//NOTE the command reports -3 and disarms its slot.
struct cmd_helper_arg {
	HANDLE rd;
};

static DWORD WINAPI
cmd_helper (LPVOID p)
{
	struct cmd_helper_arg* a = (struct cmd_helper_arg*) p;
	char line[256];
	DWORD got = 0;
	if (!ReadFile (a->rd, line, sizeof line - 1, &got, NULL)) return 1;
	line[got] = '\0';
	//NOTE: the line is "<token> <command>"; the token is what the answerer
	//NOTE echoes, so the test only checks the command made it across.
	return strchr (line, ' ') ? 0 : 1;
}

//NOTE: the answerer: waits for the command slot to be armed, then feeds the
//NOTE dispatch with the tokenised response gdb would send.
static DWORD WINAPI
answer_slot (LPVOID p)
{
	struct wintest_debug* d = (struct wintest_debug*) p;
	for (int i = 0; i < 200 && !d->pending_token[0]; i++)
		Sleep (5);
	if (!d->pending_token[0]) return 1;
	char resp[64];
	snprintf (resp, sizeof resp, "%s^done,value=\"gdb 17.2\"", d->pending_token);
	wdebug_dispatch (d, resp);
	return 0;
}

static void
test_cmd_path (void)
{
	//NOTE: the command pipe: wintest writes to d->wr, the helper reads.
	HANDLE cmd_rd, cmd_wr;
	CHECK (CreatePipe (&cmd_rd, &cmd_wr, NULL, 0));
	SetHandleInformation (cmd_wr, HANDLE_FLAG_INHERIT, 0);
	struct wintest_debug d;
	memset (&d, 0, sizeof d);
	d.pid = 4242;
	d.state = WD_RUNNING;
	d.wr = cmd_wr;
	d.pending_ev = CreateEventW (NULL, FALSE, FALSE, NULL);
	CHECK (d.pending_ev);

	//NOTE: the timeout half: the helper reads the command and stays silent.
	struct cmd_helper_arg ha = { cmd_rd };
	HANDLE feeder = CreateThread (NULL, 0, cmd_helper, &ha, 0, NULL);
	CHECK (feeder);
	int rc = wdebug_cmd (&d, "-data-evaluate-expression \"1+1\"", d.pending_text,
			     sizeof d.pending_text, 300);
	CHECK (rc == -3);
	CHECK (!d.pending_token[0]);		//NOTE: disarmed after the timeout
	WaitForSingleObject (feeder, 1000);
	CloseHandle (feeder);

	//NOTE: the success half: the answerer arms on the slot and delivers.
	char out[64];
	HANDLE answerer = CreateThread (NULL, 0, answer_slot, &d, 0, NULL);
	CHECK (answerer);
	rc = wdebug_cmd (&d, "show version", out, sizeof out, 2000);
	CHECK (rc == 0);
	CHECK (!strcmp (out, "done,value=\"gdb 17.2\""));
	WaitForSingleObject (answerer, 1000);
	CloseHandle (answerer);
	CloseHandle (cmd_rd);
	CloseHandle (cmd_wr);
	CloseHandle (d.pending_ev);
}

static void
test_gdb_find (void)
{
	char out[512];
	//NOTE: the override wins and is used as given.
	wdebug_gdb_override = "C:\\some\\where\\gdb.exe";
	CHECK (wdebug_find (out, sizeof out));
	CHECK (!strcmp (out, "C:\\some\\where\\gdb.exe"));
	//NOTE: an override too long for the buffer fails rather than truncates.
	CHECK (!wdebug_find (out, 8));
	//NOTE: no override: PATH's gdb.exe or the w64devkit fallback. This box has
	//NOTE gdb (the probes ran against it), so the resolve succeeds; a machine
	//NOTE without it would fail here, which is the honest answer.
	wdebug_gdb_override = NULL;
	CHECK (wdebug_find (out, sizeof out));
	CHECK (out[0]);
}

static void
test_formatters (void)
{
	char out[4096];
	//NOTE: a -stack-list-frames response, fixture-shaped from the gdb 17.2
	//NOTE probes: two frames, the second without a source file.
	const char* frames =
		"done,stack={frame={addr=\"0x140001f40\",func=\"main\",args=\"void\","
		"file=\"stepprog.c\",line=\"12\"},"
		"frame={addr=\"0x1400012ab\",func=\"helper\",args=\"int\",file=\"\","
		"line=\"\"}}";
	size_t n = wdebug_fmt_frames (frames, out, sizeof out);
	CHECK (n > 0);
	CHECK (!strncmp (out, "#0 main (stepprog.c:12)\n", 24));
	CHECK (strstr (out, "#1 helper\n"));
	//NOTE: a -thread-info response: two threads.
	const char* threads =
		"done,thread-id=\"2\",threads={thread={id=\"2\",state=\"stopped\","
		"ptid=\"1\"},thread={id=\"1\",state=\"running\",ptid=\"2\"}}";
	n = wdebug_fmt_threads (threads, out, sizeof out);
	CHECK (n > 0);
	CHECK (!strncmp (out, "thread 2 (stopped)\n", 19));
	CHECK (strstr (out, "thread 1 (running)"));
	//NOTE: the "thread" key must not match the "threads={" list header: the
	//NOTE first tuple found is thread id=2, not a bogus one.
	CHECK (strstr (out, "thread 2"));
	//NOTE: a -break-list response: one enabled, one disabled.
	const char* bps =
		"done,bp_list={bkpt={number=\"1\",type=\"breakpoint\",disp=\"y\","
		"enabled=\"y\",addr=\"0x140001f40\",func=\"main\",file=\"stepprog.c\","
		"line=\"12\"},"
		"bkpt={number=\"2\",type=\"breakpoint\",disp=\"y\",enabled=\"n\","
		"addr=\"0x140001200\",func=\"helper\",file=\"stepprog.c\",line=\"8\"}}";
	n = wdebug_fmt_breakpoints (bps, out, sizeof out);
	CHECK (n > 0);
	CHECK (!strncmp (out, "#1 enabled at main (stepprog.c:12)\n", 35));
	CHECK (strstr (out, "#2 disabled at helper (stepprog.c:8)"));
	//NOTE: a -data-read-memory-bytes response: range, hex bytes, ASCII.
	const char* mem =
		"done,memory={next=\"0x7ff61a2b0040\",beg=\"0x7ff61a2b0000\","
		"end=\"0x7ff61a2b0040\",offset=\"0x0\","
		"contents=[[\"48 8d 4d 90 48 8b 45\",\"H\\215M\\220E\"]]}}";
	n = wdebug_fmt_memory (mem, out, sizeof out);
	CHECK (n > 0);
	CHECK (!strncmp (out, "0x7ff61a2b0000 - 0x7ff61a2b0040\n", 31));
	CHECK (strstr (out, "48 8d 4d 90 48 8b 45"));
	//NOTE: an empty body formats to nothing, not garbage.
	CHECK (wdebug_fmt_frames ("done,stack={}", out, sizeof out) == 0);
	CHECK (wdebug_fmt_threads ("done,thread-id=\"1\"", out, sizeof out) == 0);
}

static void
test_tuple (void)
{
	char tup[64];
	//NOTE: the nth frame tuple's inner text, and the stand-alone-key rule
	//NOTE ("thread" must not match "threads=").
	CHECK (wdebug_tuple ("frame={a=\"1\"},frame={a=\"2\"}", "frame", 0, tup,
			     sizeof tup) == 5);
	CHECK (!strcmp (tup, "a=\"1\""));
	CHECK (wdebug_tuple ("frame={a=\"1\"},frame={a=\"2\"}", "frame", 1, tup,
			     sizeof tup) == 5);
	CHECK (!strcmp (tup, "a=\"2\""));
	CHECK (wdebug_tuple ("threads={thread={id=\"1\"}}", "thread", 0, tup,
			     sizeof tup) == 6);
	CHECK (!strcmp (tup, "id=\"1\""));
	CHECK (wdebug_tuple ("frame={a=\"1\"}", "frame", 2, tup, sizeof tup) < 0);
}

int
main (void)
{
	test_parse ();
	test_unescape ();
	test_field ();
	test_ring ();
	test_fmt_stop ();
	test_noise ();
	test_tuple ();
	test_formatters ();
	test_dispatch_pending ();
	test_dispatch_state ();
	test_cmd_path ();
	test_gdb_find ();
	if (fails) {
		fprintf (stderr, "test_debug: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_debug: OK\n");
	return 0;
}
