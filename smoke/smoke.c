// smoke.c — interactive end-to-end driver for the wintest MCP server.
//
// Starts the server as a child process, speaks newline-delimited JSON-RPC
// over its stdin/stdout, and exercises the whole tool surface:
// launch, wait_for_window, list_windows, screenshot (decodes the PNG and
// checks its dimensions), describe_window, type_text, mouse_click,
// capture_start/capture_stop/capture_frame, set_window_rect, close_window
// and shutdown. Exits nonzero on the first failed check; the server is
// terminated if it misbehaves.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <getopt.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>


//
//	logging and failure
//

static HANDLE g_srv = NULL;	// the server process, for cleanup on failure
static bool g_done = false;	// the session finished; the watchdog stands down


//NOTE: if a tool call wedges the server, the driver would block in ReadFile
//NOTE: forever; this watchdog kills the server after a while so the blocked
//NOTE: ReadFile fails and the log shows the last step that completed.
static DWORD WINAPI
watchdog (void* arg)
{
	(void) arg;
	Sleep (60000);
	if (g_done) return 0;
	fprintf (stderr, "smoke: WATCHDOG: no progress for 60s; killing the server\n");
	fflush (stderr);
	if (g_srv) TerminateProcess (g_srv, 1);
	return 0;
}


static void
note (const char* fmt, ...)
{
	va_list ap;
	fprintf (stdout, "smoke: ");
	va_start (ap, fmt);
	vfprintf (stdout, fmt, ap);
	va_end (ap);
	fputc ('\n', stdout);
	fflush (stdout);
}


static void
die (const char* fmt, ...) __attribute__ ((noreturn, format (printf, 1, 2)));

static void
die (const char* fmt, ...)
{
	fflush (stdout);
	va_list ap;
	fprintf (stderr, "smoke: FAILED: ");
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


// Two-pass asprintf; MinGW's stdio has no portable asprintf.
static char*
xfmt (const char* fmt, ...)
{
	va_list ap;
	va_start (ap, fmt);
	va_list cp;
	va_copy (cp, ap);
	int n = vsnprintf (NULL, 0, fmt, cp);
	va_end (cp);
	if (n < 0) die ("vsnprintf sizing failed");
	char* buf = xmalloc ((size_t) n + 1);
	vsnprintf (buf, (size_t) n + 1, fmt, ap);
	va_end (ap);
	return buf;
}


//
//	JSON-RPC over the server's stdio pipes
//

struct sess {
	HANDLE to_srv;		// server's stdin
	HANDLE from_srv;	// server's stdout
	long id;
};

//NOTE: a capture response carries every frame base64-inlined, so lines can
//NOTE: reach tens of megabytes; grow the buffer and cap at 256 MiB.
#define LINE_CAP	((size_t) 256 << 20)

static char*
recv_line (struct sess* s)
{
	size_t cap = 64 << 10;
	size_t len = 0;
	char* buf = xmalloc (cap);
	for (;;) {
		if (len + 1 >= cap) {
			if (cap >= LINE_CAP)
				die ("response line exceeds %llu MiB",
				     (unsigned long long) (LINE_CAP >> 20));
			cap *= 2;
			buf = realloc (buf, cap);
			if (!buf) die ("out of memory");
		}
		DWORD got = 0;
		if (!ReadFile (s->from_srv, buf + len, (DWORD) (cap - len - 1), &got, NULL))
			die ("ReadFile failed (err %lu)", (unsigned long) GetLastError ());
		if (!got) {
			free (buf);
			return NULL;	// server closed stdout
		}
		len += got;
		buf[len] = '\0';
		if (got && buf[len - 1] == '\n') break;
	}
	// the loop only returns on a '\n' terminator; strip it
	if (len && buf[len - 1] == '\n') buf[len - 1] = '\0';
	return buf;
}


static void
send_line (struct sess* s, const char* line)
{
	//NOTE: the callers pass bare JSON; the wire framing is newline-delimited,
	//NOTE: so append the '\n' here. mcpc's framer fires on the closing '}' and
	//NOTE: then treats a stray NUL as line junk that swallows every later line.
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


// Send a request and return the response line; NULL means the server died.
static char*
rpc (struct sess* s, const char* method, const char* params)
{
	char* req = params
		 ? xfmt ("{\"jsonrpc\":\"2.0\",\"id\":%ld,\"method\":\"%s\",\"params\":%s}",
			 s->id++, method, params)
		 : xfmt ("{\"jsonrpc\":\"2.0\",\"id\":%ld,\"method\":\"%s\"}", s->id++, method);
	note ("-> %s", method);
	fflush (stdout);
	send_line (s, req);
	free (req);
	char* resp = recv_line (s);
	note ("<- %s (%s)", method, resp ? "ok" : "EOF");
	return resp;
}


// Call a tool and return its response line, dying on a protocol-level error.
static char*
call_tool (struct sess* s, const char* name, const char* args)
{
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


//
//	extraction helpers over the raw response text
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


static bool
find_rect (const char* hay, int* x, int* y, int* w, int* h)
{
	const char* p = strstr (hay, "rect=");
	if (!p) return false;
	return sscanf (p + 5, "%d,%d %dx%d", x, y, w, h) == 4;
}


// The frame line states the exact PNG size: "frame 1/1: 246x219 image, ...".
static bool
find_frame_dims (const char* hay, int* w, int* h)
{
	const char* p = strstr (hay, "frame ");
	if (!p) return false;
	return sscanf (p, "frame %*d/%*d: %dx%d", w, h) == 2;
}


// The manifest line states it as "image WxH": capture_frame's frame header.
static bool
find_img_dims (const char* hay, int* w, int* h)
{
	const char* p = strstr (hay, "image ");
	if (!p) return false;
	return sscanf (p, "image %dx%d", w, h) == 2;
}


//
//	base64 decode and PNG checks
//

static ssize_t
b64_decode (const char* in, size_t inlen, uint8_t* out, size_t outcap)
{
	static int8_t rev[256];
	static bool init = false;
	if (!init) {
		static const char tbl[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		for (int i = 0; i < 256; i++) rev[i] = -1;
		for (int i = 0; i < 64; i++) rev[(uint8_t) tbl[i]] = (int8_t) i;
		init = true;
	}
	size_t o = 0;
	int acc = 0;
	int bits = 0;
	for (size_t i = 0; i < inlen; i++) {
		char ch = in[i];
		if (ch == '=') break;
		if (ch == '\n' || ch == '\r' || ch == ' ') continue;
		int v = rev[(uint8_t) ch];
		if (v < 0) return -1;
		acc = (acc << 6) | v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (o >= outcap) return -1;
			out[o++] = (uint8_t) (acc >> bits);
		}
	}
	return (ssize_t) o;
}


// Decode the first (or only) "data" block of a tool response to PNG bytes.
static uint8_t*
extract_png (const char* resp, size_t* outlen)
{
	const char* p = strstr (resp, "\"data\":\"");
	if (!p) return NULL;
	p += strlen ("\"data\":\"");
	const char* q = strchr (p, '"');
	if (!q) return NULL;
	size_t b64len = (size_t) (q - p);
	size_t cap = b64len / 4 * 3 + 3;
	uint8_t* out = xmalloc (cap);
	ssize_t n = b64_decode (p, b64len, out, cap);
	if (n < 0) {
		free (out);
		return NULL;
	}
	*outlen = (size_t) n;
	return out;
}


static size_t
count_pngs (const char* resp)
{
	size_t n = 0;
	const char* p = resp;
	while ((p = strstr (p, "\"data\":\"")) != NULL) {
		n++;
		p += 8;
	}
	return n;
}


// Write every "data" block of a response to dir as frameNN.png, for -o.
// Additive: the normal checks never call this, so the default run is unchanged.
static void
save_pngs (const char* resp, const char* dir)
{
	const char* p = resp;
	int n = 0;
	while ((p = strstr (p, "\"data\":\"")) != NULL) {
		p += 8;
		const char* q = strchr (p, '"');
		if (!q) break;
		size_t b64len = (size_t) (q - p);
		size_t cap = b64len / 4 * 3 + 3;
		uint8_t* out = xmalloc (cap);
		ssize_t len = b64_decode (p, b64len, out, cap);
		if (len < 0) {
			free (out);
			die ("save_pngs: base64 decode failed");
		}
		char path[512];
		snprintf (path, sizeof path, "%s/frame%02d.png", dir, ++n);
		FILE* f = fopen (path, "wb");
		if (!f) die ("save_pngs: cannot open %s", path);
		if (fwrite (out, 1, (size_t) len, f) != (size_t) len)
			die ("save_pngs: short write to %s", path);
		fclose (f);
		free (out);
		note ("saved %s (%lld bytes)", path, (long long) len);
		p = q;
	}
	if (n == 0)
		note ("save_pngs: no images in response");
}


static int
be32 (const uint8_t* p)
{
	return (int) (((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16)
		      | ((uint32_t) p[2] << 8) | (uint32_t) p[3]);
}


static void
check_png (const uint8_t* p, size_t n, int expw, int exh, const char* what)
{
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	if (n < 24 || memcmp (p, sig, sizeof sig))
		die ("%s: not a PNG (%llu bytes)", what, (unsigned long long) n);
	int w = be32 (p + 16);
	int h = be32 (p + 20);
	if (w != expw || h != exh)
		die ("%s: PNG is %dx%d, expected %dx%d", what, w, h, expw, exh);
	note ("%s: PNG %dx%d OK (%llu bytes)", what, w, h, (unsigned long long) n);
}


//
//	input leg (--check-input)
//

//NOTE: how many lines of the app's log contain a needle. This is the "did the
//NOTE message arrive at all" half: a screenshot that changed proves the app
//NOTE reacted, the log proves the message was delivered even when nothing
//NOTE visible moves (a probe that ignores input, say).
static size_t
count_hits (const char* path, const char* needle)
{
	FILE* f = fopen (path, "rb");
	if (!f)
		die ("--check-input: cannot open the app log %s", path);
	size_t hits = 0;
	char line[512];
	while (fgets (line, (int) sizeof line, f)) {
		size_t nl = strlen (line);
		size_t nn = strlen (needle);
		for (size_t i = 0; i + nn <= nl; i++) {
			if (!memcmp (line + i, needle, nn)) {
				hits++;
				break;
			}
		}
	}
	fclose (f);
	return hits;
}

//NOTE: the nth line (0-based) containing a needle, as a heap copy the caller
//NOTE frees, or NULL. For reporting and comparing what the app said rather than
//NOTE counting it: a line with numbers in it is worth showing, and the numbers
//NOTE mean different things on different machines (the window's clip rectangle,
//NOTE for one). The nth form compares readings across events — the first and
//NOTE second cursor positions, say — not just the first.
static char*
find_nth_line (const char* path, const char* needle, size_t n)
{
	FILE* f = fopen (path, "rb");
	if (!f) return NULL;
	char line[512];
	char* hit = NULL;
	size_t nn = strlen (needle);
	size_t seen = 0;
	while (!hit && fgets (line, (int) sizeof line, f)) {
		size_t nl = strlen (line);
		for (size_t i = 0; i + nn <= nl; i++) {
			if (memcmp (line + i, needle, nn)) continue;
			if (seen != n) {
				seen++;
				break;
			}
			size_t len = nl - i;
			while (len && (line[i + len - 1] == '\n' || line[i + len - 1] == '\r'))
				len--;
			hit = malloc (len + 1);
			if (hit) {
				memcpy (hit, line + i, len);
				hit[len] = '\0';
			}
			break;
		}
	}
	fclose (f);
	return hit;
}

//NOTE: the client position and in-client verdict out of a probe "poll: cursor ..."
//NOTE line. The client one is the assertion that needs no frame arithmetic: the
//NOTE virtual cursor has to sit inside the window's client area, wherever the
//NOTE window itself is.
static bool
parse_cursor (const char* line, int* cx, int* cy, int* in)
{
	const char* p = strstr (line, "client=");
	if (!p || sscanf (p + 7, "%d,%d", cx, cy) != 2) return false;
	p = strstr (line, "inclient=");
	if (!p || sscanf (p + 9, "%d", in) != 1) return false;
	return true;
}

//NOTE: drive the window through every input primitive, then prove it had a
//NOTE visible effect: the pixels before and after must differ. Byte equality
//NOTE is the test, not a hard-coded colour — this box's graphics stack is
//NOTE degraded enough that colours lie.
static void
check_input_leg (struct sess* s, long long hwnd, int rw, int rh,
		 const uint8_t* shot1, size_t shot1len, const char* applog)
{
	note ("input leg: press_keys");
	char* a = xfmt ("{\"hwnd\":%lld,\"keys\":[\"right\",\"right\",\"down\"]}", hwnd);
	char* resp = call_tool (s, "press_keys", a);
	free (a);
	note ("input leg: press_keys OK");
	free (resp);

	note ("input leg: type_text");
	resp = call_tool (s, "type_text", xfmt ("{\"hwnd\":%lld,\"text\":\"ab\"}", hwnd));
	note ("input leg: type_text OK");
	free (resp);

	//NOTE: three clicks at distinct points: a drag would add a motion event
	//NOTE but the dots are what the pixel test sees.
	for (int i = 0; i < 3; i++) {
		int x = rw / 2 - 40 + i * 40;
		int y = rh / 2 + i * 20;
		char* c = xfmt ("{\"hwnd\":%lld,\"x\":%d,\"y\":%d}", hwnd, x, y);
		resp = call_tool (s, "mouse_click", c);
		free (c);
		free (resp);
	}
	note ("input leg: mouse_click OK (3 clicks)");

	resp = call_tool (s, "mouse_scroll", xfmt ("{\"hwnd\":%lld,\"delta\":3}", hwnd));
	note ("input leg: mouse_scroll OK");
	free (resp);

	resp = call_tool (s, "mouse_drag",
			  xfmt ("{\"hwnd\":%lld,\"x1\":%d,\"y1\":%d,\"x2\":%d,\"y2\":%d,\"duration_ms\":200}",
				hwnd, rw / 2, rh / 2 + 60, rw / 2 + 60, rh / 2 + 60));
	note ("input leg: mouse_drag OK");
	free (resp);

	//NOTE: give the app a frame or two to draw what it drew.
	Sleep (300);
	resp = call_tool (s, "screenshot", xfmt ("{\"hwnd\":%lld}", hwnd));
	size_t n2 = 0;
	uint8_t* after = extract_png (resp, &n2);
	if (!after)
		die ("input leg: post-input screenshot returned no image");
	note ("input leg: post-input screenshot OK (%llu bytes)",
	     (unsigned long long) n2);
	free (resp);

	if (!shot1 || shot1len != n2 || memcmp (shot1, after, n2))
		note ("input leg: pixels changed after the input");
	else
		die ("input leg: the pixels did not change after the input — "
		     "the app never saw it (or ignores it)");
	free (after);

	//NOTE: the other half. A pixel change proves the app reacted; the log proves
	//NOTE the messages were delivered to it, which is what tells a broken input
	//NOTE path from an app that simply ignores input. The app's own window proc
	//NOTE log (smoke/gfx/sdlinput.c --log=) names the messages.
	if (applog) {
		static const char* want[] = {
			"win32: WM_KEYDOWN", "win32: WM_CHAR",
			"win32: WM_LBUTTONDOWN", "win32: WM_MOUSEWHEEL",
		};
		for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
			size_t hits = count_hits (applog, want[i]);
			if (!hits)
				die ("input leg: the app's log has no '%s' — the input "
				     "never reached it (or its proc does not log)",
				     want[i]);
			note ("input leg: log has %llu '%s'", (unsigned long long) hits,
			     want[i]);
		}
	}
}


//
//	hook leg (--check-hook)
//

// The probe (smoke/poll/poll.c) draws from two paths a posted message cannot
// reach: raw mouse deltas turn a crosshair, polled GetAsyncKeyState walks a
// marker — and it handles no WM_KEYDOWN or WM_MOUSEMOVE at all. So a pixel change
// here can only have come through the hook, and the absence of one is the control.

// A capture of the window, or nothing: the leg compares bytes, not colours.
static uint8_t*
hook_shot (struct sess* s, long long hwnd, size_t* len)
{
	char* a = xfmt ("{\"hwnd\":%lld}", hwnd);
	char* resp = call_tool (s, "screenshot", a);
	free (a);
	uint8_t* png = extract_png (resp, len);
	free (resp);
	if (!png) die ("hook leg: screenshot returned no image");
	return png;
}

// A copy of a response's text with its JSON newline escapes turned into real
// newlines, so a multi-line report can be walked a line at a time.
static char*
unescape_newlines (const char* json)
{
	size_t n = strlen (json);
	char* out = malloc (n + 1);
	if (!out) die ("hook leg: out of memory");
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		if (json[i] == '\\' && json[i + 1] == 'n') {
			out[k++] = '\n';
			i++;
			continue;
		}
		out[k++] = json[i];
	}
	out[k] = 0;
	return out;
}


static void
check_hook_leg (struct sess* s, long long hwnd, int rw, int rh,
		const uint8_t* shot1, size_t shot1len, const char* app, const char* applog)
{
	//NOTE: what describe_window says about the app's input: the APIs it imports
	//NOTE out of its own images, and whether the hook is in it. Both have to be
	//NOTE there, because both are what an agent chooses a mode with.
	char* resp = call_tool (s, "describe_window", xfmt ("{\"hwnd\":%lld}", hwnd));
	if (!strstr (resp, "input: apis="))
		die ("hook leg: describe_window names no input APIs: %.400s", resp);
	if (!strstr (resp, "input: hook=alive"))
		die ("hook leg: the hook is not alive in this app: %.600s", resp);
	note ("hook leg: describe_window reports the hook alive");
	note ("hook leg:   %.240s", strstr (resp, "input: apis="));
	note ("hook leg:   %.240s", strstr (resp, "input: hook="));
	free (resp);

	//NOTE: the polled half. A key held for 400 ms spans many of the probe's frames,
	//NOTE so its marker walks; a 20 ms tap would be invisible to it, which is the
	//NOTE whole reason hold_ms exists.
	note ("hook leg: press_keys [w] hold_ms=400");
	resp = call_tool (s, "press_keys",
			  xfmt ("{\"hwnd\":%lld,\"keys\":[\"w\"],\"hold_ms\":400}", hwnd));
	free (resp);
	uint8_t* after = hook_shot (s, hwnd, &shot1len);
	if (shot1 && memcmp (shot1, after, shot1len))
		note ("hook leg: the marker walked (pixels changed)");
	else
		die ("hook leg: the pixels did not change after a held key — the polled "
		     "path is not reaching the app");
	free (after);
	if (applog) {
		size_t walked = count_hits (applog, "poll: walked");
		if (!walked)
			die ("hook leg: the probe's log has no walked line — GetAsyncKeyState "
			     "never saw the key");
		note ("hook leg: the probe logged %llu walks", (unsigned long long) walked);
		//NOTE: and the key's edges under the documented mapping: down while held,
		//NOTE *up* after the hold. The old single mapping put the feed's 0x80 bit
		//NOTE into result bit 0x8000, which read a released key as down forever;
		//NOTE a probe polling the & 1 idiom passed over it, so this is the check
		//NOTE that catches the inversion.
		size_t kd = count_hits (applog, "poll: key W down");
		size_t ku = count_hits (applog, "poll: key W up");
		if (!kd || ku != kd)
			die ("hook leg: the probe saw %llu key-down and %llu key-up edges — "
			     "GetAsyncKeyState does not read the key up after the hold",
			     (unsigned long long) kd, (unsigned long long) ku);
		note ("hook leg: the key read down and up (%llu edges)",
		     (unsigned long long) kd);
	}

	//NOTE: the hotkey half. The probe registered ctrl+shift+F13 the first time a
	//NOTE polled key proved the hook alive, so this chord walks the whole path at
	//NOTE once: the feed's matcher sets the fire signal, the DLL's pump posts
	//NOTE WM_HOTKEY for it, and the probe's log carries the message.
	note ("hook leg: press_keys [ctrl shift f13] (the registered hotkey)");
	resp = call_tool (s, "press_keys",
			  xfmt ("{\"hwnd\":%lld,\"keys\":[\"ctrl\",\"shift\",\"f13\"]}", hwnd));
	free (resp);
	//NOTE: a breath for the pump: its idle cycle is 64 ms, and the post plus the
	//NOTE probe's dispatch land well inside it.
	Sleep (200);
	if (applog) {
		if (!count_hits (applog, "poll: hotkey reg=1"))
			die ("hook leg: the probe never registered its hotkey — RegisterHotKey "
			     "did not go through the hook");
		if (!count_hits (applog, "poll: hotkey id=1"))
			die ("hook leg: the chord never fired — no WM_HOTKEY in the probe's log");
		note ("hook leg: the hotkey registered and the chord fired");
	}

	//NOTE: the clipboard half. set_clipboard writes text into the app's virtual
	//NOTE clipboard and posts WM_CLIPBOARDUPDATE at its windows; the probe hears
	//NOTE it and reads the text back through the stubs — the agent's bytes from
	//NOTE the app's own block, the machine's clipboard nowhere in it. Then the
	//NOTE driver asks for the app's own round trip (WM_APP+1, sent only now that
	//NOTE the hook is known alive), which leaves the probe's marker in the block,
	//NOTE and the tool reads that back: both directions of the virtual clipboard.
	note ("hook leg: set_clipboard set (the app's virtual clipboard)");
	resp = call_tool (s, "set_clipboard",
			  "{\"action\":\"set\",\"text\":\"poll-from-agent\"}");
	if (!strstr (resp, "1 hooked app"))
		die ("hook leg: set_clipboard did not reach the probe: %.300s", resp);
	free (resp);
	Sleep (300);
	if (applog) {
		if (!count_hits (applog, "poll: clipupdate"))
			die ("hook leg: the probe never heard WM_CLIPBOARDUPDATE — the "
			     "write's notification did not reach the app");
		if (!count_hits (applog, "poll: clipget text=poll-from-agent"))
			die ("hook leg: the probe did not read back the text the tool wrote — "
			     "the write did not land in the app's block");
		note ("hook leg: the agent's text reached the app and it read it back");
	}
	note ("hook leg: send_message WM_APP+1 (the app's clipboard round trip)");
	resp = call_tool (s, "send_message",
			  xfmt ("{\"hwnd\":%lld,\"msg\":32769}", hwnd));
	free (resp);
	Sleep (200);
	if (applog) {
		if (!count_hits (applog, "poll: clip rt set=1 get=1"))
			die ("hook leg: the probe's clipboard round trip failed — SetClipboardData "
			     "or GetClipboardData did not go through the hook");
		if (!count_hits (applog, "poll: clip rt set=1 get=1 text=poll-marker"))
			die ("hook leg: the probe read back text its own write did not put "
			     "there");
		note ("hook leg: the app's own clipboard write round-tripped through the block");
	}
	resp = call_tool (s, "set_clipboard", "{\"action\":\"get\"}");
	if (!strstr (resp, "poll-marker"))
		die ("hook leg: set_clipboard get did not return the app's own write: %.300s",
		     resp);
	note ("hook leg: set_clipboard get read the app's write back");
	free (resp);

	//NOTE: the display half. The profile was set before launch, so once the hook
	//NOTE is known alive the probe is asked (WM_APP+2 — a first-frame read would
	//NOTE land before the injection and answer from the real API) for its screen:
	//NOTE metrics, work area and the one monitor must all be the profile's, and
	//NOTE its ChangeDisplaySettingsEx must come back refused. Then a mid-session
	//NOTE change must re-read the new screen, and a clear must fall back to the
	//NOTE machine's own — the same numbers this driver reads unhooked.
	note ("hook leg: send_message WM_APP+2 (the app's display reading)");
	resp = call_tool (s, "send_message",
			  xfmt ("{\"hwnd\":%lld,\"msg\":32770}", hwnd));
	free (resp);
	Sleep (300);
	if (applog) {
		if (!count_hits (applog,
				 "poll: metrics (asked) cx=1280 cy=720 work=0,0-1280,720 cmonitors=1"))
			die ("hook leg: the probe's reading is not the profile's");
		if (!count_hits (applog, "poll: mon (asked) 1280x720 primary=1"))
			die ("hook leg: the probe's monitor is not the profile's single primary");
		if (!count_hits (applog, "poll: chgdisp (asked)=-4"))
			die ("hook leg: ChangeDisplaySettingsEx was not refused (not BADFLAGS)");
		note ("hook leg: the app's screen is the profile's and the change is refused");
	}
	//NOTE: and the desktop composite on that same canvas: screenshot mode=desktop
	//NOTE returns a PNG whose text line reports the virtual screen as the canvas
	//NOTE the session's windows were composited onto.
	note ("hook leg: screenshot mode=desktop (the whole agent desktop)");
	resp = call_tool (s, "screenshot", "{\"mode\":\"desktop\"}");
	size_t dlen = 0;
	uint8_t* dpng = extract_png (resp, &dlen);
	if (!dpng)
		die ("hook leg: screenshot mode=desktop returned no decodable image");
	if (!strstr (resp, "canvas 1280x720 real"))
		die ("hook leg: the desktop composite's canvas is not the profile's: %.300s",
		     resp);
	note ("hook leg: the desktop composite is a PNG on the profile's canvas (%zu bytes)",
	     dlen);
	free (dpng);
	free (resp);
	note ("hook leg: set_screen 1024x768 mid-session");
	resp = call_tool (s, "set_screen",
			  "{\"action\":\"set\",\"width\":1024,\"height\":768}");
	free (resp);
	Sleep (400);
	if (applog) {
		if (!count_hits (applog, "poll: displaychange n=1"))
			die ("hook leg: the probe never heard the mid-session WM_DISPLAYCHANGE");
		if (!count_hits (applog, "poll: metrics (after change) cx=1024 cy=768"))
			die ("hook leg: the re-read metrics are not the new profile's");
		if (!count_hits (applog, "poll: mon (after change) 1024x768 primary=1"))
			die ("hook leg: the re-read monitor is not the new profile's");
		note ("hook leg: the mid-session change re-read the new screen");
	}
	note ("hook leg: set_screen clear (fall back to the machine)");
	resp = call_tool (s, "set_screen", "{\"action\":\"clear\"}");
	free (resp);
	Sleep (400);
	if (applog) {
		int rcx = GetSystemMetrics (SM_CXSCREEN);
		int rcy = GetSystemMetrics (SM_CYSCREEN);
		char want[128];
		_snprintf (want, sizeof want,
			  "poll: metrics (after change) cx=%d cy=%d", rcx, rcy);
		if (!count_hits (applog, want))
			die ("hook leg: after the clear the probe still reads a profiled "
			     "screen, not the machine's (%s)", want);
		note ("hook leg: the clear fell back to the machine's own screen");
	}
	//NOTE: and the counters: the display stubs were called, not bypassed.
	resp = call_tool (s, "describe_window", xfmt ("{\"hwnd\":%lld}", hwnd));
	long long c_sysmetrics = find_num (resp, " sysmetrics=");
	long long c_spi = find_num (resp, " spi=");
	long long c_enummon = find_num (resp, " enummon=");
	long long c_moninfo = find_num (resp, " moninfo=");
	long long c_chgdisp = find_num (resp, " chgdisp=");
	if (c_sysmetrics <= 0 || c_spi <= 0 || c_enummon <= 0 || c_moninfo <= 0 ||
	    c_chgdisp <= 0)
		die ("hook leg: the display counters did not rise (sysmetrics=%lld spi=%lld "
		     "enummon=%lld moninfo=%lld chgdisp=%lld) — the stubs were bypassed",
		     c_sysmetrics, c_spi, c_enummon, c_moninfo, c_chgdisp);
	note ("hook leg: the display counters rose (sysmetrics=%lld spi=%lld enummon=%lld "
	     "moninfo=%lld chgdisp=%lld)", c_sysmetrics, c_spi, c_enummon, c_moninfo, c_chgdisp);
	free (resp);

	//NOTE: the tray-icon stub. The probe is asked (WM_APP+3) to add and then remove a
	//NOTE tray icon — only now, the hook known alive, so a pre-injection call could not
	//NOTE reach the real shell32 and put an icon on the user's taskbar (the notification
	//NOTE area is session state on the interactive desktop). The stub never calls the
	//NOTE real API: both calls come back success, no icon appears anywhere, and the
	//NOTE counter says the stub was reached.
	note ("hook leg: send_message WM_APP+3 (the app's tray-icon stub)");
	resp = call_tool (s, "send_message",
			  xfmt ("{\"hwnd\":%lld,\"msg\":32771}", hwnd));
	free (resp);
	Sleep (300);
	if (applog) {
		if (!count_hits (applog, "poll: notifyicon add=1 del=1"))
			die ("hook leg: the probe's Shell_NotifyIcon calls did not both succeed");
		note ("hook leg: the tray-icon stub answered success to add and delete");
	}
	resp = call_tool (s, "describe_window", xfmt ("{\"hwnd\":%lld}", hwnd));
	long long c_notify = find_num (resp, " notifyicon=");
	if (c_notify < 2)
		die ("hook leg: the notifyicon counter did not rise (notifyicon=%lld) — the "
		     "stub was bypassed and the real shell32 may have been called", c_notify);
	note ("hook leg: the notifyicon counter rose (%lld)", c_notify);
	free (resp);

	//NOTE: the raw half. A mouse move across the window is posted as WM_MOUSEMOVE
	//NOTE (which the probe ignores) *and* fed to the hook as a delta, which the
	//NOTE probe reads as raw input and turns its crosshair with. Three moves: the
	//NOTE first one only anchors (its delta is measured against wherever the
	//NOTE pointer already was, and a zero delta feeds nothing), so the two after it
	//NOTE each carry a report — which is what the cursor readings below compare.
	shot1len = 0;
	uint8_t* base = hook_shot (s, hwnd, &shot1len);
	for (int i = 0; i <= 2; i++) {
		int x = rw / 8 + i * (rw / 8);
		int y = rh / 2;
		char* m = xfmt ("{\"hwnd\":%lld,\"x\":%d,\"y\":%d}", hwnd, x, y);
		resp = call_tool (s, "mouse_move", m);
		free (m);
		free (resp);
		//NOTE: a breath between the moves: the pump delivers one batch per cycle,
		//NOTE and the cursor assertions below compare one reading per move.
		Sleep (100);
	}
	Sleep (200);
	uint8_t* moved = hook_shot (s, hwnd, &shot1len);
	if (memcmp (base, moved, shot1len))
		note ("hook leg: the crosshair turned (pixels changed)");
	else
		die ("hook leg: the pixels did not change after the mouse moves — the raw "
		     "input path is not reaching the app");
	//NOTE: and the app's own word for it: a report it read, with the delta in it.
	//NOTE The pixels say *something* moved; this says it was a raw report and not
	//NOTE a posted message the probe happens to handle.
	if (applog) {
		size_t raws = count_hits (applog, "poll: raw dx=");
		if (!raws)
			die ("hook leg: the probe's log has no raw report — GetRawInputData "
			     "never returned a delta");
		note ("hook leg: the probe read %llu raw reports", (unsigned long long) raws);
		//NOTE: and the foreground half. The agent desktop has no foreground window,
		//NOTE so an app that gates input on GetForegroundWindow reads nothing; the
		//NOTE hook answers the call with the probe's own window.
		size_t fgs = count_hits (applog, "poll: foreground=");
		size_t ours = count_hits (applog, "is ours=1");
		if (!fgs || ours != fgs)
			die ("hook leg: the probe never saw the foreground window it owns — "
			     "the GetForegroundWindow patch is not in");
		note ("hook leg: the probe saw a foreground window it owns");
		//NOTE: the cursor half, and a verdict this time: the app has a cursor of
		//NOTE its own. Every reading has to sit inside the client area (GetCursorPos
		//NOTE on a desktop with no cursor of its own answers 0,0, which is outside
		//NOTE every frame — measured), and the position has to move with the
		//NOTE deltas wintest fed. The session's cursor and clip are not in it — the
		//NOTE clip rectangle ClipCursor sets is session state (measured 2026-12-29)
		//NOTE — and the host side of that is a manual check with the hobs poller,
		//NOTE which the driver cannot reach.
		char* cur0 = find_nth_line (applog, "poll: cursor ", 0);
		char* cur1 = find_nth_line (applog, "poll: cursor ", 1);
		if (!cur0 || !cur1)
			die ("hook leg: the probe logged fewer cursor readings than the moves "
			     "it was fed");
		int x0 = 0;
		int y0 = 0;
		int x1 = 0;
		int y1 = 0;
		int in0 = 0;
		int in1 = 0;
		bool ok0 = parse_cursor (cur0, &x0, &y0, &in0);
		bool ok1 = parse_cursor (cur1, &x1, &y1, &in1);
		note ("hook leg: %s", cur0);
		free (cur0);
		free (cur1);
		if (!ok0 || !ok1)
			die ("hook leg: a cursor reading has no client position — the probe "
			     "and the driver disagree about the log line");
		if (!in0 || !in1)
			die ("hook leg: the virtual cursor read from inside the app is outside "
			     "the client area (%d,%d and %d,%d) — the cursor is not coherent "
			     "with the point wintest fed", x0, y0, x1, y1);
		if (x1 == x0 && y1 == y0)
			die ("hook leg: the virtual cursor did not move across two moves");
		note ("hook leg: the virtual cursor sits in the client area and moved "
		     "(%d,%d -> %d,%d)", x0, y0, x1, y1);
		//NOTE: and the app's own clip, round-tripped: set through ClipCursor,
		//NOTE read back through GetClipCursor, identical — neither leaking to
		//NOTE the session nor vanishing.
		if (!count_hits (applog, "poll: vclip ") || !count_hits (applog, " ok=1"))
			die ("hook leg: the probe's ClipCursor/GetClipCursor round trip did "
			     "not read back what it set");
		note ("hook leg: the app's clip round-tripped through the virtual cursor");
	}

	//NOTE: the counts half: what the app asked the cursor for, as describe_window
	//NOTE says it. getcur/getclip rose because the probe reads the virtual cursor
	//NOTE and its own clip, clip because the probe set one. A hook that is alive
	//NOTE with these at zero would mean the app resolved them once through
	//NOTE GetProcAddress, past any IAT patch. The leading space keeps " clip="
	//NOTE from matching inside " getclip=".
	resp = call_tool (s, "describe_window", xfmt ("{\"hwnd\":%lld}", hwnd));
	long long getcur = find_num (resp, " getcur=");
	long long getclip = find_num (resp, " getclip=");
	long long clip = find_num (resp, " clip=");
	if (getcur <= 0 || getclip <= 0 || clip <= 0)
		die ("hook leg: describe_window's cursor counts did not rise (getcur=%lld "
		     "getclip=%lld clip=%lld) — the probe read the virtual cursor but the "
		     "hook did not see the calls", getcur, getclip, clip);
	note ("hook leg: cursor counts rose (getcur=%lld getclip=%lld clip=%lld)",
	     getcur, getclip, clip);
	free (resp);
	free (base);
	free (moved);

	//NOTE: the negative control, and the one that makes all of the above mean
	//NOTE something: mode 1 says "messages only", and the probe handles no posted
	//NOTE key message, so nothing may move.
	base = hook_shot (s, hwnd, &shot1len);
	resp = call_tool (s, "press_keys",
			  xfmt ("{\"hwnd\":%lld,\"keys\":[\"w\"],\"hold_ms\":400,\"mode\":1}",
				hwnd));
	free (resp);
	moved = hook_shot (s, hwnd, &shot1len);
	if (memcmp (base, moved, shot1len))
		die ("hook leg: mode 1 changed the pixels — the hook fed input the caller "
		     "asked it not to");
	note ("hook leg: mode 1 left the app alone (control OK)");
	free (base);
	free (moved);

	//NOTE: and the opt-out control: the same app launched with hook: 0 must run
	//NOTE unhooked, stay drivable, and say hook=none. This is the case the whole
	//NOTE feature is built around — an app that does not like being hooked.
	note ("hook leg: relaunching with hook: 0");
	char* a = xfmt ("{\"path\":\"%s\",\"wait_ms\":20000,\"hook\":0}", app);
	resp = call_tool (s, "launch", a);
	free (a);
	if (strstr (resp, "launch failed")) die ("hook leg: the unhooked launch failed: %.400s",
						 resp);
	long long pid2 = find_num (resp, "pid=");
	free (resp);
	if (pid2 <= 0) die ("hook leg: the unhooked launch reported no pid");

	char* list = call_tool (s, "list_windows", "{}");
	long long hwnd2 = 0;
	int rx = 0;
	int ry = 0;
	int rw2 = 0;
	int rh2 = 0;
	//NOTE: the line for the new instance, and its handle. The handle comes *before*
	//NOTE the pid on each line, so the line is found by walking the entries rather
	//NOTE than by searching forward from the pid: a forward search runs off the end
	//NOTE of the entry and picks up the *previous* window's handle (measured
	//NOTE 2026-12-29 — the leg then described the hooked instance and called that a
	//NOTE failure). The response is one JSON string, so its newlines are the two
	//NOTE characters \n: they are turned into real ones first.
	char* needle = xfmt ("pid=%lld", pid2);
	char* flat = unescape_newlines (list);
	char* at = flat;
	char* found = NULL;
	while (at && *at) {
		char* nl = strchr (at, '\n');
		size_t len = nl ? (size_t) (nl - at) : strlen (at);
		char save = 0;
		if (nl) {
			save = at[len];
			at[len] = 0;
		}
		bool hit = strstr (at, needle) != NULL;
		if (nl) at[len] = save;
		if (hit) {
			found = at;
			break;
		}
		at = nl ? nl + 1 : NULL;
	}
	//NOTE: found points into flat, so flat lives until the entry has been read.
	if (!found) die ("hook leg: the unhooked window is not listed");
	hwnd2 = find_num (found, "hwnd=");
	if (hwnd2 <= 0 || !find_rect (found, &rx, &ry, &rw2, &rh2))
		die ("hook leg: the unhooked window has no rect: %.400s", found);
	note ("hook leg: the unhooked instance is up (hwnd=%lld pid=%lld)", hwnd2, pid2);
	free (needle);
	free (flat);
	free (list);

	resp = call_tool (s, "describe_window", xfmt ("{\"hwnd\":%lld}", hwnd2));
	if (!strstr (resp, "input: hook=none"))
		die ("hook leg: hook: 0 still says the app is hooked: %.600s", resp);
	//NOTE: the detector still works on an app that was not hooked — it reads the
	//NOTE image, not the process — which is what lets an agent choose a mode for
	//NOTE an app wintest could not inject into.
	if (!strstr (resp, "input: apis="))
		note ("hook leg: note: the unhooked app reported no input APIs (it may import "
		     "none)");
	else
		note ("hook leg: the unhooked app still reports its APIs");
	free (resp);

	//NOTE: it is still a window: listed, captured, and closed like any other.
	base = hook_shot (s, hwnd2, &shot1len);
	free (base);
	resp = call_tool (s, "press_keys",
			  xfmt ("{\"hwnd\":%lld,\"keys\":[\"w\"],\"hold_ms\":400}", hwnd2));
	free (resp);
	moved = hook_shot (s, hwnd2, &shot1len);
	free (moved);
	resp = call_tool (s, "close_window", xfmt ("{\"hwnd\":%lld,\"timeout_ms\":8000}", hwnd2));
	free (resp);
	note ("hook leg: the unhooked app was captured, driven and closed");
}


//
//	drive
//

static const char* tool_names[] = {
	"launch", "list_windows", "screenshot", "capture_start", "capture_stop",
	"capture_frame", "mouse_move", "mouse_click", "mouse_drag", "mouse_scroll",
	"type_text", "press_keys", "set_window_rect", "window_state", "close_window",
	"kill", "wait_for_window", "describe_window", "hit_test", "get_pixel",
	"send_message", "uia_tree", "uia_action", "set_screen", "set_clipboard",
	"shutdown",
};


static void
usage (void) __attribute__ ((noreturn));

static void
usage (void)
{
	printf ("usage: smoke [-e EXE] [-s SCALE] [-a APP] [-o DIR] [-d DESKTOP] [-i] [--check-hook] "
		"[--app-log=PATH]\n"
		"  -e, --exe PATH    wintest server binary (default ./wintest.exe)\n"
		"  -s, --scale F     session scale factor (default 0.5)\n"
		"  -a, --app PATH    app to launch (default charmap)\n"
		"  -o, --out DIR     also write every capture frame to DIR/frameNN.png\n"
		"  -d, --desktop N   agent desktop name (default the server's own)\n"
		"  -i, --check-input drive the window with every input primitive and fail\n"
		"                    if the pixels do not change; needs an app that draws\n"
		"                    its input (smoke/gfx/sdlinput.exe)\n"
		"      --check-hook  the input-hook leg: the hook must be alive, a held key\n"
		"                    and a mouse move must move the app's pixels, mode 1 and\n"
		"                    hook: 0 must not; needs smoke/poll/poll.exe\n"
		"      --app-log P   the app's own message log, launched with --log=P;\n"
		"                    --check-input fails if a sent message is not in it\n");
	exit (0);
}


int
main (int argc, char** argv)
{
	const char* exe = "wintest.exe";
	const char* scale = "0.5";
	const char* app = "C:/Windows/System32/charmap.exe";
	const char* outdir = NULL;
	//NOTE: a desktop name for the server it spawns: another live server (e.g.
	//NOTE: the one an MCP client holds) may already own the default desktop.
	const char* desktop = NULL;
	bool check_input = false;
	bool check_hook = false;
	const char* applog = NULL;

	static struct option longopts[] = {
		{ "exe",     required_argument, NULL, 'e' },
		{ "scale",   required_argument, NULL, 's' },
		{ "app",     required_argument, NULL, 'a' },
		{ "out",     required_argument, NULL, 'o' },
		{ "desktop", required_argument, NULL, 'd' },
		{ "check-input", no_argument,       NULL, 'i' },
		{ "check-hook", no_argument,       NULL, 1001 },
		{ "app-log", required_argument, NULL, 1000 },
		{ "help",    no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	int c;
	while ((c = getopt_long (argc, argv, "e:s:a:o:d:ih", longopts, NULL)) != -1) {
		switch (c) {
		case 'e': exe = optarg; break;
		case 's': scale = optarg; break;
		case 'a': app = optarg; break;
		case 'o': outdir = optarg; break;
		case 'd': desktop = optarg; break;
		case 'i': check_input = true; break;
		case 1001: check_hook = true; break;
		case 1000: applog = optarg; break;
		case 'h': usage ();
		default:
			fprintf (stderr, "smoke: bad option\n");
			exit (2);
		}
	}

	// start the server with two anonymous pipes
	HANDLE pin_rd = NULL;
	HANDLE pin_wr = NULL;
	HANDLE pout_rd = NULL;
	HANDLE pout_wr = NULL;
	if (!CreatePipe (&pin_rd, &pin_wr, NULL, 0)
	    || !CreatePipe (&pout_rd, &pout_wr, NULL, 0))
		die ("CreatePipe failed (err %lu)", (unsigned long) GetLastError ());
	//NOTE: CreatePipe handles are non-inheritable by default; exactly the
	//NOTE: two ends the child receives must be marked inheritable, or its
	//NOTE: stdio handles come up invalid and it exits at once.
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

	//NOTE: CreateProcessW wants UTF-16; build the command line narrow and
	//NOTE: convert, as desktop.c does for the launched apps.
	char* cmdline = desktop
		? xfmt ("\"%s\" --scale=%s --desktop=%s", exe, scale, desktop)
		: xfmt ("\"%s\" --scale=%s", exe, scale);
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
	note ("server pid %lu", (unsigned long) pi.dwProcessId);

	HANDLE wd = CreateThread (NULL, 0, watchdog, NULL, 0, NULL);
	if (wd) CloseHandle (wd);

	struct sess s = { pin_wr, pout_rd, 1 };

	// initialize
	char* resp = rpc (&s, "initialize",
			  "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
			  "\"clientInfo\":{\"name\":\"smoke\",\"version\":\"0\"}}");
	if (!resp) die ("server died on initialize");
	if (!strstr (resp, "serverInfo")) die ("bad initialize response: %.300s", resp);
	note ("initialize OK");
	free (resp);

	// notifications carry no id and no response
	send_line (&s, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

	// tools/list: every registered tool must be present
	resp = rpc (&s, "tools/list", NULL);
	if (!resp) die ("server died on tools/list");
	for (size_t i = 0; i < sizeof tool_names / sizeof *tool_names; i++) {
		char* key = xfmt ("\"name\":\"%s\"", tool_names[i]);
		if (!strstr (resp, key)) die ("tools/list is missing tool '%s'", tool_names[i]);
		free (key);
	}
	note ("tools/list OK (%zu tools)", sizeof tool_names / sizeof *tool_names);
	free (resp);

	//NOTE: --check-hook's display leg needs the virtual screen set before the app
	//NOTE launches, so the probe inherits the profile from its first
	//NOTE GetSystemMetrics; the leg then changes it mid-session and clears it.
	if (check_hook) {
		resp = call_tool (&s, "set_screen",
			      "{\"action\":\"set\",\"width\":1280,\"height\":720}");
		if (!strstr (resp, "virtual screen set to 1280x720"))
			die ("set_screen before launch failed: %.300s", resp);
		note ("hook leg: virtual screen set to 1280x720 before launch");
		free (resp);
	}

	// launch
	//NOTE: --check-input wants the app's own message log: it is launched with
	//NOTE --log= so the driver can read what arrived (see smoke/gfx/sdlinput.c).
	char* args = applog
		 ? xfmt ("{\"path\":\"%s\",\"args\":[\"--log=%s\"],\"wait_ms\":20000}",
			 app, applog)
		 : xfmt ("{\"path\":\"%s\",\"wait_ms\":20000}", app);
	resp = call_tool (&s, "launch", args);
	free (args);
	if (strstr (resp, "launch failed"))
		die ("launch failed: %.400s", resp);
	long long pid = find_num (resp, "pid=");
	if (pid <= 0) die ("launch reported no pid: %.400s", resp);
	note ("launch OK (pid=%lld)", pid);
	free (resp);

	// wait_for_window: charmap can be slow to draw its first window
	args = xfmt ("{\"pid\":%lld,\"timeout_ms\":30000}", pid);
	resp = call_tool (&s, "wait_for_window", args);
	free (args);
	note ("wait_for_window OK");
	free (resp);

	// list_windows: grab the hwnd and the scaled rect
	resp = call_tool (&s, "list_windows", "{}");
	long long hwnd = find_num (resp, "hwnd=");
	int rx = 0;
	int ry = 0;
	int rw = 0;
	int rh = 0;
	bool have_rect = find_rect (resp, &rx, &ry, &rw, &rh);
	if (hwnd <= 0 || !have_rect) die ("list_windows gave no usable window: %.400s", resp);
	note ("list_windows OK (hwnd=%lld rect %dx%d)", hwnd, rw, rh);
	free (resp);

	char* hargs = xfmt ("{\"hwnd\":%lld}", hwnd);

	// screenshot: decode and verify against the frame line and the list rect
	resp = call_tool (&s, "screenshot", hargs);
	size_t pnglen = 0;
	uint8_t* png = extract_png (resp, &pnglen);
	if (!png) die ("screenshot returned no decodable image");
	int fw = 0;
	int fh = 0;
	if (!find_frame_dims (resp, &fw, &fh)) die ("screenshot has no frame dims: %.300s", resp);
	check_png (png, pnglen, fw, fh, "screenshot");
	//NOTE: screenshot uses the DWM frame bounds while list_windows reports
	//NOTE: GetWindowRect, so allow a small discrepancy.
	if (abs (fw - rw) > 16 || abs (fh - rh) > 16)
		die ("screenshot %dx%d disagrees with listed rect %dx%d", fw, fh, rw, rh);
	//NOTE: --check-input compares against this first capture, so it stays alive
	//NOTE until the leg has run; --check-hook compares against it twice over.
	if (check_input)
		check_input_leg (&s, hwnd, rw, rh, png, pnglen, applog);
	if (check_hook)
		check_hook_leg (&s, hwnd, rw, rh, png, pnglen, app, applog);
	free (png);
	free (resp);

	// describe_window with the texts block
	resp = call_tool (&s, "describe_window", xfmt ("{\"hwnd\":%lld,\"texts\":1}", hwnd));
	if (strlen (resp) < 100) die ("describe_window response looks empty: %s", resp);
	note ("describe_window texts=1 OK (%zu bytes of JSON)", strlen (resp));
	free (resp);

	// type_text and mouse_click: prove the input path; charmap has no text
	// field, so the keystrokes simply go nowhere.
	resp = call_tool (&s, "type_text", xfmt ("{\"hwnd\":%lld,\"text\":\"hello\"}", hwnd));
	free (resp);
	note ("type_text OK");
	char* click = xfmt ("{\"hwnd\":%lld,\"x\":%d,\"y\":%d}", hwnd, rw / 2, rh / 2);
	resp = call_tool (&s, "mouse_click", click);
	free (click);
	note ("mouse_click OK");
	free (resp);

	// second screenshot: identical bytes are expected (charmap is static)
	resp = call_tool (&s, "screenshot", hargs);
	uint8_t* png2 = extract_png (resp, &pnglen);
	if (!png2) die ("second screenshot returned no decodable image");
	check_png (png2, pnglen, fw, fh, "screenshot2");
	free (png2);
	free (resp);

	// capture recording: start, let a time trigger fire, stop (manifest only)
	resp = call_tool (&s, "capture_start", xfmt ("{\"every_ms\":400}"));
	if (!strstr (resp, "capture started"))
		die ("capture_start did not report a start: %.300s", resp);
	Sleep (700);
	free (resp);
	resp = call_tool (&s, "capture_stop", "{}");
	if (!strstr (resp, "capture stopped"))
		die ("capture_stop did not report a stop: %.300s", resp);
	if (count_pngs (resp) != 0)
		die ("capture_stop should carry only the manifest, got %llu image(s)",
		     (unsigned long long) count_pngs (resp));
	note ("capture_stop OK (manifest only)");
	free (resp);

	// capture_frame: the last kept frame arrives as an image on request
	resp = call_tool (&s, "capture_frame", "{\"index\":-1}");
	uint8_t* cfpng = extract_png (resp, &pnglen);
	if (!cfpng) die ("capture_frame returned no image: %.300s", resp);
	int cfw = 0;
	int cfh = 0;
	if (!find_img_dims (resp, &cfw, &cfh))
		die ("capture_frame has no frame dims: %.300s", resp);
	check_png (cfpng, pnglen, cfw, cfh, "capture_frame");
	free (cfpng);
	if (outdir)
		save_pngs (resp, outdir);
	note ("capture_frame OK");
	free (resp);

	// move and resize in one call, then re-check the geometry
	resp = call_tool (&s, "set_window_rect",
			  xfmt ("{\"hwnd\":%lld,\"x\":20,\"y\":20,\"width\":300,\"height\":200}",
				hwnd));
	if (!strstr (resp, "moved") || !strstr (resp, "resized"))
		die ("set_window_rect did not report both steps: %.300s", resp);
	note ("set_window_rect OK");
	free (resp);

	resp = call_tool (&s, "list_windows", "{}");
	int nw = 0;
	int nh = 0;
	if (!find_rect (resp, &rx, &ry, &nw, &nh) || abs (nw - 300) > 16 || abs (nh - 200) > 16)
		die ("after resize, rect is %dx%d, expected ~300x200", nw, nh);
	note ("post-resize rect OK (%dx%d)", nw, nh);
	free (resp);

	resp = call_tool (&s, "screenshot", hargs);
	uint8_t* png3 = extract_png (resp, &pnglen);
	if (!png3) die ("post-resize screenshot returned no image");
	int pw = 0;
	int ph = 0;
	if (!find_frame_dims (resp, &pw, &ph)) die ("post-resize screenshot has no dims");
	check_png (png3, pnglen, pw, ph, "screenshot3");
	if (abs (pw - nw) > 16 || abs (ph - nh) > 16)
		die ("post-resize screenshot %dx%d disagrees with rect %dx%d", pw, ph, nw, nh);
	free (png3);
	free (resp);
	free (hargs);

	// close_window, then verify it is gone
	resp = call_tool (&s, "close_window", xfmt ("{\"hwnd\":%lld,\"timeout_ms\":8000}", hwnd));
	free (resp);
	note ("close_window OK");
	resp = call_tool (&s, "list_windows", "{}");
	char* hkey = xfmt ("hwnd=%lld", hwnd);
	if (strstr (resp, hkey)) die ("window still listed after close_window");
	free (hkey);
	note ("window gone after close");
	free (resp);

	// shutdown: the server must exit 0 on its own
	resp = call_tool (&s, "shutdown", "{}");
	free (resp);
	if (WaitForSingleObject (g_srv, 15000) != WAIT_OBJECT_0)
		die ("server did not exit after shutdown");
	DWORD code = 1;
	GetExitCodeProcess (g_srv, &code);
	if (code != 0) die ("server exited with code %lu", (unsigned long) code);
	note ("shutdown OK (exit 0)");
	note ("SMOKE PASSED");
	g_done = true;
	return 0;
}
