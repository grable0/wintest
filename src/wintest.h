// wintest — drive Windows applications on a private desktop.
//
// One header for the whole application: session state and the agent-thread job
// queue (desktop.c), window operations (winops.c), input synthesis (input.c),
// coordinate scaling (scale.c), capture and PNG encoding (capture.c), text
// extraction (text.c) and the MCP tool layer (tools.c).

#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>

#include <stddef.h>
#include <stdint.h>

// The input hook's shared ABI (hook/wintest_hook.h): the block both wintest and
// the injected DLL read and write. One definition, both sides include it.
#include "wintest_hook.h"

//NOTE: identical to mcpc's MCPC_C23PTCH_KW1 shims, so whichever header lands
//NOTE: first in a TU the redefinitions are benign; <stdbool.h> itself would
//NOTE: clash with mcpc's.
#define bool _Bool
#define true (1)
#define false (0)

//NOTE: w64devkit's headers lack this one; 0x001F01FF is the documented
//NOTE: DESKTOP_ALL_ACCESS (STANDARD_RIGHTS_REQUIRED | SYNCHRONIZE | 0x01FF).
#ifndef DESKTOP_ALL_ACCESS
	#define DESKTOP_ALL_ACCESS 0x001F01FF
#endif

struct mcpc_server;		// mcpc_server_t; tools.c includes the real header


//
//	config
//

#ifndef WINTEST_DESKTOP_NAME
	#define WINTEST_DESKTOP_NAME	L"wintest"
#endif

#ifndef WINTEST_MAX_WINDOWS
	#define WINTEST_MAX_WINDOWS		256
#endif

#ifndef WINTEST_MAX_PROCS
	#define WINTEST_MAX_PROCS		64
#endif

//NOTE: the process tree: one job object per launch (its members are that launch's
//NOTE: whole tree) and the session-wide set of their pids.
#ifndef WINTEST_MAX_TREE
	#define WINTEST_MAX_TREE		128
#endif

#ifndef WINTEST_CAPTURE_MAX_DIM
	#define WINTEST_CAPTURE_MAX_DIM		8192
#endif

#ifndef WINTEST_CAPTURE_MAX_BYTES
	#define WINTEST_CAPTURE_MAX_BYTES	(4u << 20)	// slideshow payload cap
#endif

#ifndef WINTEST_CAPTURE_FPS_CAP
	#define WINTEST_CAPTURE_FPS_CAP		10
#endif

#ifndef WINTEST_CAPTURE_FRAMES_CAP
	#define WINTEST_CAPTURE_FRAMES_CAP	20
#endif


//
//	timings, sizes and limits
//
//	The numbers the code acts on, gathered in one place: a literal at a call
//	site is a policy decision that cannot be read, compared or changed from
//	where the policy lives. Each says what it is for, and the ones a build may
//	want to tune are overridable like the config above.
//

// The agent thread's idle tick: how often it looks at the session's apps and
// services a queued job. The recorder's time trigger rides this tick, which is
// why WINTEST_REC_MIN_INTERVAL is it and not a number of its own.
#ifndef WINTEST_TICK_MS
	#define WINTEST_TICK_MS		200
#endif

// How often the reaper may re-read a launch tree's process list to find out
// whether it is still alive. A tree that is idle, or inside its closing grace,
// is scanned on every tick; this is the ceiling for the others, whose only
// reason to be scanned is forgetting a tree whose last process died.
#ifndef WINTEST_REAP_SCAN_MS
	#define WINTEST_REAP_SCAN_MS	1000
#endif

// How long a message that only asks "are you answering?" may take: WM_NULL from
// describe_window's liveness probe. Long enough for a busy thread, short enough
// that a hung app does not stall the agent for long.
#ifndef WINTEST_ANSWER_PROBE_MS
	#define WINTEST_ANSWER_PROBE_MS	500
#endif

// How long the frame probes may take before the action that needs their answer
// is dropped: WM_NCACTIVATE before a capture (an inactive window prints its
// client area wrong) and WM_NCHITTEST before a frame click (its code is what
// says whether the point is a caption button, a caption or a border).
#ifndef WINTEST_NCACTIVATE_TIMEOUT_MS
	#define WINTEST_NCACTIVATE_TIMEOUT_MS	250
#endif
#ifndef WINTEST_HITTEST_TIMEOUT_MS
	#define WINTEST_HITTEST_TIMEOUT_MS	250
#endif

// How long a process is given to go away once it has been asked to: after
// TerminateProcess, and at session shutdown after the WM_CLOSE round.
#ifndef WINTEST_KILL_WAIT_MS
	#define WINTEST_KILL_WAIT_MS		2000
#endif

// How long a send_message may wait for the target thread: the cap on the
// caller's own timeout_ms, and the most a single message send can block the
// agent thread for.
#ifndef WINTEST_SEND_TIMEOUT_MS_MAX
	#define WINTEST_SEND_TIMEOUT_MS_MAX	30000
#endif
// The timeout send_message waits with when the caller does not name one.
#ifndef WINTEST_SEND_TIMEOUT_MS_DEFAULT
	#define WINTEST_SEND_TIMEOUT_MS_DEFAULT	2000
#endif

// The click, drag and chord timings: the gaps that let a control see a press
// before its release, and the steps a drag is cut into. A press and a release
// posted in the same millisecond arrive as one gesture to some controls, and a
// drag posted as one message is a jump, not a drag.
#ifndef WINTEST_CLICK_DOWN_MS
	#define WINTEST_CLICK_DOWN_MS		30
#endif
#ifndef WINTEST_CLICK_GAP_MS
	#define WINTEST_CLICK_GAP_MS		40
#endif
#ifndef WINTEST_DRAG_STEP_MS
	#define WINTEST_DRAG_STEP_MS		16
#endif
#ifndef WINTEST_CHAR_GAP_MS
	#define WINTEST_CHAR_GAP_MS		5
#endif

// The text buffers: the two job ones are what a walk of a deep or wide tree
// writes into, the value buffer holds one uia_action argument and the act buffer
// the line that action reports back.
#ifndef WINTEST_DESC_BUF
	#define WINTEST_DESC_BUF		(256 * 1024)
#endif
#ifndef WINTEST_UA_BUF
	#define WINTEST_UA_BUF		(512 * 1024)
#endif
// The larger of the two: the agent thread keeps one scratch this big and both
// walks write into it (tools.c), so neither costs a malloc per call.
#define WINTEST_READ_BUF	(WINTEST_UA_BUF > WINTEST_DESC_BUF ? WINTEST_UA_BUF : WINTEST_DESC_BUF)
#ifndef WINTEST_VALUE_BUF
	#define WINTEST_VALUE_BUF		1024
#endif
#ifndef WINTEST_ACT_BUF
	#define WINTEST_ACT_BUF		4096
#endif

// A window title and a class name, as long as the tools will quote, and the
// length of one sentence of explanation (the session notes, the tool replies).
#ifndef WINTEST_TITLE_CAP
	#define WINTEST_TITLE_CAP		512
#endif
#ifndef WINTEST_CLASS_CAP
	#define WINTEST_CLASS_CAP		256
#endif
#ifndef WINTEST_NOTE_LEN
	#define WINTEST_NOTE_LEN		192
#endif

// How many children a control walk reports (describe_window's texts block), and
// how many elements the one-level UIA walk of that block looks at.
#ifndef WINTEST_TEXT_CHILD_CAP
	#define WINTEST_TEXT_CHILD_CAP		200
#endif
#ifndef WINTEST_PEEK_CHILD_CAP
	#define WINTEST_PEEK_CHILD_CAP		30
#endif

// The longest command line wintest builds for CreateProcess, and the most keys
// one press_keys chord may hold.
#ifndef WINTEST_CMDLINE_CAP
	#define WINTEST_CMDLINE_CAP		8192
#endif
#ifndef WINTEST_MAX_CHORD_KEYS
	#define WINTEST_MAX_CHORD_KEYS		32
#endif

// How long a chord's keys stay down before they are released, and the most a
// caller may ask for. The default is one comfortable frame: an app that reads a
// key's *state* (SDL_GetKeyboardState, GetAsyncKeyState, DirectInput) rather
// than its events sees nothing of a key that is up again before its next poll.
// A game polling at 60 Hz needs the key down for at least one of its frames, so
// callers driving a game pass hold_ms themselves.
#ifndef WINTEST_KEY_HOLD_MS
	#define WINTEST_KEY_HOLD_MS		20
#endif
#ifndef WINTEST_HOLD_MAX_MS
	#define WINTEST_HOLD_MAX_MS		10000
#endif

// The smallest scale a recording halves to: below this a frame is not worth its
// bytes.
#ifndef WINTEST_MIN_SCALE
	#define WINTEST_MIN_SCALE		0.125
#endif

// A 32bpp bitmap's bytes per pixel, and the slack added to the raw size when
// guessing how much room its PNG needs: libpng's header and filters fit well
// inside 64 KiB for any image wintest captures, and the write callback grows the
// buffer if the guess is short anyway.
#define WINTEST_BMP_BPP		4
#define WINTEST_PNG_SLACK	(64u * 1024)

// The number of elements in an array. One spelling: it used to be three
// identical #defines, one per .c file that needed it.
#define WINTEST_COUNTOF(a) (sizeof (a) / sizeof *(a))

// The NT status codes the launch path reads a child's exit code with. w64devkit's
// headers carry neither, so they are named here; a header that does define them
// wins.
#ifndef STATUS_DLL_INIT_FAILED
	#define STATUS_DLL_INIT_FAILED	0xC0000142L
#endif
// The severity bit of an NTSTATUS: set when the code is a failure. A failure from
// a process wintest started is a fault inside that process, not a desktop problem.
#ifndef WT_STATUS_SEVERITY_BIT
	#define WT_STATUS_SEVERITY_BIT	0x80000000L
#endif


//
//	session state (desktop.c)
//

extern HDESK wintest_desktop;		// the agent desktop, open for the process lifetime
extern double wintest_scale;		// session coordinate scale, (0, 1]; 1.0 = real pixels


//
//	bitmap
//

struct wintest_bmp {
	size_t w;
	size_t h;
	uint8_t* px;			// 32bpp BGRA, top-down, stride == w * 4
};


//
//	window info
//

struct wintest_window {
	HWND hwnd;
	DWORD pid;
	char title[WINTEST_TITLE_CAP];
	char cls[WINTEST_CLASS_CAP];
	RECT rect;			// real screen pixels on the agent desktop
	bool minimized;
	bool front;			// frontmost of its set: the desktop's active window
};


//
//	agent thread and job queue (desktop.c)
//

// A job runs on the agent thread, whose current desktop is the agent desktop.
// Returns the job's status: 0 success, negative failure.
//
//NOTE: the codes below are the ones the tool layer answers with something better
//NOTE than a bare "failed (status N)". They are names, not literals, so an
//NOTE omitted case is a compile error at the switch and not a silent fallthrough
//NOTE to the generic message.
enum wintest_job_err {
	WT_EH_NOT_ON_DESKTOP	= -100,	// not a window on the agent desktop
	WT_EH_UIA_REFUSED	= -101,	// the app's UI thread is not answering, so UI Automation was refused
	WT_EH_ABANDONED		= -102,	// the job outlived the deadline: the agent thread was wedged and retired
	WT_EH_CAPTURE_ABANDONED	= -103	// the window's thread did not answer within the capture deadline
};
typedef int (*wintest_jobfn) (void* arg);

// Start the agent thread on wintest_desktop. 0 success, negative failure.
extern int wintest_agent_start (void);

// Post fn/arg to the agent thread and block until it finished; returns its
// status. Only the server thread calls this (mcpc serves one request at a
// time), so the queue is a single slot.
//
//NOTE: arg_size is the size of the caller's block; the job runs on a copy of
//NOTE: it and the finished block is copied back (see the note in desktop.c for
//NOTE: why). Pass 0 when there is nothing to hand back, as for a job that only
//NOTE: acts.
//
//NOTE: a job that outlives WINTEST_JOB_DEADLINE_MS is abandoned: the wedged
//NOTE: agent thread is retired and a replacement takes the queue, and the call
//NOTE: returns -102. The caller's block keeps no results then, and the job's
//NOTE: copy is leaked along with the thread that still points at it.
extern int wintest_agent_run (wintest_jobfn fn, void* arg, size_t arg_size);

// How long a job may take before the agent thread is called wedged.
#ifndef WINTEST_JOB_DEADLINE_MS
	#define WINTEST_JOB_DEADLINE_MS	30000
#endif

// How many wedged agent threads are replaced before the server stops starting
// replacements. Each wedge comes from a different hung app, so this is not a
// leak guard so much as a stop sign.
#ifndef WINTEST_AGENT_REPLACEMENTS
	#define WINTEST_AGENT_REPLACEMENTS	8
#endif

// Drain pending window messages (foreground changes settle while a job waits).
extern void wintest_pump (void);

// Why the agent thread died (desktop attach failed), or "" while healthy. The
// tool layer prints this when wintest_agent_run fails without running a job:
// the job never executes, so nothing else can report the cause.
extern const char* wintest_agent_dead_reason (void);

// Run fn on a thread of its own and wait at most deadline_ms for it. 1 when it
// finished in time (fn's return value lands in *result, when given), 0 when the
// wait ran out and the call was abandoned: the thread is still running and
// still points at arg, so it and its arguments are leaked rather than freed
// under it (see desktop.c).
extern int wintest_run_bounded (void* (*fn) (void*), void* arg, DWORD deadline_ms,
				void** result);

// Build the si.lpDesktop string: station-qualified "<station>\<desktop>" when
// the station name is known, the bare "<desktop>" otherwise. 0 success, -1
// when the result does not fit in cap wchars (dst untouched). For tests.
extern int wintest_make_lpdesktop (wchar_t* dst, size_t cap, const wchar_t* station,
				   const wchar_t* desktop);


//
//	desktop lifecycle, launch, enumeration (desktop.c)
//

// Create (or reopen a leftover) agent desktop and register launched pids.
// 0 success, negative failure.
extern int wintest_desktop_init (void);

// WM_CLOSE every launched app's windows, wait briefly, terminate survivors,
// close the desktop. Idempotent.
extern void wintest_desktop_cleanup (void);

// Drop the session's state when its last app exits or crashes: the launch jobs
// and their trees go, the desktop stays. The server keeps serving, so the next
// launch starts a fresh session on the same desktop instead of finding a dead
// server. The kill-on-close job still makes the server's death end the app.
extern void wintest_session_reset (void);

//
//	audio muting (audio.c) and the session's pid set (desktop.c)
//

// The pids of every launched app and anything it spawned, across all live
// launches. The audio watcher matches audio sessions' processes against this set
// and mutes the matches, so a launched app cannot make sound on the user's
// speakers. Fills out with at most cap pids, deduplicated; returns the count.
extern size_t wintest_app_pids (DWORD* out, size_t cap);

// Start / stop the background audio-mute watcher. Start is idempotent and best
// effort (a failure only means apps are not muted); stop waits briefly for the
// watcher to land and is safe when it never ran. The watcher mutes unconditionally
// and repeatedly — there is no per-app control and no MCP tool by design.
extern void wintest_audio_start (void);
extern void wintest_audio_stop (void);

//
//	output capture (output.c)
//
//	Every launched app's stdout/stderr go to anonymous pipes whose write ends
//	the child inherits; this section owns the read ends, drains them into
//	per-app ring buffers on reader threads, and serves get_output/grep_output.
//	An entry outlives its app: after both streams EOF it retires to pure data
//	(only the rings) and is kept WINTEST_OUTPUT_KEEP_MS after the exit — a
//	crashed app's output is exactly what the agent wants to inspect afterwards.

// The ring cap per stream and the post-exit keep time; both overridable so a
// test build can run the sweep in seconds (like WINTEST_IDLE_MS).
#ifndef WINTEST_OUTPUT_CAP
	#define WINTEST_OUTPUT_CAP		65536
#endif
#ifndef WINTEST_OUTPUT_KEEP_MS
	#define WINTEST_OUTPUT_KEEP_MS	(5 * 60 * 1000)
#endif

// The two streams, as the tools name them.
enum wintest_output_stream_id {
	WOUT_STDOUT = 0,
	WOUT_STDERR = 1,
	WOUT_BOTH	= -1,		// both streams, stdout first
};

// One stream's accounting, for the peek/stats replies.
struct wintest_output_stats {
	bool running;			// the root pid is still alive
	uint64_t seq;			// the entry's clear counter (0 = no entry): a
					// poller watches it to tell "cleared under me"
					// (seq moved) from "new output" (total moved)
	uint64_t total[2];		// bytes ever written per stream
	uint64_t kept[2];		// bytes in the ring per stream
	uint64_t evicted[2];		// bytes dropped at the head per stream
	uint64_t evicted_lines[2];	// complete lines (counted by their '\n') among
					// the dropped bytes per stream
	uint64_t lines[2];		// lines kept per stream (1-based numbering's
					// total; line 1 is partial when evicted)
};

// One grep hit: a matching line's number (1-based over the kept content — the
// same space get_output's `line` addresses), its absolute byte offset, and its
// text. Either number feeds the other tool: @line into get_output {line},
// @off into get_output {mode:'bytes', offset}.
struct woutput_grep_hit {
	uint64_t line;
	uint64_t off;
	const char* text;
};

// One stream's grep result: hits (up to WOUTPUT_GREP_MAX), how many more were
// left unshown, and how many complete lines ring eviction at the head lost
// (0 when nothing was dropped).
#define WOUTPUT_GREP_MAX 256
struct woutput_grep_result {
	struct woutput_grep_hit hits[WOUTPUT_GREP_MAX];
	size_t nhits;
	uint64_t more;
	uint64_t dropped_lines;
};

// Register pid's capture: the read ends of its stdout/stderr pipes (desktop.c
// made them at launch and hands them over after CreateProcessW) and one reader
// thread per pipe. 0 on success, negative on failure — a failure only means the
// app runs uncaptured, never that the launch failed. A pid already in the table
// (system pid reuse) has its stale entry dropped first; table pressure evicts
// the oldest finished entry.
extern int wintest_output_attach (DWORD pid, HANDLE out_rd, HANDLE err_rd);

// Tear one entry down completely (threads, handles, rings) and forget it. Safe
// on an unknown or already-retired pid. detach_all does every entry — shutdown
// calls it; the keep-timer tick and the expedited clear call neither directly.
extern void wintest_output_detach_pid (DWORD pid);
extern void wintest_output_detach_all (void);

// The keep-timer sweep, from the agent thread's idle tick: drop every finished
// entry kept at least WINTEST_OUTPUT_KEEP_MS after its exit. Running entries
// never expire.
extern void wintest_output_tick (ULONGLONG now);

// Fill out with pid's per-stream accounting and whether its root is alive.
extern void wintest_output_stats_get (DWORD pid, struct wintest_output_stats* out);

// Copy the sanitized slice of one stream from absolute byte offset `off`, at
// most `want` bytes (0 = to the end), into buf (NUL-terminated). *from_off is
// where the slice really starts (>= off when bytes were dropped at the head),
// *to_off one past its last byte — the next page's offset. Returns the bytes
// copied, or (uint64_t) -1 when pid has no entry.
extern uint64_t wintest_output_read (DWORD pid, int which, uint64_t off, size_t want,
				     char* buf, size_t cap, uint64_t* from_off,
				     uint64_t* to_off);

// Copy lines [line, line+count) of one stream — the tools' default addressing
// space: 1-based over the ring's kept content, count == 0 means "to the end",
// a negative line counts from the end (tail-style; clamped to line 1 with
// *clamped_head set). scratch must hold WINTEST_OUTPUT_CAP + 1 bytes (the ring
// is copied linearly into it). *from_off/*to_off are the slice's absolute byte
// offsets, *nl the lines it holds. Returns the bytes copied, (uint64_t) -1
// when pid has no entry, or 0 with *nl == 0 when the start line is past the
// end (the tool answers "no line N").
extern uint64_t wintest_output_read_lines (DWORD pid, int which, int64_t line,
					   size_t count, char* scratch, char* buf,
					   size_t cap, uint64_t* from_off,
					   uint64_t* to_off, size_t* nl,
					   bool* clamped_head);

// Empty one stream's ring (which == WOUT_BOTH empties both) and reset its
// offset space. 0 = unknown pid; 1 = the entry was released on the spot (it
// was finished and both streams are now empty — the timer is not consulted);
// 2 = it stays until the keep-timer says otherwise.
extern int wintest_output_clear (DWORD pid, int which);

// Grep one stream's ring (or both) for lines containing pat, case-insensitive
// ASCII-folded substring per line — no regex — within the scan range [line,
// line+count) (count == 0 means "to the end"; a negative line counts from the
// end, the same rules as wintest_output_read_lines). res0/res1 receive stdout's
// and stderr's results (pass NULL for a stream not asked for); scratch must
// hold WINTEST_OUTPUT_CAP + 1 bytes. Hits carry both their line number and
// their byte offset. Returns the streams scanned, or -1 when pid has no entry.
extern int wintest_output_grep (DWORD pid, const char* pat, int which, int64_t line,
				size_t count, char* scratch,
				struct woutput_grep_result* res0,
				struct woutput_grep_result* res1);

// One entry's line for list_outputs: identity plus the accounting the stats
// carry, so a multi-app session can be surveyed without tracking pids by hand.
struct wintest_output_entry {
	DWORD pid;			// the launch's root pid
	uint64_t seq;			// the entry's clear counter
	bool running;			// the root pid is alive
	bool done;			// both streams EOF'd (retained after the exit)
	uint64_t lines[2];		// lines kept per stream
	uint64_t total[2];		// bytes ever written per stream
	uint64_t kept[2];		// bytes in the ring per stream
	uint64_t evicted[2];		// bytes dropped at the head per stream
	uint64_t evicted_lines[2];	// complete lines among the dropped bytes per stream
};

// Fill out[] with up to cap entries of the table's inventory and return how
// many were filled (list_outputs' whole job).
extern size_t wintest_output_list (struct wintest_output_entry* out, size_t cap);

// The root pid an entry is keyed by for a pid the agent knows (exact match;
// entries outlive their launch trees), or 0 when there is none. desktop.c's
// tree scan maps descendant pids to their root before calling in here.
extern DWORD wintest_output_root (DWORD pid);

// The root pid whose captured output belongs to pid: an exact match in the
// output table first, else the live launch tree that holds pid mapped to its
// root (a descendant pid), 0 when neither knows it. Every get_output /
// grep_output call resolves through here.
extern DWORD wintest_output_root_for (DWORD pid);

// True when pid has an output entry (running, finished or retained).
extern bool wintest_output_has (DWORD pid);


//
//	debug sessions (debug.c)
//
//	`launch debug:1` resumes the app on its normal schedule, then gdb is
//	spawned on the agent desktop and attaches to the running process (the
//	app keeps its real pid, its launch job, its hook and its output capture);
//	one `continue&` puts it back on its schedule and the `debug` tool drives
//	gdb from here (console commands — this gdb has no MI command table).
//	Resume-then-attach, never run-model: attaching to a
//	CREATE_SUSPENDED process is broken on this stack, and gdb running the app
//	itself would move every pid the session knows.

// The session table's cap: debugged apps are the exception, not the rule.
#ifndef WINTEST_MAX_DEBUG
	#define WINTEST_MAX_DEBUG	32
#endif

// The gdb override main.c's --gdb= stores; debug.c keeps it (NULL = not
// given). The resolution is --gdb=PATH, then the WINTEST_GDB_PATH env var,
// then gdb.exe on PATH — every candidate existence-checked, first hit wins,
// and the CLI override beats the env var. No path is hardcoded: a machine
// whose gdb is nowhere on PATH sets --gdb= or WINTEST_GDB_PATH.
extern void wintest_debug_set_gdb (const char* path);

// Resolve the gdb path (--gdb=PATH, then WINTEST_GDB_PATH, then PATH's
// gdb.exe — every candidate existence-checked, so a named path that is not
// there is a miss like any other) into out; false when there is none. The
// launch resolves through wintest_debug_start instead of probing first: a
// debug:1 launch with no gdb still launches the app, un-debugged, and the
// launch reply says so.
extern bool wintest_debug_probe_gdb (char* out, size_t cap);

// One session's state for the status reply and the launch note.
struct wintest_debug_info {
	bool have;			// the pid resolved to a session
	bool app_alive;			// the app's pid is still alive
	bool gdb_alive;			// the gdb process is still alive
	DWORD gdb_pid;			// the gdb process behind the session (0 = none)
	char state[16];			// attaching/running/stopped/exited/failed
	char fail[256];			// why FAILED ("" otherwise)
	uint64_t stop_total;		// stops since the session started
	uint64_t stop_seen;		// stops since the last drain
	size_t nevents;			// async events held, pre-drain
	uint64_t dropped;		// events dropped at the ring's cap, ever
};

// Start the session for pid (the app is already resumed): spawn gdb on the
// agent desktop, attach, continue. `job` is the launch's job object (gdb
// joins it through a handle of its own). 0 attached and running; -1 no gdb
// found anywhere — the app runs un-debugged and the launch reply says so;
// -2 the attach failed — the app keeps running un-debugged and the entry
// stays FAILED for status. When note/notecap are given, the launch reply's
// one-line debug note is written there for the two ways a configured gdb
// source (--gdb=PATH or WINTEST_GDB_PATH) can be wrong: it names no file and
// another gdb was used instead (the note says which), or it names no file and
// no gdb is there at all (the note says the server's configuration is wrong).
// Empty otherwise.
extern int wintest_debug_start (DWORD pid, HANDLE job, char* note, size_t notecap);

// True when pid has a debug session (exact match on the launch's root pid;
// the tool layer maps descendant pids through the launch tree first).
extern bool wintest_debug_has (DWORD pid);

// Fill out with pid's session state (liveness answered with OpenProcess
// outside the lock, the output tools' pattern).
extern void wintest_debug_info_get (DWORD pid, struct wintest_debug_info* out);

// Send one gdb command (console-style; this gdb has no MI command table) and
// wait (bounded) for its response record. 0 with the record's body in out, -1
// no session, -2 the write failed or a command is already in flight, -3 the
// response did not arrive in time (a late one lands in the event ring, never in
// the next command's slot: tokens are unique per session). When text/textcap are
// given, the console text the command produced (gdb answers bt, print, info
// threads, x/... with '~' records, not in the '^' body) is copied there.
extern int wintest_debug_exec (DWORD pid, const char* cmd, char* out, size_t cap,
			       int timeout_ms, char* text, size_t textcap);

// Wait up to timeout_ms for the next inferior stop. True when one arrived,
// with how many stops it counted in *new_stops (the caller's baseline is the
// stop_seen counter the drains reset).
extern bool wintest_debug_wait_stop (DWORD pid, int timeout_ms, uint64_t* new_stops);

// Copy the session's async events (stops, signals, console text — the noise
// gdb emits on attach is filtered at the source) into buf as one "<kind>
// <text>" line each, then the dropped/stop counters since the last call, and
// reset them — the replies' leading note. Returns the bytes written.
extern size_t wintest_debug_drain (DWORD pid, char* buf, size_t cap);

// Detach and drop one session (the app keeps running, un-debugged): a clean
// console `detach` first, then the deterministic terminate. 0 done, -1 no
// such session.
extern int wintest_debug_detach_pid (DWORD pid);

// Drop every session (shutdown calls it; no console detach — the terminate is
// the guarantee).
extern void wintest_debug_detach_all (void);

// The agent desktop's name. main() always sets it: a pid-suffixed default when
// --desktop= was not given (two servers on one desktop would fight over its
// foreground and tear down each other's windows), or the name asked for, which
// is reused on purpose. A name another security context already owns cannot be
// opened (err 5), so a second server picks its own. Wide, like the Win32
// desktop API.
extern const wchar_t* wintest_desktop_name;

// The si.lpDesktop string desktop_init built: station-qualified
// "<station>\<desktop>" when the station name is known, the bare desktop name
// otherwise (see wintest_make_lpdesktop). Children — launched apps and the
// gdb debug sessions — are pointed at it by CreateProcess's STARTUPINFOW;
// exported because debug.c spawns gdb the same way the launch spawns apps.
extern wchar_t wintest_lp_desktop[160];

// True when hwnd is a top-level window of the agent desktop.
extern bool wintest_window_on_desktop (HWND hwnd);

// Visible, not a tool window, not cloaked, not zero-size — what counts as a
// window the agent may see and address.
extern bool wintest_window_shows (HWND hwnd);

// Window title and class name as UTF-8, through the W entry points: the A
// ones narrow through the ANSI code page and turn every non-ASCII character
// (an em-dash in a title, say) into '?'. out receives a NUL-terminated prefix
// of the text, cut on whole characters when it does not fit cap; returns the
// byte length, 0 when there is no text (title) or the name is unreadable
// (class), -1 on failure.
extern ssize_t wintest_window_title_utf8 (HWND hwnd, char* out, size_t cap);
extern ssize_t wintest_window_class_utf8 (HWND hwnd, char* out, size_t cap);

// The conversion the two above are built on: n wchar (no terminator required)
// to UTF-8 in out, cut on whole characters until it fits cap-1 bytes.
// Returns the byte length, 0 when nothing fits, -1 on failure.
extern ssize_t wintest_wtext_to_utf8 (const wchar_t* w, int n, char* out, size_t cap);

// Launch path (with args and optional cwd) on the agent thread so the child
// inherits the desktop, then poll up to wait_ms for the first visible window of
// the child OR of any process it spawns (launcher, bootstrapper, IFEO shim and
// Store-stub pattern: the created process may show its window through a child).
// The process exiting first ends the wait early — but only when nothing it
// spawned is still alive; a launcher that exits right after spawning keeps the
// wait going. `hook` puts the input hook in the app once its window is up (see
// wintest_launch_hook); 0 leaves it unhooked and everything else unchanged.
// When hook_note_out is given, the launch reply's one-line hook note lands
// there (empty = nothing to tell): every way an app ends up unhooked — or
// hooked after a WINTEST_HOOK_DLL miss — is named there instead of failing
// anything. debug_note_out likewise carries the --gdb= override's fate when
// one was configured and not used (or not found at all). On success
// *pid_out gets the child pid; 0 = a window of the child
// or of a process it spawned is up (*window_pid_out, when given, says which pid
// showed it, and *desc_pid_out the first live descendant pid when the child
// itself is gone), 1 = timed out (the app may simply be slow, or show its window
// on a desktop we cannot reach), 2 = the process exited with no live descendant
// and never showed a window — *exit_code_out (when given) carries its exit code:
// 0xC0000142 there means the child could not initialize on the desktop
// (window-station/desktop access or desktop-heap exhaustion, MS KB 184802),
// negative = -Win32Error from CreateProcess.
//NOTE: there is no off-thread wrapper: every caller is already on the agent
//NOTE thread (inside its own job), and the job queue is single-slot, so a
//NOTE second hop would only deadlock-fail.
extern int wintest_launch_agent (const char* path, const char* const* args, size_t nargs,
				 const char* cwd, int wait_ms, int hook, int debug,
				 DWORD* pid_out, DWORD* exit_code_out, DWORD* window_pid_out,
				 DWORD* desc_pid_out, int* debug_rc_out,
				 char* hook_note_out, size_t hook_note_cap,
				 char* debug_note_out, size_t debug_note_cap);

// The image base name of pid into buf, or "" when it cannot be read (exited,
// access denied, or a protected process).
extern void wintest_proc_name (DWORD pid, char* buf, size_t cap);

// Build the UTF-16 command line for CreateProcessW: forward slashes in path
// become backslashes (CreateProcess rejects '/'), then each arg is quoted as
// needed. Returns a malloc'd null-terminated string, or NULL on failure.
extern wchar_t* wintest_launch_cmdline (const char* path, const char* const* args,
					size_t nargs);

// Collect top-level windows of the agent desktop into out (at most cap).
// Returns the count, or -1 on failure.
extern ssize_t wintest_list_windows (struct wintest_window* out, size_t cap);


//
//	window operations (winops.c)
//

// Attach our input state to the window's input thread without changing
// foreground. Returns the attached thread id, or 0 when nothing was attached
// (pass the result to wintest_detach).
extern DWORD wintest_attach_input (HWND hwnd);

// Attach our input state to the window's input thread and make it foreground on
// the agent desktop. Returns the attached thread id, or 0 when nothing was
// attached (pass the result to wintest_detach).
extern DWORD wintest_attach_foreground (HWND hwnd);
extern void wintest_detach (DWORD tid);

extern int wintest_window_move (HWND hwnd, int x, int y);	// real pixels
extern int wintest_window_resize (HWND hwnd, int w, int h);	// real pixels
extern int wintest_window_minimize (HWND hwnd);
extern int wintest_window_maximize (HWND hwnd);
extern int wintest_window_restore (HWND hwnd);
extern int wintest_window_bring_to_front (HWND hwnd);
// WM_CLOSE, wait up to timeout_ms, terminate the process if still alive.
extern int wintest_window_close (HWND hwnd, int timeout_ms);
// Terminate a process and wait for it to go: 0 gone, -1 could not be signalled
// (no such process, access denied), WINTEST_KILL_SURVIVED signalled but alive.
#define WINTEST_KILL_SURVIVED	(-2)
extern int wintest_kill_pid (DWORD pid);
// Poll until a window matches (any of pid / title_contains / class given),
// timeout_ms budget; 0 success with out filled, -1 timeout/failure.
extern int wintest_wait_for_window (DWORD pid, const char* title_contains, const char* cls,
				    int timeout_ms, struct wintest_window* out);

//
//	inspection (winops.c) — all agent-thread
//

// One text block about a window: identity (hwnd, pid, thread, class, title),
// GWL_STYLE/GWL_EXSTYLE, owner/parent, z-order index among the desktop's
// top-level windows, frame/client/DWM-bounds geometry (scaled + real), state
// flags (visible, minimized, cloaked, zoomed), thread responsiveness and the
// thread's focus chain (GetGUIThreadInfo) plus the capture window.
// Formatted like wintest_get_text; 0 success, negative failure.
extern int wintest_describe_window (HWND hwnd, char* out, size_t cap, size_t* len_out);

// Does the window's UI thread answer a message within 500 ms? UI Automation
// blocks forever on an app that has stopped pumping, so the UIA entry points
// ask this first and refuse instead of waiting.
extern bool wintest_thread_answers (HWND hwnd);

// The window's frame rect: DWM extended frame bounds, GetWindowRect as the
// fallback, false when neither answers. The bounds capture grabs as an image
// and the bounds input maps image-space clicks through, so all three live on
// one rect or clicks land off the pixels the agent sees.
extern bool wintest_frame_rect (HWND hwnd, RECT* out);

//
//	what happened to the apps, and their idle clocks (desktop.c)
//

// Take the queued news about the launched apps (an exit the agent did not ask
// for, a crash, an idle close) into out, one line each, and clear the queue.
// The tool layer puts it at the top of the next response: nothing here is
// pushed to a client, so news that waits is news the agent never hears.
extern void wintest_take_notes (char* out, size_t cap);

// The agent did something to this window's app (a tool naming the window, or
// naming its pid): its idle clock starts again, and after WINTEST_IDLE_MS of
// silence wintest closes it.
extern void wintest_touch_window (HWND hwnd);
extern void wintest_touch_pid (DWORD pid);
extern void wintest_touch_all (void);

// The agent asked this app to end (close_window, kill, an idle close): its exit
// is then not news — unless it crashed on the way out, which always is.
extern void wintest_expect_window (HWND hwnd);
extern void wintest_expect_pid (DWORD pid);

// SendMessageTimeoutW with SMTO_ABORTIFHUNG on the agent thread. When text
// (UTF-8) is given, lparam becomes a UTF-16 buffer of that string (WM_SETTEXT
// style); otherwise lparam travels as-is. 0 = the send completed (check
// *timed_out and *ret_out for the outcome), negative = it never went out.
extern int wintest_send_message (HWND hwnd, UINT msg, ULONGLONG wp, ULONGLONG lp,
				 const char* text, int timeout_ms, ULONGLONG* ret_out,
				 bool* timed_out);


//
//	input synthesis (input.c) — coordinates are screenshot-pixel-space image points
//	(0,0 = top-left of the window's delivered image; see input.c)
//

// Which path an input call takes. Every input tool takes an optional `mode`.
enum wintest_input_mode {
	WINTEST_INPUT_MODE_AUTO = 0,	// post messages, and feed the hook when there is one
	WINTEST_INPUT_MODE_MESSAGES = 1,	// post messages only: the pre-hook behaviour
	WINTEST_INPUT_MODE_HOOK = 2	// feed the hook only: no posted message at all
};

extern int wintest_input_move (HWND hwnd, int x, int y, int mode);
// *frame_out, when not NULL, receives what a frame point was: the command posted
// ("WM_CLOSE", "SC_MINIMIZE", ...) for the caption's buttons, or the hit code's
// name when the point is a gesture wintest does not synthesise. NULL for client
// points. See wintest_input_click's implementation for why gestures are left
// alone rather than replayed as WM_NCLBUTTONDOWN.
extern int wintest_input_click (HWND hwnd, int x, int y, const char* button, int clicks,
				int mode, const char** frame_out);
extern int wintest_input_drag (HWND hwnd, int x1, int y1, int x2, int y2,
			       const char* button, int duration_ms, int mode);
extern int wintest_input_scroll (HWND hwnd, int delta, int mode);	// positive = up, in wheel notches
//NOTE: the wheel's delta travels in a *signed 16-bit field* of the message (the
//NOTE high word of wParam) already multiplied by WHEEL_DELTA (120), so one
//NOTE message carries at most 32767/120 notches. Past that the product no longer
//NOTE fits the field and the wheel spins the other way — measured with
//NOTE smoke/msglog: 273 notches arrived as +273, and 274 (the high word 0x8070)
//NOTE arrived as -272.
#define WINTEST_WHEEL_MAX	273
// One type_text call types this many UTF-16 units at most; a longer text is
// refused whole (wintest_input_type_text returns -2) rather than typed half.
#define WINTEST_TYPE_CHARS	4096
extern int wintest_input_type_text (HWND hwnd, const char* text, int mode);	// UTF-8
// Chord: press all keys in order, hold them hold_ms, release in reverse. Key
// names: modifier and special names (ctrl, alt, shift, win, enter, esc, tab,
// space, backspace, delete, insert, home, end, pgup, pgdn, arrows, f1..f24) or
// single letters and digits — in their own case, so "A" types a capital.
// hold_ms 0 means the default (WINTEST_KEY_HOLD_MS). An app that reads a key's
// state rather than its events needs a hold long enough to span one of its
// frames; see WINTEST_KEY_HOLD_MS.
extern int wintest_input_press_keys (HWND hwnd, const char* const* keys, size_t nkeys,
				     int hold_ms, int mode);

// Forget the point the wheel is aimed at (the last point the agent touched in a
// window): the session's apps are gone, and a recycled top-level handle is not
// the window that was touched.
extern void wintest_forget_point (void);

// Key name to virtual-key code; *unicode gets true for letters/digits typed
// via WM_CHAR. 0 when the name is unknown. For tests.
extern WORD wintest_key_lookup (const char* name, bool* unicode);

// Which window an image point lands on, through the same mapping input uses
// (frame rect, session scale): the child under the point (with the point in
// that child's client space), or the top-level window itself when no child
// covers it. *frame_out gets the DWM frame rect the mapping went through.
// *nc_out gets the window's WM_NCHITTEST code when the point is on the frame
// (the caption, its buttons, a border) and 0 inside the client area — that is
// the code a non-client click is posted with. NULL when the point cannot be
// mapped (no frame bounds).
extern HWND wintest_hit_test (HWND hwnd, int x, int y, POINT* client_out,
			      RECT* frame_out, int* nc_out);

// The name of a WM_NCHITTEST code ("HTCAPTION", "HTCLOSE", ...), for reports;
// anything outside the standard vocabulary comes back as a generic phrase.
extern const char* wintest_hit_name (int code);


//
//	the input hook (hook.c)
//
//	wintest injects its hook DLL into the apps it launches, resolved in this
//	order: the --hook=PATH override when it names a file, else WINTEST_HOOK_DLL
//	when it names a file, else wintest_hook.dll beside the executable, else the
//	one in its hook\ subdirectory — every candidate existence-checked, first hit
//	wins, the CLI override beating the env var; a candidate that names no file
//	falls through to the next and the launch reply says so, and with no DLL
//	anywhere the app runs unhooked — never a launch failure. The DLL patches the user32 input imports it knows
//	(GetAsyncKeyState, GetKeyState,
//	GetRawInputData, RegisterRawInputDevices, GetRawInputBuffer, GetQueueStatus,
//	MsgWaitForMultipleObjects(+Ex), GetForegroundWindow, GetKeyboardState,
//	SetKeyboardState) and the cursor's six calls (ClipCursor, SetCursorPos,
//	ShowCursor, GetCursorPos, GetClipCursor) in every loaded module, and reads
//	this process's synthetic state from a shared block named after the app's pid.
//	That reaches the paths a posted message cannot: apps that poll key state, apps
//	that read raw mouse deltas (an FPS in relative mouse mode), apps whose raw
//	input thread waits on a queue flag nothing posts, and apps that gate raw input
//	on being the desktop's foreground window — which on a private desktop it never
//	is.
//	The cursor and keyboard-state calls are the exception to falling through: the
//	app is given a cursor and a keyboard of its own — the virtual cursor (position,
//	clip, ShowCursor's counter, anchored here on every pointer primitive through
//	wintest_hook_set_cursor) and the agent's key state only — because the clip
//	rectangle ClipCursor sets is session state, and an app here would otherwise
//	hold the cursor the user is moving, or read the machine's physical keyboard.
//

// How long the injected LoadLibraryW may take before wintest stops waiting for
// it. The app keeps loading either way; this only bounds the launch.
#ifndef WINTEST_HOOK_INJECT_MS
	#define WINTEST_HOOK_INJECT_MS	3000
#endif

// Create the block for a pid. Called while the child is suspended, so the DLL can
// open it by its own pid with no race. 0 success, negative failure.
extern int wintest_hook_block_new (DWORD pid);

// Forget a pid's block: the app is gone, or the session ended with it.
extern void wintest_hook_drop_pid (DWORD pid);
extern void wintest_hook_drop_all (void);

// The block's view for a pid, or NULL when the app was not hooked.
extern struct wintest_hook_abi* wintest_hook_for_pid (DWORD pid);

// The hook DLL override main.c's --hook= stores; hook.c keeps it (NULL = not
// given). It is checked before WINTEST_HOOK_DLL and the default locations, so
// the CLI beats the env var; a path that names no file falls through like any
// other miss. argv lives as long as the process, so the pointer is kept as-is.
extern void wintest_hook_set_dll (const char* path);

// Load the hook DLL into a process wintest launched. 0 injected, negative why
// (-1 no DLL to inject, -2 a 32-bit target, -3 the write or the thread failed,
// -4 the load did not finish in time). When note/notecap are given, the
// launch reply's one-line hook note is written there on the -1 path and when a
// configured source (--hook=PATH or WINTEST_HOOK_DLL) missed and a fallback
// was used (untouched otherwise). Never a launch failure: the app keeps
// running and is driven through the message path.
extern int wintest_hook_inject (HANDLE hproc, DWORD pid, char* note, size_t notecap);

// The feeds. Each takes the call's mode: WINTEST_INPUT_MODE_MESSAGES skips it,
// the other two write the block. An app with no block costs one table lookup, so
// AUTO needs no decision of its own. A key's `down` sets the level and marks the
// change; a motion is the *delta* raw input wants, which a posted WM_MOUSEMOVE
// cannot say; buttons are RI_MOUSE_* edges.
extern void wintest_hook_feed_key (HWND hwnd, int mode, WORD vk, bool down);
extern void wintest_hook_feed_motion (HWND hwnd, int mode, int dx, int dy);
extern void wintest_hook_feed_wheel (HWND hwnd, int mode, int notches);
extern void wintest_hook_feed_button (HWND hwnd, int mode, uint8_t edges);

// The virtual cursor's position, as the agent-desktop screen point the posted
// pointer message is derived from: what GetCursorPos answers from inside the app.
// One coherent cursor — the two can never disagree, because both come from this
// point. wintest re-anchors on every pointer primitive; the app's own SetCursorPos
// moves the cursor between feeds.
extern void wintest_hook_set_cursor (HWND hwnd, int mode, POINT screen);

// The virtual screen profile (set_screen): the geometry a hooked app's metrics
// and display-enumeration stubs report. Unset is the default — the stubs fall
// through to the real machine. A launch snapshots whatever is stored; a change
// rewrites the live blocks and, through wintest_screen_notify, fires the
// display-change notifications at the running apps (window by window, never
// HWND_BROADCAST — the user's desktop must not hear them).
extern int wintest_screen_profile_set (int width, int height);
extern void wintest_screen_profile_clear (void);
extern bool wintest_screen_profile_get (int* width, int* height);
extern void wintest_screen_notify (int width, int height);

// The virtual clipboard (set_clipboard): the app's own clipboard, answered from
// its block alone — the DLL's stubs never fall through, so the user's clipboard
// is never the app's to read or write. One format at a time, the last write
// wins; the bytes are capped at WINTEST_HOOK_CLIP_CAP (hook/wintest_hook.h).
// The set writes post WM_CLIPBOARDUPDATE at the app's top-level windows, the
// way a real clipboard change reaches a listening app.
extern int wintest_clip_set (DWORD pid, uint32_t fmt, const uint8_t* bytes, size_t len);
extern int wintest_clip_set_all (uint32_t fmt, const uint8_t* bytes, size_t len);
extern int wintest_clip_get (DWORD pid, uint32_t* fmt, uint32_t* len, uint8_t* buf, size_t cap);

// The pids that have a block, up to cap; how many were copied. A broadcast's
// walk: the pid list a set-all or a per-app read goes around.
extern size_t wintest_hook_pids (DWORD* pids, size_t cap);

// The two lines describe_window appends. Both take the running length of the
// buffer (wintest_append's convention) and append a whole line, or nothing at
// all: detect says which input APIs the app imports (read out of its images, so
// it works on an app wintest could not hook), report says whether the hook is in
// and how often its stubs have fired.
extern void wintest_hook_detect (DWORD pid, char* out, size_t cap, size_t* n);
extern void wintest_hook_report (DWORD pid, char* out, size_t cap, size_t* n);


//
//	coordinate scaling (scale.c)
//

// Scaled-space coordinate to real pixels (session scale).
extern int wintest_real_coord (double scaled);
// Real pixels to scaled-space coordinate/extent.
extern int wintest_scaled_coord (int real);
// Box-average downscale of bmp by factor (0, 1); >= 1.0 is a no-op.
extern int wintest_bmp_scale (struct wintest_bmp* bmp, double factor);


//
//	capture (capture.c)
//

// Grab hwnd's full frame (DWM extended bounds) at real pixels. 0 success,
// -1 the capture failed (too large, gone), -2 the window's thread did not
// answer within WINTEST_CAPTURE_DEADLINE_MS and the grab was abandoned — that
// one is the app, not the window. It runs on a thread of its own precisely so
// the agent thread survives that (see capture.c).
#ifndef WINTEST_CAPTURE_DEADLINE_MS
	#define WINTEST_CAPTURE_DEADLINE_MS	3000
#endif
extern int wintest_capture_window (HWND hwnd, struct wintest_bmp* out);

// Composite the agent desktop: a canvas at the virtual screen's size when a
// set_screen profile is set, else the real desktop's bounds, filled opaque
// black, with every visible top-level window of the session's apps PrintWindow'd
// and blitted at its real position in z-order (back to front), clipped at the
// canvas edge — partial and fully-outside windows both handled. *nwindows gets
// how many were composited; skipped (name + reason) writes a "; "-joined list of
// the windows left out, truncated to skipcap. Runs on the calling (agent) thread;
// each window's grab is bounded like wintest_capture_window's, so one that stops
// answering is skipped and named rather than hanging the picture. 0 success.
extern int wintest_capture_desktop (struct wintest_bmp* out, int* nwindows,
				    char* skipped, size_t skipcap);
// Encode bmp as PNG into a malloc'd buffer; 0 success, negative failure.
extern int wintest_bmp_png (const struct wintest_bmp* bmp, uint8_t** png_out, size_t* len_out);


//
//	capture recorder (rec.c)
//
//	An independent recording session: started with capture_start, frames
//	arrive from a time trigger (the agent thread's 200 ms idle tick) and/or
//	action triggers (before/after every state-changing tool call), target the
//	front window of the scoped set, and every frame is deduplicated by a
//	hash of its real pixels — a frame identical to one already kept becomes a
//	duplicate: it keeps its slot, time and trigger and stores no pixels.
//	Frames live on the agent thread; the server thread reads them at stop
//	under one critical section.
//

#ifndef WINTEST_REC_DEFAULT_FRAMES
	#define WINTEST_REC_DEFAULT_FRAMES	120
#endif

#ifndef WINTEST_REC_MAX_FRAMES
	#define WINTEST_REC_MAX_FRAMES		500
#endif

#ifndef WINTEST_REC_MIN_INTERVAL
	//NOTE: the time trigger cannot run faster than the agent thread's idle tick:
	//NOTE a frame asked for every 50 ms is taken every WINTEST_TICK_MS anyway.
	#define WINTEST_REC_MIN_INTERVAL	WINTEST_TICK_MS
#endif

#ifndef WINTEST_REC_SOFT_BYTES
	#define WINTEST_REC_SOFT_BYTES		(8u << 20)	// auto-halving starts here
#endif

#ifndef WINTEST_REC_HARD_BYTES
	#define WINTEST_REC_HARD_BYTES		(16u << 20)	// stop adding frames here
#endif

enum wintest_rec_trigger {
	REC_INIT,			// the initial frame of a started session
	REC_TIME,			// time trigger tick
	REC_ACTION,			// before/after a state-changing tool call
	REC_STOP			// the final frame taken at stop
};

struct wintest_rec_frame {
	uint8_t* png;			// owned; transfers to the caller at stop (NULL for a duplicate)
	size_t len;
	ULONGLONG t;			// GetTickCount64 at capture
	HWND hwnd;
	char title[WINTEST_TITLE_CAP];		//NOTE: as wide as a window title, no truncation
	int real_w;
	int real_h;
	int img_w;			// delivered image size (real pixels after scaling)
	int img_h;
	double scale;
	bool scaled_down;
	enum wintest_rec_trigger trigger;
	ULONGLONG action_seq;		// 0 for INIT/TIME/STOP
	bool before;			// ACTION only
	uint64_t hash;			// pixel hash of this capture, the dedup set
	bool dup;			// a duplicate: no pixels, a copy of dup_of's image
	size_t dup_of;			// 0-based index of the unique frame it duplicates
};

struct wintest_rec_event {
	ULONGLONG seq;
	ULONGLONG t;
	char tool[32];
	char detail[512];
	HWND hwnd;
	int rc;			// filled after the job ran (-1 = n/a)
};

struct wintest_rec_result {		// ownership transfers to the caller at stop
	struct wintest_rec_frame* frames;
	size_t nframes;
	struct wintest_rec_event* events;
	size_t nevents;
	size_t total_bytes;
	double final_scale;
	bool capped;		// the frame cap was reached
	bool hard_capped;		// the hard byte cap stopped adding frames
	size_t skipped;		// captures that failed (window gone mid-flight)
	size_t duplicates;		// suppressed duplicate captures
	ULONGLONG t0;
};

// CS + teardown; call once at startup and once on the exit path.
extern void wintest_rec_init (void);
extern void wintest_rec_free (void);

// True while a recording session is running.
extern bool wintest_rec_active (void);

// Start a recording: every_ms (0 = off), cap_before/cap_after for action
// triggers, max_frames. 0 success, -1 already recording, negative on OOM.
extern int wintest_rec_begin (int every_ms, bool cap_before, bool cap_after, int max_frames);

// Server side: post an agent-thread job that captures the front window (for
// INIT seq 0, action frames tagged with seq/before, and the final STOP shot).
extern void wintest_rec_shot (enum wintest_rec_trigger trig, ULONGLONG seq, bool before);

// Agent thread idle tick: the time trigger. No-op when not recording.
extern void wintest_rec_tick (void);

// Server side: append an event, return its seq (0 when not recording).
extern ULONGLONG wintest_rec_event (const char* tool, const char* detail, HWND hwnd);

// Server side: fill in an event's job rc.
extern void wintest_rec_set_rc (ULONGLONG seq, int rc);

// Server side: deactivate, hand array ownership to out (caller frees via
// wintest_rec_result_free). 0 success, -1 not recording.
extern int wintest_rec_stop (struct wintest_rec_result* out);

extern void wintest_rec_result_free (struct wintest_rec_result* r);

// One frame handed to capture_frame: metadata copied out of the session, png
// a malloc'd copy the caller frees.
struct wintest_rec_frame_ref {
	uint8_t* png;
	size_t len;
	ULONGLONG t;
	HWND hwnd;
	char title[WINTEST_TITLE_CAP];
	int real_w;
	int real_h;
	int img_w;
	int img_h;
	double scale;
	bool scaled_down;
	enum wintest_rec_trigger trigger;
	ULONGLONG action_seq;
	bool before;
	bool dup;			// a duplicate: no pixels, a copy of dup_of's image
	size_t dup_of;			// 0-based index of the unique frame it duplicates
				      // (the reports print it 1-based, as dup_of + 1)
};

// Hand a stopped session's frames to the recorder, which keeps them for
// capture_frame until the next capture_start (replacing any earlier kept
// frames). Takes ownership of r->frames and its pngs and leaves r->frames
// NULL, so the caller's wintest_rec_result_free still frees the events and
// notes.
extern void wintest_rec_keep (struct wintest_rec_result* r);

// Frames reachable by capture_frame: the live session's kept frames while
// recording, else the kept stopped session's; 0 when neither exists.
extern size_t wintest_rec_frame_count (void);

// Copy frame n (1-based) of the live or kept session into out, with a
// malloc'd png copy. 0 success, -1 no such frame or out of memory.
extern int wintest_rec_get_frame (size_t n, struct wintest_rec_frame_ref* out);


//
//	text extraction (text.c)
//

// Append formatted text to out at n, bounded: never writes past cap - 1 and
// never wraps, so a buffer that fills stops growing instead of corrupting.
// Returns the new n (cap - 1 when the text did not fit whole). The inspection
// reads in winops.c append through this too.
extern size_t wintest_append (char* out, size_t cap, size_t n, const char* fmt, ...);

// Window title plus child-control texts (WM_GETTEXT) plus a one-level UIA tree,
// formatted as a text block into out; 0 success, negative failure.
extern int wintest_get_text (HWND hwnd, char* out, size_t cap, size_t* len_out);

// UI Automation tree under hwnd: per element, indent by depth, control type,
// Name, Value when present and the supported patterns (the ones this build
// knows how to name). With bounds, each element's current screen bounding
// rect too (real pixels), for aiming at sub-control parts like a slider
// thumb. max_depth caps the recursion, max_elems the elements walked; both
// are reported when they truncate. 0 success, negative failure.
extern int wintest_uia_tree (HWND hwnd, int max_depth, size_t max_elems, bool bounds,
			     char* out, size_t cap, size_t* len_out);

// Apply one UI Automation pattern action to hwnd's element (or the first
// descendant with UIA Name == name, when name is given): invoke, toggle,
// set_value (ValuePattern, falling back to RangeValuePattern), select,
// expand, collapse, focus. value is raw JSON text: the ValuePattern takes it
// as a string, the RangeValuePattern parses it as a double. The text block
// names the element acted on and the HRESULT; unsupported patterns say so.
// 0 success, negative failure.
extern int wintest_uia_action (HWND hwnd, const char* pattern, const char* name,
			       const char* value, char* out, size_t cap, size_t* len_out);


//
//	MCP tool layer (tools.c)
//

// Register every wintest tool on the mcpc server. 0 success, negative failure.
extern int wintest_tools_register (struct mcpc_server* sv);
