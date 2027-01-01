// wintest desktop session: the private desktop, the agent thread that owns
// it, launch, window enumeration and process cleanup.

#include "wintest.h"

#include <tlhelp32.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


HDESK wintest_desktop;
double wintest_scale = 1.0;
const wchar_t* wintest_desktop_name = WINTEST_DESKTOP_NAME;

//NOTE: window-station context, read once at init. The desktop is created on
//NOTE: the process's current window station and launched apps inherit it; off
//NOTE: the interactive station (service, ssh, another session, an
//NOTE: elevation-mismatched client) children die at user32 init (0xC0000142)
//NOTE: or never show a window (MS KB 184802). Logged and warned about, and
//NOTE: used to qualify si.lpDesktop below.
static wchar_t wintest_station_name[64];
//NOTE: the si.lpDesktop string: station-qualified "<station>\<desktop>", or
//NOTE: the bare desktop name when the station name is unavailable. Verified
//NOTE: equivalent on Win11 (probe: 300/300 bare, 100/100 qualified), but the
//NOTE: qualified form leaves no name-resolution ambiguity. Exported (see
//NOTE: wintest.h): debug.c points the gdb session at the same desktop.
wchar_t wintest_lp_desktop[160];

// Launched process table, filled by launch jobs on the agent thread and read
// by cleanup on the server thread once the queue is idle. The handles stay
// open so the agent thread can watch them: when the last of them exits the
// session is reset and the server keeps serving (wintest_session_reset), and
// the kill-on-close job below does the reverse (a dead server kills its apps).
static DWORD wintest_procs[WINTEST_MAX_PROCS];
static HANDLE wintest_phnd[WINTEST_MAX_PROCS];
//NOTE: the exe's base name, taken while the process is still open: once it is
//NOTE gone, naming what died is guesswork, and "the app crashed" without the
//NOTE app's name is no use to anybody.
static char wintest_exes[WINTEST_MAX_PROCS][80];
//NOTE: what the agent's relation to this process's exit is, and so whether the
//NOTE exit is news (see wintest_watch): nothing asked for it, the agent asked
//NOTE for it (close_window, kill), or wintest closed it itself for idleness.
//NOTE WINTEST_EXP_DEAD marks the ones wintest terminated, which the reaper has
//NOTE already reported.
#define WINTEST_EXP_NONE	0
#define WINTEST_EXP_ASKED	1	//NOTE: the agent asked for this one to end
#define WINTEST_EXP_OURS	2	//NOTE: wintest closed it for idleness
#define WINTEST_EXP_DEAD	4	//NOTE: wintest terminated it; already reported
static unsigned char wintest_exit_state[WINTEST_MAX_PROCS];
static size_t wintest_nprocs;
static HANDLE wintest_job;		// KILL_ON_JOB_CLOSE, created at init
//NOTE: the window wintest_keep_focus last made active, at file scope so a
//NOTE: reset session can forget it: the next launch's first window is a "first"
//NOTE: again, and a stale hwnd from the session that just ended would make the
//NOTE: next front look like a change it never was.
static HWND wfront_last;

//NOTE: the process tree, attributed by job membership rather than by parent pids:
//NOTE: job membership is inherited by children, so one job per launch holds that
//NOTE: launch's whole tree — launcher, shim, Store stub and everything they spawn,
//NOTE: however deep, even when an intermediate launcher already exited (its pid is
//NOTE: then in no process list, which is exactly where ppid walking breaks). Each
//NOTE: launch job is nested in the session job, so the kill-on-close guard still
//NOTE: covers the lot. wtree is the session's tree (the union of the job members),
//NOTE: rebuilt by wintest_tree_refresh on every agent-thread idle tick and inside
//NOTE: each launch wait.
struct wintest_launch_tree {
	HANDLE job;
	DWORD root;			// the pid the launch created
	//NOTE: the tree's own clock. `touched` is the last moment the agent did
	//NOTE: something to it (named one of its windows or processes, see
	//NOTE: wintest_touch_pid); five silent minutes and wintest_reap_idle closes
	//NOTE: it. `reaped`/`closing` are the two phases of that close: WM_CLOSE
	//NOTE: posted and waiting, then TerminateProcess for what did not go.
	ULONGLONG touched;
	bool reaped;
	ULONGLONG closing;
	ULONGLONG scanned;		// last liveness scan (see wintest_reap_idle)
};

static struct wintest_launch_tree wlaunch[WINTEST_MAX_TREE];
static size_t wlaunch_n;
static DWORD wtree[WINTEST_MAX_TREE];
static size_t wtree_n;
static bool wtree_truncated;		// a refresh hit the cap since the last log

//NOTE: the two tables above and the watch table (wintest_procs / wintest_phnd /
//NOTE: wintest_exit_state) are written by the agent thread — the idle tick, the
//NOTE: reaper's shift-downs, the watch's own shift-down, the session reset — and
//NOTE: read by the server thread between jobs: every tool that names a window or
//NOTE: a pid resets its tree's clock (wintest_touch_pid) and every close or kill
//NOTE: marks what it asked for (wintest_expect_pid). Two threads on one array with
//NOTE: nothing held meant a reader could take a tree's job handle in one hand and
//NOTE: the reaper's CloseHandle in the other, or read a `touched` from the entry
//NOTE: that has just moved down.
//
//NOTE: one critical section, held for the shortest thing that works: table reads
//NOTE: and writes, plus the job's member list (a bounded syscall, no user code).
//NOTE: It is never held across a wait, a tool call, wintest_agent_run or a note —
//NOTE: wintest_note writes to stderr, which is a pipe, and a pipe nobody reads is
//NOTE: a wait. The agent thread's own long sweeps (wintest_tree_adopt, the reaper's
//NOTE: liveness scan, EnumWindows) run outside it, and so does everything the
//NOTE: shutdown path does after the agent thread is gone: nothing else is left to
//NOTE: race with.
static CRITICAL_SECTION wsession_cs;
static bool wsession_cs_ready;

static void
wintest_session_lock (void)
{
	if (!wsession_cs_ready) {
		InitializeCriticalSection (&wsession_cs);
		wsession_cs_ready = true;
	}
	EnterCriticalSection (&wsession_cs);
}

static void
wintest_session_unlock (void)
{
	LeaveCriticalSection (&wsession_cs);
}

// An app the agent has not touched for this long is closed by wintest, the way
// a user would close it, and terminated if it does not go away: a stale instance
// left running after a session's work is done is the thing this prevents.
#ifndef WINTEST_IDLE_MS
	#define WINTEST_IDLE_MS		(5 * 60 * 1000)
#endif

// How long a closed app gets to end on its own before it is terminated.
#ifndef WINTEST_IDLE_GRACE_MS
	#define WINTEST_IDLE_GRACE_MS	3000
#endif


//
//	process tree
//

// A window belongs to the session when its process is in a launch's job: job
// membership is inherited by children, so the job is exactly the launched app's
// tree. (Windows lets a process be a member of only one job, so the per-launch
// jobs are nested in the session job, which needs SILENT_BREAKAWAY_OK.)
//
// The pids of job's members into out (at most cap), or 0 when the job cannot be
// read. Unlike a process snapshot this list still names the members of a tree
// whose intermediate launcher exited long ago.
static size_t
wintest_job_pids (HANDLE job, DWORD* out, size_t cap)
{
	if (!job) return 0;
	//NOTE: ask into a stack buffer first — a launch tree is small — and only malloc
	//NOTE: when the list does not fit (ERROR_INSUFFICIENT_BUFFER carries the size).
	//NOTE: A NULL/0 sizing probe does NOT work here: it comes back "successful" with
	//NOTE: zero bytes, which reads as an empty tree.
	static DWORD small_buf[512];
	DWORD* buf = small_buf;
	ULONG len = sizeof small_buf;
	if (!QueryInformationJobObject (job, JobObjectBasicProcessIdList, buf, len, &len)) {
		if (GetLastError () != ERROR_INSUFFICIENT_BUFFER || len == 0) return 0;
		buf = malloc (len);
		if (!buf) return 0;
		if (!QueryInformationJobObject (job, JobObjectBasicProcessIdList, buf, len, &len)) {
			free (buf);
			return 0;
		}
	}
	size_t n = len / sizeof (DWORD);
	if (n > cap) n = cap;
	for (size_t i = 0; i < n; i++)
		out[i] = buf[i];
	if (buf != small_buf) free (buf);
	return n;
}


// Add one job's member pids to out (at most cap), skipping pids already there.
static void
wintest_app_pids_add (DWORD* out, size_t* n, size_t cap, HANDLE job)
{
	if (!job)
		return;
	DWORD pids[WINTEST_MAX_TREE];
	size_t k = wintest_job_pids (job, pids, WINTEST_MAX_TREE);
	for (size_t m = 0; m < k; m++) {
		bool seen = false;
		for (size_t t = 0; t < *n; t++)
			if (out[t] == pids[m]) { seen = true; break; }
		if (!seen && *n < cap)
			out[(*n)++] = pids[m];
	}
}


// The pids of every launched app and anything it spawned, across all live
// launches: each launch's job holds its whole tree, so the session's apps are
// exactly the members of the launch jobs — plus anything a launch that could not
// get its own job put straight into the session job. The audio watcher matches
// audio sessions' processes against this set and mutes the matches. Taken under
// the session lock: the launch table and its job handles are written there, and
// a reset closes them under the same lock, so a snapshot is always consistent.
// The caller does its slow work (the COM sweep) after the lock is back.
size_t
wintest_app_pids (DWORD* out, size_t cap)
{
	size_t n = 0;
	wintest_session_lock ();
	for (size_t i = 0; i < wlaunch_n; i++)
		wintest_app_pids_add (out, &n, cap, wlaunch[i].job);
	wintest_app_pids_add (out, &n, cap, wintest_job);
	wintest_session_unlock ();
	return n;
}


static bool
wintest_pid_watched (DWORD pid)
{
	for (size_t i = 0; i < wintest_nprocs; i++)
		if (wintest_procs[i] == pid)
			return true;
	return false;
}


// The image name of the process behind hnd, base name only, UTF-8. Out is empty
// when the name cannot be read.
static void
wintest_proc_name_h (HANDLE hnd, char* out, size_t cap)
{
	out[0] = '\0';
	if (!out || cap < 2) return;
	wchar_t full[520] = { 0 };
	DWORD len = (DWORD) (sizeof full / sizeof full[0] - 1);
	if (!QueryFullProcessImageNameW (hnd, 0, full, &len) || !len) return;
	const wchar_t* base = wcsrchr (full, L'\\');
	base = base ? base + 1 : full;
	int n = WideCharToMultiByte (CP_UTF8, 0, base, -1, out, (int) cap - 1, NULL, NULL);
	if (n <= 0 || (size_t) n >= cap) out[0] = '\0';
}


// Add (pid, handle) to the watch table unless it is already there. The handle
// belongs to the table: whoever adds it must not close it.
static void
wintest_tree_add_watched (DWORD pid, HANDLE hnd)
{
	if (wintest_pid_watched (pid)) {
		CloseHandle (hnd);
		return;
	}
	if (wintest_nprocs >= WINTEST_MAX_PROCS) {
		fprintf (stderr, "wintest: watch table full (%d processes); pid=%lu not watched\n",
			 WINTEST_MAX_PROCS, (unsigned long) pid);
		CloseHandle (hnd);
		return;
	}
	//NOTE: under the session lock: the server thread reads this table from
	//NOTE wintest_expect_pid, and the entry's fields are written one by one.
	wintest_session_lock ();
	wintest_procs[wintest_nprocs] = pid;
	wintest_phnd[wintest_nprocs] = hnd;
	wintest_exit_state[wintest_nprocs] = WINTEST_EXP_NONE;
	wintest_proc_name_h (hnd, wintest_exes[wintest_nprocs],
			     sizeof wintest_exes[wintest_nprocs]);
	if (!wintest_exes[wintest_nprocs][0])
		snprintf (wintest_exes[wintest_nprocs],
			  sizeof wintest_exes[wintest_nprocs], "pid=%lu", (unsigned long) pid);
	wintest_nprocs++;
	wintest_session_unlock ();
}


// Rebuild the session tree from every launch job's member list and watch the
// members we have no handle for. A launch root is skipped here: the launch holds
// the CreateProcess handle and watches its root itself, and only while the root
// lives — so a launch that finds nothing does not take the session down with it.
// Dead members drop out of the set (their windows went with them).
//
// watch_roots is for the one moment the watch table has emptied and the session's
// liveness has to be re-established from the jobs: then a live root is worth
// watching too, because nothing else is watching it (see wintest_watch).
static void
wintest_tree_adopt (bool watch_roots)
{
	static DWORD pids[WINTEST_MAX_TREE];
	size_t total = 0;
	bool full = false;
	for (size_t i = 0; i < wlaunch_n; i++) {
		size_t n = wintest_job_pids (wlaunch[i].job, pids, WINTEST_MAX_TREE);
		for (size_t j = 0; j < n; j++) {
			DWORD pid = pids[j];
			bool seen = false;
			for (size_t k = 0; k < total; k++)
				if (wtree[k] == pid) { seen = true; break; }
			if (seen) continue;
			if (total >= WINTEST_MAX_TREE) { full = true; continue; }
			if (wintest_pid_watched (pid)) {
				wtree[total++] = pid;
				continue;
			}
			HANDLE hnd = OpenProcess (SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
			//NOTE: a job keeps the member list of exited processes too, so
			//NOTE: liveness is the handle's state, not the list.
			if (!hnd || WaitForSingleObject (hnd, 0) == WAIT_OBJECT_0) {
				if (hnd) CloseHandle (hnd);
				continue;
			}
			//NOTE: in the set whether or not we watch it: the launch root's own
			//NOTE: window is the app's, and the launch watches the root itself
			//NOTE: (with the CreateProcess handle) only while it lives, so a
			//NOTE: launch that finds nothing does not take the session down.
			bool is_root = false;
			for (size_t k = 0; k < wlaunch_n; k++)
				if (wlaunch[k].root == pid) { is_root = true; break; }
			if (is_root && !watch_roots) {
				CloseHandle (hnd);
				wtree[total++] = pid;
				continue;
			}
			wintest_tree_add_watched (pid, hnd);
			fprintf (stderr, "wintest: tracking spawned pid=%lu\n",
				 (unsigned long) pid);
			wtree[total++] = pid;
		}
	}
	wtree_n = total;
	//NOTE: sorted, so wintest_pid_tracked can bisect: the window enumeration asks
	//NOTE it once per window and once per owner link, and a session that has
	//NOTE launched a dozen apps holds a dozen entries. An insertion sort because
	//NOTE the set changes by a process or two per tick.
	for (size_t i = 1; i < total; i++) {
		DWORD pid = wtree[i];
		size_t j = i;
		while (j && wtree[j - 1] > pid) {
			wtree[j] = wtree[j - 1];
			j--;
		}
		wtree[j] = pid;
	}
	if (full && !wtree_truncated) {
		wtree_truncated = true;
		fprintf (stderr, "wintest: the process tree reached the %d-process cap; "
			 "later spawns may be left out of the window set\n", WINTEST_MAX_TREE);
	} else if (!full) {
		wtree_truncated = false;
	}
}


// One refresh on the agent thread: read the launch jobs, rebuild the set, watch
// what joined. A launch job that cannot be read simply contributes nothing this
// time; the next tick tries again.
static void
wintest_tree_refresh (bool watch_roots)
{
	wintest_tree_adopt (watch_roots);
}


//
//	what happened to the apps
//
//NOTE: an app can end while the agent is doing something else: a crash, an exit
//NOTE: of its own, or a close this server posted for idleness. MCP has no
//NOTE: server-initiated message a client is obliged to read here, so the news
//NOTE: waits in a small queue and goes out at the top of the next tool call
//NOTE: (wintest_take_notes), where the agent cannot miss it. It also goes to
//NOTE: stderr, which is where a human watching the server reads it.
//
//NOTE: written by the agent thread (the watch and the reaper), read by the
//NOTE: server thread between jobs — hence its own critical section, not the job
//NOTE: queue's.
#define WINTEST_NOTES 16
static char wnotes[WINTEST_NOTES][WINTEST_NOTE_LEN];
static size_t wnote_head;		// the oldest queued note
static size_t wnote_n;
static CRITICAL_SECTION wnote_cs;
static bool wnote_cs_ready;

static void
wintest_note (const char* fmt, ...)
{
	char buf[WINTEST_NOTE_LEN];
	va_list ap;
	va_start (ap, fmt);
	vsnprintf (buf, sizeof buf, fmt, ap);
	va_end (ap);
	if (!wnote_cs_ready) {
		InitializeCriticalSection (&wnote_cs);
		wnote_cs_ready = true;
	}
	EnterCriticalSection (&wnote_cs);
	if (wnote_n == WINTEST_NOTES) {
		//NOTE: full: the oldest news is the least actionable, so it goes.
		wnote_head = (wnote_head + 1) % WINTEST_NOTES;
		wnote_n--;
	}
	size_t i = (wnote_head + wnote_n) % WINTEST_NOTES;
	snprintf (wnotes[i], sizeof wnotes[i], "%s", buf);
	wnote_n++;
	LeaveCriticalSection (&wnote_cs);
	fprintf (stderr, "wintest: %s\n", buf);
}


// Take the queued news into out (one line each, "note: " on the first) and
// clear the queue. Empty when nothing happened.
void
wintest_take_notes (char* out, size_t cap)
{
	if (!out || cap < 2) return;
	out[0] = '\0';
	if (!wnote_cs_ready) return;
	EnterCriticalSection (&wnote_cs);
	size_t n = 0;
	while (wnote_n) {
		char line[256];
		int k = snprintf (line, sizeof line, "%s%s\n", n ? "" : "note: ",
				  wnotes[wnote_head]);
		if (k < 0) break;
		if ((size_t) k >= sizeof line) k = (int) sizeof line - 1;
		if (n + (size_t) k + 1 >= cap) break;
		memcpy (out + n, line, (size_t) k + 1);
		n += (size_t) k;
		wnote_head = (wnote_head + 1) % WINTEST_NOTES;
		wnote_n--;
	}
	LeaveCriticalSection (&wnote_cs);
}


// The agent did something to this window's (or pid's) app: its idle clock
// starts again. Called for every tool that names a window, and for the ones
// that name a pid; the apps the agent never touches are the ones the reaper
// takes away.
void
wintest_touch_pid (DWORD pid);

void
wintest_touch_window (HWND hwnd)
{
	DWORD pid = 0;
	if (!hwnd) return;
	GetWindowThreadProcessId (hwnd, &pid);
	wintest_touch_pid (pid);
}


void
wintest_touch_pid (DWORD pid)
{
	if (!pid) return;
	ULONGLONG now = GetTickCount64 ();
	DWORD pids[WINTEST_MAX_TREE];
	wintest_session_lock ();
	//NOTE: the roots first, and without a job query: the pid a tool names is
	//NOTE usually the process the launch created, which is the tree's root, and
	//NOTE this runs on every tool call. Only a pid that is no root — a helper the
	//NOTE app spawned, whose window the agent can address too — costs the
	//NOTE membership scan of every tree.
	bool root_hit = false;
	for (size_t i = 0; i < wlaunch_n; i++) {
		if (pid != wlaunch[i].root) continue;
		wlaunch[i].touched = now;
		root_hit = true;
	}
	if (root_hit) {
		wintest_session_unlock ();
		return;
	}
	for (size_t i = 0; i < wlaunch_n; i++) {
		size_t n = wintest_job_pids (wlaunch[i].job, pids, WINTEST_MAX_TREE);
		for (size_t j = 0; j < n; j++)
			if (pids[j] == pid) {
				wlaunch[i].touched = now;
				break;
			}
	}
	wintest_session_unlock ();
}


// Every launch tree: for activity that belongs to the session rather than to one
// app (a recording running), which must keep the lot alive.
void
wintest_touch_all (void)
{
	ULONGLONG now = GetTickCount64 ();
	wintest_session_lock ();
	for (size_t i = 0; i < wlaunch_n; i++) wlaunch[i].touched = now;
	wintest_session_unlock ();
}


// The launch tree that holds pid (by root or by job membership), or NULL.
static HANDLE
wintest_launch_of (DWORD pid)
{
	DWORD pids[WINTEST_MAX_TREE];
	for (size_t i = 0; i < wlaunch_n; i++) {
		if (wlaunch[i].root == pid) return wlaunch[i].job;
		size_t n = wintest_job_pids (wlaunch[i].job, pids, WINTEST_MAX_TREE);
		for (size_t j = 0; j < n; j++)
			if (pids[j] == pid) return wlaunch[i].job;
	}
	return NULL;
}


// The root pid whose captured output belongs to pid: an exact match in the
// output table first (entries outlive their launch trees, so this is the common
// case — including after the tree is gone), else the live launch tree that holds
// pid mapped to its root. 0 when neither knows the pid. tools.c resolves every
// get_output/grep_output pid through here.
DWORD
wintest_output_root_for (DWORD pid)
{
	if (!pid) return 0;
	DWORD root = wintest_output_root (pid);
	if (root) return root;
	//NOTE: under the session lock like every wlaunch[] read (see wsession_cs).
	wintest_session_lock ();
	DWORD found = 0;
	for (size_t i = 0; i < wlaunch_n && !found; i++) {
		if (wlaunch[i].root == pid) { found = wlaunch[i].root; break; }
		DWORD pids[WINTEST_MAX_TREE];
		size_t n = wintest_job_pids (wlaunch[i].job, pids, WINTEST_MAX_TREE);
		for (size_t j = 0; j < n; j++)
			if (pids[j] == pid) { found = wlaunch[i].root; break; }
	}
	wintest_session_unlock ();
	return found;
}


// The agent asked this app to end (a close, a kill, an idle close): its exit is
// then not news, unless it crashed on the way out.
void
wintest_expect_window (HWND hwnd)
{
	DWORD pid = 0;
	if (!hwnd) return;
	GetWindowThreadProcessId (hwnd, &pid);
	wintest_expect_pid (pid);
}


static void
wintest_mark_pid (DWORD pid, unsigned flags);

static void
wintest_mark_tree (DWORD pid, unsigned flags);


void
wintest_expect_pid (DWORD pid)
{
	if (!pid) return;
	wintest_mark_tree (pid, WINTEST_EXP_ASKED);
}


// Mark pid, and everything in the launch tree that holds it, with flags saying
// how its exit came to be expected (see WINTEST_EXP_*).
//
//NOTE: the _locked forms are for a caller that already holds wsession_cs; the
//NOTE: public one takes it (the server thread calls it from a tool, the agent
//NOTE: thread from the reaper, which holds nothing at those points).
static void
wintest_mark_pid_locked (DWORD pid, unsigned flags)
{
	for (size_t i = 0; i < wintest_nprocs; i++)
		if (wintest_procs[i] == pid) wintest_exit_state[i] |= flags;
}


static void
wintest_mark_pid (DWORD pid, unsigned flags)
{
	wintest_session_lock ();
	wintest_mark_pid_locked (pid, flags);
	wintest_session_unlock ();
}


static void
wintest_mark_tree (DWORD pid, unsigned flags)
{
	wintest_session_lock ();
	wintest_mark_pid_locked (pid, flags);
	DWORD pids[WINTEST_MAX_TREE];
	HANDLE job = wintest_launch_of (pid);
	size_t n = job ? wintest_job_pids (job, pids, WINTEST_MAX_TREE) : 0;
	for (size_t i = 0; i < wintest_nprocs; i++) {
		for (size_t j = 0; j < n; j++)
			if (pids[j] == wintest_procs[i]) {
				wintest_exit_state[i] |= flags;
				break;
			}
	}
	wintest_session_unlock ();
}


//
//	agent thread and job queue
//

struct wintest_job {
	wintest_jobfn fn;
	void* arg;
	int rc;
};

static struct wintest_job wjob;
static bool wjob_pending;
static bool wagent_dead;		// agent thread died (desktop attach failed)
static bool wagent_exit;		// agent thread left on purpose (session closed)
static char wagent_dead_msg[256];	// why the agent thread died; "" while healthy
static CRITICAL_SECTION wjob_cs;
static HANDLE wjob_work;		// server -> agent: a job was posted
static HANDLE wjob_done;		// agent -> server: the job finished

//NOTE: A job that never finishes must not take the server with it. The agent
//NOTE: thread *is* the server — every tool call runs on it — and a Win32 call
//NOTE: into an app that has stopped pumping can block forever (PrintWindow,
//NOTE: UI Automation; measured 2026-12-23 with a window whose thread had stopped
//NOTE: pumping: the screenshot never returned and every later call queued
//NOTE: behind it). So a job gets a deadline. A wedged thread cannot be killed —
//NOTE: Win32 has no such thing — so it is left alone, marked retired, and a
//NOTE: replacement agent thread takes the queue over. The retired thread drops
//NOTE: its result when it does come back: generations keep the slot honest.
static unsigned wagent_gen;		//NOTE: the live agent thread's generation
static unsigned wagent_replacements;	//NOTE: how many threads were wedged and replaced


void
wintest_pump (void)
{
	MSG msg;
	while (PeekMessage (&msg, NULL, 0, 0, PM_REMOVE)) {
		TranslateMessage (&msg);
		DispatchMessage (&msg);
	}
}


// Watch the launched apps: when the last process of any launched tree exits or
// crashes the session is over — a single exit must not tear down its siblings, so
// a multi-app session survives one app going away. The session's *state* goes
// (wintest_session_reset); the server and its desktop stay, so a client that
// launches, closes the app and launches again gets a working server instead of a
// dead one. Runs on the agent thread, which is attached to the desktop.
static void
wintest_watch (void)
{
	for (size_t i = 0; i < wintest_nprocs;) {
		if (WaitForSingleObject (wintest_phnd[i], 0) != WAIT_OBJECT_0) {
			i++;
			continue;
		}
		//NOTE: the exit code separates a normal exit (0, e.g. WM_DESTROY ->
		//NOTE: PostQuitMessage) from a crash (0xC0000005 & friends) without
		//NOTE: needing a WER entry, which this box may not write.
		DWORD code = 0;
		GetExitCodeProcess (wintest_phnd[i], &code);
		unsigned st = wintest_exit_state[i];
		fprintf (stderr, "wintest: launched app pid=%lu exited or crashed "
			 "(exit code 0x%08lx)\n",
			 (unsigned long) wintest_procs[i], (unsigned long) code);
		//NOTE: tell the agent what happened, unless it is an exit somebody
		//NOTE asked for that ended cleanly — or one wintest itself terminated,
		//NOTE which the reaper has already reported. A crash is always news: an
		//NOTE app that does not survive the close it was given has something to
		//NOTE say about it.
		char exe[260];
		snprintf (exe, sizeof exe, "%s", wintest_exes[i]);
		const char* exn = exe[0] ? exe : "(unknown)";
		if (st & WINTEST_EXP_DEAD) {
			//NOTE: nothing to add.
		} else if (code) {
			wintest_note ("%s (pid %lu) ended with exit code 0x%08lx — %s",
				      exn, (unsigned long) wintest_procs[i],
				      (unsigned long) code,
				      st ? "it did not survive the close it was given"
					 : "nothing asked it to end");
		} else if (!st) {
			wintest_note ("%s (pid %lu) exited by itself (exit code 0); nothing "
				      "asked it to end",
				      exn, (unsigned long) wintest_procs[i]);
		}
		CloseHandle (wintest_phnd[i]);
		//NOTE: drop it from the tracked set and keep watching the rest. The
		//NOTE: shift moves whole entries under the session lock (see wsession_cs);
		//NOTE: the handle is closed once it is out of the table.
		wintest_session_lock ();
		for (size_t j = i; j + 1 < wintest_nprocs; j++) {
			wintest_procs[j] = wintest_procs[j + 1];
			wintest_phnd[j] = wintest_phnd[j + 1];
			wintest_exit_state[j] = wintest_exit_state[j + 1];
		}
		wintest_nprocs--;
		wintest_session_unlock ();
		if (wintest_nprocs == 0) {
			//NOTE: before calling the session over, look once more for
			//NOTE: what the exiting process left behind: a launcher that
			//NOTE: exits right after spawning must not end the session
			//NOTE: under the app it started.
			wintest_tree_refresh (false);
			if (wintest_nprocs == 0) {
				//NOTE: nothing watched. Either the session really is
				//NOTE: over, or its only survivors are launch roots,
				//NOTE: which the table never holds — so ask the jobs
				//NOTE: again and watch whatever is still alive before
				//NOTE: deciding. Resetting while a member lives would
				//NOTE: close its job and KILL_ON_JOB_CLOSE would take
				//NOTE: the app down with the session.
				wintest_tree_refresh (true);
				if (wintest_nprocs == 0) {
					wintest_session_reset ();
					//NOTE: keep serving: the loop goes on with an
					//NOTE: empty desktop, and the next launch starts
					//NOTE: a new session on it.
					continue;
				}
			}
			//NOTE: a descendant took over the watch: resume with the rest.
			continue;
		}
		i++;
	}
}


// Close an app the agent has forgotten about.
//
//NOTE: each launch tree keeps its own clock: the last moment the agent named one
//NOTE: of its windows or processes. Five silent minutes and the tree is closed
//NOTE: with WM_CLOSE — the way a user closes a window, so the app gets to save
//NOTE: and to refuse — and terminated if it is still running after the grace
//NOTE: period, because the stale instance is the thing being cleaned up. Runs on
//NOTE: the agent thread between jobs: EnumWindows there sees the agent desktop,
//NOTE: and nothing else can be mid-job while it runs.
struct wintest_close_ctx {
	const DWORD* pids;
	size_t n;
};


static BOOL CALLBACK
wintest_close_cb (HWND h, LPARAM lp)
{
	struct wintest_close_ctx* c = (struct wintest_close_ctx*) lp;
	DWORD pid = 0;
	GetWindowThreadProcessId (h, &pid);
	for (size_t i = 0; i < c->n; i++)
		if (c->pids[i] == pid) {
			PostMessageW (h, WM_CLOSE, 0, 0);
			break;
		}
	return TRUE;
}


static void
wintest_reap_idle (void)
{
	ULONGLONG now = GetTickCount64 ();
	DWORD pids[WINTEST_MAX_TREE];
	for (size_t i = 0; i < wlaunch_n; i++) {
		struct wintest_launch_tree* t = &wlaunch[i];
		if (!t->job) continue;
		//NOTE: the scan costs an OpenProcess per pid, and this runs on every
		//NOTE idle tick. It is only urgent for a tree that is idle now or is
		//NOTE in its closing grace: for the rest its one job is forgetting a
		//NOTE tree whose last process died, which once a second still does.
		bool urgent = t->reaped || now - t->touched >= WINTEST_IDLE_MS;
		if (!urgent && now - t->scanned < WINTEST_REAP_SCAN_MS) continue;
		t->scanned = now;
		//NOTE: only the live members are worth acting on; a job keeps the pids
		//NOTE: of processes that left long ago.
		size_t n = wintest_job_pids (t->job, pids, WINTEST_MAX_TREE);
		size_t live = 0;
		for (size_t j = 0; j < n; j++) {
			HANDLE h = OpenProcess (SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[j]);
			if (!h) continue;
			bool alive = WaitForSingleObject (h, 0) != WAIT_OBJECT_0;
			CloseHandle (h);
			if (alive) pids[live++] = pids[j];
		}
		if (!live) {
			//NOTE: nothing left of it: forget the launch and its job. The
			//NOTE: shift moves whole entries, so it happens under the session
			//NOTE: lock (see wsession_cs); the job handle is closed once it is
			//NOTE: out of the table.
			HANDLE job = t->job;
			wintest_session_lock ();
			for (size_t j = i; j + 1 < wlaunch_n; j++) wlaunch[j] = wlaunch[j + 1];
			wlaunch_n--;
			wintest_session_unlock ();
			CloseHandle (job);
			//NOTE: the hook's block for this app goes with it: the process is
			//NOTE: gone, and a view left mapped is a leak and a stale feed.
			wintest_hook_drop_pid (t->root);
			i--;
			continue;
		}
		char exe[260] = { 0 };
		wintest_proc_name (t->root, exe, sizeof exe);
		const char* exn = exe[0] ? exe : "(unknown)";

		if (t->reaped) {
			//NOTE: already closed once: terminate what is still running.
			if (now < t->closing) continue;
			for (size_t j = 0; j < live; j++) {
				HANDLE h = OpenProcess (PROCESS_TERMINATE, FALSE, pids[j]);
				if (!h) continue;
				TerminateProcess (h, 1);
				CloseHandle (h);
				wintest_mark_pid (pids[j], WINTEST_EXP_DEAD);
			}
			wintest_note ("%s (pid %lu) did not close in %d ms after being closed "
				     "for idleness; terminated",
				     exn, (unsigned long) t->root, WINTEST_IDLE_GRACE_MS);
			t->reaped = false;
			t->closing = 0;
			t->touched = now;
			continue;
		}
		if (now - t->touched < WINTEST_IDLE_MS) continue;

		struct wintest_close_ctx c = { pids, live };
		EnumWindows (wintest_close_cb, (LPARAM) &c);
		for (size_t j = 0; j < live; j++)
			wintest_mark_pid (pids[j], WINTEST_EXP_ASKED | WINTEST_EXP_OURS);
		//NOTE: spelled in the unit that reads: "5 minutes", or "30 s" for a short
		//NOTE period (a test build runs the reaper on a few seconds).
		char span[32];
		if (WINTEST_IDLE_MS >= 60000)
			snprintf (span, sizeof span, "%u minutes",
				  (unsigned) (WINTEST_IDLE_MS / 60000));
		else
			snprintf (span, sizeof span, "%u s", (unsigned) (WINTEST_IDLE_MS / 1000));
		wintest_note ("%s (pid %lu) was closed by wintest after %s with no activity "
			      "from the agent",
			      exn, (unsigned long) t->root, span);
		t->reaped = true;
		t->closing = now + WINTEST_IDLE_GRACE_MS;
	}
}


// The session's last app is gone. Drop what belonged to it and keep the desktop:
// the server stays up, so a client that launches, closes the app and launches
// again gets a working server instead of a dead one.
//
// Called only when nothing is alive and nothing is watched, so closing the launch
// jobs kills nothing (KILL_ON_JOB_CLOSE) and the next launch starts clean on the
// same desktop.
void
wintest_session_reset (void)
{
	fprintf (stderr, "wintest: session over (its last app exited); the desktop "
		 "stays and the next launch starts a new session\n");
	//NOTE: under the session lock: a tool call already on the server thread can
	//NOTE still be naming one of these windows (see wsession_cs).
	wintest_session_lock ();
	for (size_t i = 0; i < wintest_nprocs; i++) {
		if (wintest_phnd[i]) {
			CloseHandle (wintest_phnd[i]);
			wintest_phnd[i] = NULL;
		}
	}
	wintest_nprocs = 0;
	wtree_n = 0;
	wtree_truncated = false;
	for (size_t i = 0; i < wlaunch_n; i++) {
		if (wlaunch[i].job) CloseHandle (wlaunch[i].job);
		wlaunch[i].job = NULL;
		wlaunch[i].root = 0;
	}
	wlaunch_n = 0;
	wintest_session_unlock ();
	//NOTE: the hook's blocks go with the session: their apps are gone, and a feed
	//NOTE aimed at a recycled pid would be input to a process that is not ours.
	wintest_hook_drop_all ();
	//NOTE: the captured output does NOT go with the session: its whole point is
	//NOTE outliving the app (a crash's output is what the agent inspects after),
	//NOTE so the entries stay until their own keep-timer sweeps them (output.c).
	//NOTE: the next session's wheel aim is a first again: the remembered point
	//NOTE belongs to a window that is gone, and its handle may be handed out
	//NOTE again (see wintest_forget_point).
	wintest_forget_point ();
	//NOTE: the next session's first window is a first again.
	wfront_last = NULL;
}


static void wintest_keep_focus (void);
static int wintest_agent_spawn (void);

static DWORD WINAPI
wintest_agent_main (void* arg)
{
	unsigned gen = (unsigned) (uintptr_t) arg;
	if (!SetThreadDesktop (wintest_desktop)) {
		//NOTE: keep the reason for the tool layer: without it every later
		//NOTE: call fails with an empty message and no cause (the job never
		//NOTE: runs, so nothing else can report this).
		DWORD err = GetLastError ();
		snprintf (wagent_dead_msg, sizeof wagent_dead_msg,
			  "agent thread cannot attach to the desktop (err %lu)",
			  (unsigned long) err);
		fputs (wagent_dead_msg, stderr);
		fputc ('\n', stderr);
		EnterCriticalSection (&wjob_cs);
		wagent_dead = true;
		LeaveCriticalSection (&wjob_cs);
		return 1;
	}
	for (;;) {
		//NOTE: a retired thread stops here. When its deadline ran out it was
		//NOTE: given a replacement; serving the queue as well would put two
		//NOTE: threads on one job slot. Checked before the wait so the idle
		//NOTE: tick does not keep it alive either.
		if (gen != wagent_gen) break;
		//NOTE: bounded, not INFINITE: idle time watches the launched apps so
		//NOTE: their exit ends the session state (see wintest_watch).
		if (WaitForSingleObject (wjob_work, WINTEST_TICK_MS) == WAIT_TIMEOUT) {
			wintest_watch ();
			//NOTE: close what the agent has forgotten (see wintest_reap_idle).
			wintest_reap_idle ();
			//NOTE: drop finished apps' captured output once its keep time has
			//NOTE run (output.c): the rings outlive the app so a crash's output
			//NOTE can still be inspected, but not forever.
			wintest_output_tick (GetTickCount64 ());
			//NOTE: late spawns join the session's tree here (an app that
			//NOTE: starts a helper minutes later still gets its windows in
			//NOTE: the reported set), and its exit is watched from now on.
			//NOTE: Launch roots stay out of the table: the launch watches
			//NOTE: its own root while it waits for a window.
			wintest_tree_refresh (false);
			//NOTE: the recorder's time trigger rides this tick.
			wintest_rec_tick ();
			wintest_keep_focus ();
			continue;
		}
		EnterCriticalSection (&wjob_cs);
		struct wintest_job job = wjob;
		LeaveCriticalSection (&wjob_cs);
		if (job.fn == NULL)		// quit request
			break;
		//NOTE: jobs must run on the agent desktop. Nothing here switches
		//NOTE: it, but a lost attachment would silently act on the wrong
		//NOTE: desktop; re-check per job and repair rather than trust.
		if (GetThreadDesktop (GetCurrentThreadId ()) != wintest_desktop) {
			if (!SetThreadDesktop (wintest_desktop)) {
				DWORD err = GetLastError ();
				snprintf (wagent_dead_msg, sizeof wagent_dead_msg,
					  "agent thread lost the desktop and cannot re-attach (err %lu)",
					  (unsigned long) err);
				fputs (wagent_dead_msg, stderr);
				fputc ('\n', stderr);
				EnterCriticalSection (&wjob_cs);
				wagent_dead = true;
				LeaveCriticalSection (&wjob_cs);
				break;
			}
			fprintf (stderr, "wintest: agent thread was off the agent desktop; re-attached\n");
		}
		job.rc = job.fn (job.arg);
		wintest_keep_focus ();
		EnterCriticalSection (&wjob_cs);
		//NOTE: only the live generation publishes. A thread that was retired
		//NOTE: while wedged comes back to a slot the replacement owns;
		//NOTE: writing over it would hand its caller someone else's result.
		if (gen == wagent_gen) {
			wjob.rc = job.rc;
			wjob_pending = false;
		}
		LeaveCriticalSection (&wjob_cs);
		SetEvent (wjob_done);
	}
	//NOTE: the loop ended (quit request, session closed or retirement): mark it
	//NOTE: so a late wintest_agent_run fails fast instead of polling wjob_done
	//NOTE: forever — that hang once made list_windows stall the server. Only the
	//NOTE: live generation says the agent is gone; a retired thread says nothing.
	EnterCriticalSection (&wjob_cs);
	if (gen == wagent_gen) wagent_exit = true;
	LeaveCriticalSection (&wjob_cs);
	return 0;
}


//NOTE: the agent thread, on its own generation. Called once at start and once
//NOTE: per wedge (see wintest_agent_run).
static int
wintest_agent_spawn (void)
{
	HANDLE th = CreateThread (NULL, 0, wintest_agent_main,
				  (LPVOID) (uintptr_t) wagent_gen, 0, NULL);
	if (!th) return -1;
	CloseHandle (th);
	return 0;
}


int
wintest_agent_start (void)
{
	InitializeCriticalSection (&wjob_cs);
	wjob_work = CreateEvent (NULL, FALSE, FALSE, NULL);
	wjob_done = CreateEvent (NULL, FALSE, FALSE, NULL);
	if (!wjob_work || !wjob_done) return -1;
	return wintest_agent_spawn ();
}


int
wintest_agent_run (wintest_jobfn fn, void* arg, size_t arg_size)
{
	//NOTE: The job runs on a *copy* of the caller's block, made here and
	//NOTE: handed back when the job finishes. That is what makes abandoning a
	//NOTE: wedged job safe: the abandoned thread is still running and still
	//NOTE: points at its argument, and the caller's own block is a stack
	//NOTE: frame of the server thread that later calls reuse — writing into
	//NOTE: it would be writing into somebody else's locals. The copy is
	//NOTE: freed when the job finishes and leaked when it does not, which is
	//NOTE: the price of recovering: bounded, and the app takes it with it
	//NOTE: when the session dies.
	void* home = arg;			// the caller's block
	void* copy = NULL;		// the block the job runs on
	if (home && arg_size) {
		copy = malloc (arg_size);
		if (!copy) return -1;
		memcpy (copy, home, arg_size);
		arg = copy;
	}
	EnterCriticalSection (&wjob_cs);
	if (wjob_pending) {
		LeaveCriticalSection (&wjob_cs);
		free (copy);
		return -1;
	}
	wjob.fn = fn;
	wjob.arg = arg;
	wjob_pending = true;
	LeaveCriticalSection (&wjob_cs);
	SetEvent (wjob_work);
	//NOTE: wait, but give up if the agent thread died on the way in, or if
	//NOTE: the job outlives the deadline (see WINTEST_JOB_DEADLINE_MS).
	ULONGLONG deadline = GetTickCount64 () + WINTEST_JOB_DEADLINE_MS;
	for (;;) {
		if (WaitForSingleObject (wjob_done, 100) == WAIT_OBJECT_0) {
			EnterCriticalSection (&wjob_cs);
			bool done = !wjob_pending;
			int rc = wjob.rc;
			LeaveCriticalSection (&wjob_cs);
			//NOTE: the event also fires for a result the live
			//NOTE: generation refused to publish, so trust the slot,
			//NOTE: not the signal.
			if (!done) continue;
			if (copy && home) memcpy (home, copy, arg_size);
			free (copy);
			return rc;
		}
		EnterCriticalSection (&wjob_cs);
		//NOTE: wagent_exit too: once the session closed the agent thread is
		//NOTE: gone and no job can ever complete; fail fast, do not hang.
		bool dead = wagent_dead || wagent_exit;
		LeaveCriticalSection (&wjob_cs);
		if (dead) return -1;
		if (GetTickCount64 () < deadline) continue;

		//NOTE: the deadline ran out: the agent thread is wedged inside a call
		//NOTE: into an app that stopped answering. Retire it (it stops serving
		//NOTE: and drops its result when it wakes) and put a replacement on
		//NOTE: the queue, so one hung app cannot end the session.
		fprintf (stderr, "wintest: a call did not finish in %lums and the agent "
			 "thread was wedged; it is retired and a replacement is started "
			 "(the wedged call may still take effect when the app answers)\n",
			 (unsigned long) WINTEST_JOB_DEADLINE_MS);
		EnterCriticalSection (&wjob_cs);
		wagent_gen++;
		wjob.fn = NULL;
		wjob.arg = NULL;
		wjob_pending = false;
		bool replace = ++wagent_replacements <= WINTEST_AGENT_REPLACEMENTS;
		LeaveCriticalSection (&wjob_cs);
		if (replace)
			wintest_agent_spawn ();
		else
			fprintf (stderr, "wintest: %u agent threads were wedged; no more "
				 "are started — restart the server\n",
				 (unsigned) wagent_replacements);
		return WT_EH_ABANDONED;
	}
}


// Why the agent thread died (SetThreadDesktop or re-attach failure), or ""
// while it is healthy. The tool layer prints this when a job could not run:
// the job never executes, so nothing else can report the cause.
const char*
wintest_agent_dead_reason (void)
{
	return wagent_dead_msg;
}


//
//	bounded calls: a hung app must not take the server with it
//
//NOTE: the point is not speed, it is that some Win32 calls into an app that has
//NOTE stopped pumping never return at all: PrintWindow and the UI Automation
//NOTE client both wait for an answer that is not coming (measured 2026-12-23
//NOTE against a window whose thread stopped pumping). The agent thread *is* the
//NOTE server, so one hung app must not be able to take the session down with
//NOTE it, and the only way to bound a call is to stop waiting for it.
//

struct wintest_bounded {
	void* (*fn) (void*);
	void* arg;
	void* result;
	bool attached;
};

static DWORD WINAPI
wintest_bounded_thread (LPVOID p)
{
	struct wintest_bounded* b = (struct wintest_bounded*) p;
	//NOTE: a new thread starts on the process *default* desktop — the user's.
	//NOTE: Attach to the agent desktop before touching anything: a grab run
	//NOTE: from there would render against the wrong screen, and a message
	//NOTE: posted from there would land on the wrong desktop. When the attach
	//NOTE: fails the call is not run at all: reaching at the user's desktop is
	//NOTE: the one thing this server may never do, so a failed attach is a
	//NOTE: failed capture, not a capture of the wrong screen.
	b->attached = wintest_desktop && SetThreadDesktop (wintest_desktop);
	if (b->attached) b->result = b->fn (b->arg);
	return 0;
}

int
wintest_run_bounded (void* (*fn) (void*), void* arg, DWORD deadline_ms, void** result)
{
	if (result) *result = NULL;
	struct wintest_bounded* b = calloc (1, sizeof *b);
	if (!b) return 0;
	b->fn = fn;
	b->arg = arg;
	HANDLE th = CreateThread (NULL, 0, wintest_bounded_thread, b, 0, NULL);
	if (!th) {
		free (b);
		return 0;
	}
	if (WaitForSingleObject (th, deadline_ms) == WAIT_OBJECT_0) {
		bool attached = b->attached;
		if (result && attached) *result = b->result;
		CloseHandle (th);
		free (b);
		return attached;
	}
	//NOTE: ran out: the thread is still in the call, still pointing at b. Leak
	//NOTE: both rather than free under it — the price of not being able to kill
	//NOTE a thread, and bounded: the app dies with the session and takes the
	//NOTE thread with it.
	fprintf (stderr, "wintest: a call did not finish in %lums and was abandoned "
			 "(its app is not answering)\n", (unsigned long) deadline_ms);
	return 0;
}


//
//	desktop lifecycle
//

static HDESK
wintest_desktop_open (void)
{
	HDESK dsk = CreateDesktopW (wintest_desktop_name, NULL, NULL, 0, DESKTOP_ALL_ACCESS, NULL);
	if (dsk) return dsk;
	//NOTE: a crashed earlier run may have left the desktop behind (with orphan
	//NOTE: windows on it); reuse it so those windows stay controllable. Say so:
	//NOTE: a leftover desktop also means the name is not unique to this run.
	if (GetLastError () != ERROR_ALREADY_EXISTS) return NULL;
	fprintf (stderr, "wintest: desktop '%ls' already exists (leftover from an earlier run); reusing it\n",
		 wintest_desktop_name);
	return OpenDesktopW (wintest_desktop_name, 0, FALSE, DESKTOP_ALL_ACCESS);
}


// Build the si.lpDesktop string: the station-qualified "<station>\<desktop>"
// when the station name is known, the bare "<desktop>" otherwise (a bare name
// resolves on the child's inherited station, which is the parent's). 0 success,
// -1 when the result does not fit in cap wchars (dst untouched). Exported for
// the unit test.
int
wintest_make_lpdesktop (wchar_t* dst, size_t cap, const wchar_t* station, const wchar_t* desktop)
{
	if (!dst || !desktop || cap == 0) return -1;
	const wchar_t* st = (station && *station) ? station : NULL;
	size_t need = st ? wcslen (st) + 1 + wcslen (desktop) + 1 : wcslen (desktop) + 1;
	if (need > cap) return -1;
	if (st)
		swprintf (dst, cap, L"%ls\\%ls", st, desktop);
	else
		wcscpy (dst, desktop);
	return 0;
}


// Read the process's window station into wintest_station_name, log it with the
// session id, and warn when it is not the interactive WinSta0: off that station
// launched apps fail to initialize (0xC0000142) or never show windows, and the
// failure looks like "launch sometimes does not start the process" depending on
// which context started the server. Warn, do not fail: exotic setups stay
// possible. Then build wintest_lp_desktop for si.lpDesktop.
static void
wintest_station_check (void)
{
	HWINSTA sta = GetProcessWindowStation ();
	wchar_t stname[256] = { 0 };
	if (sta && GetUserObjectInformationW (sta, UOI_NAME, stname, sizeof stname, NULL)) {
		swprintf (wintest_station_name, sizeof wintest_station_name / sizeof *wintest_station_name,
			  L"%ls", stname);	//NOTE: truncated if > 63, as the log allows
		DWORD sid = 0;
		ProcessIdToSessionId (GetCurrentProcessId (), &sid);
		fprintf (stderr, "wintest: window station '%ls', session %lu\n",
			 wintest_station_name, (unsigned long) sid);
		if (wcscmp (stname, L"WinSta0") != 0)
			fprintf (stderr, "wintest: WARNING: '%ls' is not the interactive window station "
				 "(WinSta0); launched apps may fail to initialize (0xC0000142) "
				 "or never show windows\n", wintest_station_name);
	}
	if (wintest_make_lpdesktop (wintest_lp_desktop,
				    sizeof wintest_lp_desktop / sizeof *wintest_lp_desktop,
				    wintest_station_name, wintest_desktop_name))
		//NOTE: cannot happen with names this short (63 + 63 + 2 < 160),
		//NOTE: but never hand CreateProcess an empty lpDesktop.
		wcscpy (wintest_lp_desktop, wintest_desktop_name);
}


int
wintest_desktop_init (void)
{
	wintest_desktop = wintest_desktop_open ();
	if (!wintest_desktop) {
		//NOTE: err 5 usually means the name is owned by a process in another
		//NOTE: security context (elevated vs normal), where neither create nor
		//NOTE: open is allowed; --desktop=NAME picks another one.
		fprintf (stderr, "wintest: cannot open the agent desktop '%ls' (err %lu); "
			 "if it is held by another security context, pass --desktop=NAME\n",
			 wintest_desktop_name, (unsigned long) GetLastError ());
		return -1;
	}
	wintest_station_check ();
	//NOTE: kill-on-close job: every launched app is assigned to it, so when
	//NOTE: this server dies the kernel kills the apps with it. The handle is
	//NOTE: kept open for the whole life on purpose — closing it early would
	//NOTE: kill the apps while the session is still supposed to live.
	wintest_job = CreateJobObjectW (NULL, NULL);
	if (!wintest_job)
		fprintf (stderr, "wintest: CreateJobObject failed (err %lu); "
			 "apps will outlive a server crash\n", (unsigned long) GetLastError ());
	else {
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION eli = { 0 };
		//NOTE: SILENT_BREAKAWAY_OK is what allows the per-launch jobs to nest in
		//NOTE: here: a process may belong to only one job, and the launch jobs
		//NOTE: are that one job. Nothing we launch breaks away on its own.
		eli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
			| JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
		if (!SetInformationJobObject (wintest_job, JobObjectExtendedLimitInformation,
					      &eli, sizeof eli)) {
			fprintf (stderr, "wintest: SetInformationJobObject failed (err %lu); "
				 "apps will outlive a server crash\n",
				 (unsigned long) GetLastError ());
			CloseHandle (wintest_job);
			wintest_job = NULL;
		}
	}
	//NOTE: the audio-mute watcher reads the launch table under the session lock
	//NOTE on its first sweep; initialize the lock here so its lazy init cannot
	//NOTE race the agent thread's first use. The watcher is best effort: a failed
	//NOTE start only means launched apps are not muted, never that they fail.
	wintest_session_lock ();
	wintest_session_unlock ();
	wintest_audio_start ();
	return wintest_agent_start ();
}


//
//	window enumeration (agent thread)
//

struct wintest_enum_ctx {
	DWORD pid;			// 0: any pid
	const DWORD* pids;		// NULL: any pid; else the window must belong to one of these
	size_t npids;
	const char* title_contains;	// NULL: any title
	const char* cls;		// NULL: any class
	HWND match;			// find this exact window
	bool scoped;			// only the session's apps (see wintest_pid_tracked)
	struct wintest_window* out;
	size_t cap;
	ssize_t n;
	bool overflow;
};

//NOTE: the session's apps: every process of a launched tree (the launch roots and
//NOTE: everything they spawned). The window set we report is theirs and theirs
//NOTE: only; anything else on the agent desktop is disregarded.
//NOTE: wtree is sorted by wintest_tree_adopt, so this bisects.
static bool
wintest_pid_tracked (DWORD pid)
{
	size_t lo = 0;
	size_t hi = wtree_n;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (wtree[mid] == pid) return true;
		if (wtree[mid] < pid) lo = mid + 1;
		else hi = mid;
	}
	return false;
}

//NOTE: a window owned by one of ours (a message box, a dialog) counts even when
//NOTE: another process hosts it: walk the owner chain, capped against loops.
static bool
wintest_owned_by_tracked (HWND hwnd)
{
	for (int depth = 0; depth < 8; depth++) {
		HWND owner = GetWindow (hwnd, GW_OWNER);
		if (!owner)
			return false;
		DWORD pid = 0;
		GetWindowThreadProcessId (owner, &pid);
		if (wintest_pid_tracked (pid))
			return true;
		hwnd = owner;
	}
	return false;
}

bool
wintest_window_shows (HWND hwnd)
{
	// Visible, not a tool window, not cloaked (hidden UWP surfaces), and not
	// a zero-size stray.
	if (!IsWindowVisible (hwnd)) return false;
	LONG_PTR ex = GetWindowLongPtrW (hwnd, GWL_EXSTYLE);
	if (ex & WS_EX_TOOLWINDOW) return false;
	BOOL cloaked = FALSE;
	if (SUCCEEDED (DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked)
		return false;
	RECT r;
	if (!GetWindowRect (hwnd, &r)) return false;
	return (r.right - r.left > 0 && r.bottom - r.top > 0) || IsIconic (hwnd);
}


//NOTE: title and class through the W entry points plus an explicit UTF-8
//NOTE conversion (wintest_wtext_to_utf8 in text.c), because the A ones narrow
//NOTE through the ANSI code page: every character outside it (an em-dash in a
//NOTE title, a CJK control label) arrives as '?'.
ssize_t
wintest_window_title_utf8 (HWND hwnd, char* out, size_t cap)
{
	if (cap == 0)
		return -1;
	out[0] = '\0';
	int n = GetWindowTextLengthW (hwnd);
	if (n < 0)
		return -1;
	if (n == 0)
		return 0;
	wchar_t buf[WINTEST_TITLE_CAP];
	if (n > (int) (sizeof buf / sizeof buf[0]) - 1)
		n = (int) (sizeof buf / sizeof buf[0]) - 1;
	//NOTE: nMaxCount counts the terminator too: ask for n+1 or the last
	//NOTE character of a full-length title is silently dropped.
	n = GetWindowTextW (hwnd, buf, n + 1);
	if (n <= 0)
		return -1;
	return wintest_wtext_to_utf8 (buf, n, out, cap);
}


ssize_t
wintest_window_class_utf8 (HWND hwnd, char* out, size_t cap)
{
	if (cap == 0)
		return -1;
	out[0] = '\0';
	wchar_t buf[WINTEST_CLASS_CAP];
	int n = GetClassNameW (hwnd, buf, (int) (sizeof buf / sizeof buf[0]) - 1);
	if (n <= 0)
		return -1;
	return wintest_wtext_to_utf8 (buf, n, out, cap);
}


static BOOL CALLBACK
wintest_enum_cb (HWND hwnd, LPARAM lp)
{
	struct wintest_enum_ctx* ctx = (struct wintest_enum_ctx*) lp;
	if (!wintest_window_shows (hwnd)) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	if (ctx->match) {
		if (hwnd == ctx->match) {
			ctx->n = 1;
			return FALSE;
		}
		return TRUE;
	}
	//NOTE: scoped sets (the reported window set) keep the session's apps and
	//NOTE: the windows they own, and disregard everything else.
	if (ctx->scoped && !wintest_pid_tracked (pid) && !wintest_owned_by_tracked (hwnd))
		return TRUE;
	if (ctx->pids) {
		bool in = false;
		for (size_t i = 0; i < ctx->npids; i++)
			if (ctx->pids[i] == pid) { in = true; break; }
		if (!in) return TRUE;
	}
	if (ctx->pid && pid != ctx->pid) return TRUE;
	if (ctx->title_contains) {
		char title[WINTEST_TITLE_CAP];
		wintest_window_title_utf8 (hwnd, title, sizeof title);
		if (!strstr (title, ctx->title_contains)) return TRUE;
	}
	if (ctx->cls) {
		char cls[WINTEST_CLASS_CAP];
		if (wintest_window_class_utf8 (hwnd, cls, sizeof cls) < 0) return TRUE;
		if (strcmp (cls, ctx->cls) != 0) return TRUE;
	}
	if (ctx->out && ctx->n < (ssize_t) ctx->cap) {
		struct wintest_window* w = &ctx->out[ctx->n];
		w->hwnd = hwnd;
		w->pid = pid;
		w->title[0] = w->cls[0] = '\0';
		wintest_window_title_utf8 (hwnd, w->title, sizeof w->title);
		wintest_window_class_utf8 (hwnd, w->cls, sizeof w->cls);
		GetWindowRect (hwnd, &w->rect);
		w->minimized = IsIconic (hwnd);
		ctx->n++;
	} else if (ctx->out) {
		ctx->overflow = true;
	}
	return TRUE;
}


bool
wintest_window_on_desktop (HWND hwnd)
{
	struct wintest_enum_ctx ctx = { 0 };
	ctx.match = hwnd;
	EnumDesktopWindows (wintest_desktop, wintest_enum_cb, (LPARAM) &ctx);
	return ctx.n == 1;
}


ssize_t
wintest_list_windows (struct wintest_window* out, size_t cap)
{
	struct wintest_enum_ctx ctx = { 0 };
	ctx.out = out;
	ctx.cap = cap;
	ctx.scoped = true;
	//NOTE: on an empty desktop EnumDesktopWindows returns FALSE with
	//NOTE: GetLastError()==0 (verified); the count is what matters.
	EnumDesktopWindows (wintest_desktop, wintest_enum_cb, (LPARAM) &ctx);
	if (ctx.overflow) return -1;
	//NOTE: the frontmost window of the set: the one with no set member above
	//NOTE: it in z-order. Walking only until the next set member matters:
	//NOTE: invisible windows above the set would otherwise hide it (a bare
	//NOTE: GW_HWNDPREV == NULL test marked nothing).
	for (ssize_t i = 0; i < ctx.n; i++)
		out[i].front = false;
	for (ssize_t i = 0; i < ctx.n; i++) {
		bool above = false;
		HWND w = GetWindow (out[i].hwnd, GW_HWNDPREV);
		for (int k = 0; w && k < 128; k++) {
			bool in_set = false;
			for (ssize_t j = 0; j < ctx.n; j++)
				if (out[j].hwnd == w) {
					in_set = true;
					break;
				}
			if (in_set) {
				above = true;
				break;
			}
			w = GetWindow (w, GW_HWNDPREV);
		}
		if (!above) {
			out[i].front = true;
			break;
		}
	}
	return ctx.n;
}


static bool
wintest_focus_is_in (HWND focus, HWND front)
{
	return focus && (focus == front || IsChild (front, focus));
}


//NOTE: the activation invariant. Foreground and focus are per-desktop: the
//NOTE: agent thread is attached to the agent desktop, so activation calls made
//NOTE: here act on that desktop's own state and never touch the user's. What
//NOTE: makes a window active for real is the desktop foregrounding it when the
//NOTE: app shows it — verified: a freshly shown window receives WM_ACTIVATE
//NOTE: and WM_SETFOCUS with no help from us. GetForegroundWindow still returns
//NOTE: NULL from the agent thread, but the app thread's active/focus windows
//NOTE: can be read with GetGUIThreadInfo (using the thread id returned by
//NOTE: GetWindowThreadProcessId, not its process-id out parameter): when the
//NOTE: front is already active with focus inside it, do nothing.
//NOTE: SetForegroundWindow on a window that already is the desktop's
//NOTE: foreground leaves win32k cycling WM_NCACTIVATE for seconds, so only
//NOTE: force activation when the app thread reports the front inactive; when
//NOTE: only focus is missing, share its input queue and call SetFocus, never
//NOTE: SetForegroundWindow. The first front is checked the same way: a fresh
//NOTE: desktop foregrounds it on its own, but an app that shows its window
//NOTE: without activation gets repaired too. Nothing is simulated; the app's
//NOTE: own activation messages prove the invariant.
static void
wintest_keep_focus (void)
{
	static struct wintest_window wins[WINTEST_MAX_WINDOWS];
	ssize_t n = wintest_list_windows (wins, WINTEST_MAX_WINDOWS);
	if (n <= 0) return;
	HWND front = wins[0].hwnd;
	for (ssize_t i = 0; i < n; i++)
		if (wins[i].front) {
			front = wins[i].hwnd;
			break;
		}
	if (front == wfront_last)
		return;
	bool first = (wfront_last == NULL);
	wfront_last = front;
	//NOTE: lifecycle log: which window the session now keeps active.
	fprintf (stderr, "wintest: front window %llu; keeping it the desktop foreground\n",
		 (unsigned long long) (intptr_t) front);

	//NOTE: GetWindowThreadProcessId returns the thread id; its out parameter is
	//NOTE: the process id. Passing the latter to GetGUIThreadInfo fails with
	//NOTE: ERROR_INVALID_PARAMETER and once hid all focus repair.
	DWORD tid = GetWindowThreadProcessId (front, NULL);
	GUITHREADINFO gi = { 0 };
	gi.cbSize = sizeof gi;
	bool known = tid && GetGUIThreadInfo (tid, &gi);
	if (known && gi.hwndActive == front && wintest_focus_is_in (gi.hwndFocus, front))
		return;
	//NOTE: if the app thread's state cannot be read, keep the old assumption
	//NOTE: that the desktop foregrounded the session's first window by itself.
	if (!known && first)
		return;
	//NOTE: already active: only share the input queue to repair missing focus;
	//NOTE: calling SetForegroundWindow there would cycle WM_NCACTIVATE.
	DWORD atid = (known && gi.hwndActive == front)
		? wintest_attach_input (front)
		: wintest_attach_foreground (front);
	//NOTE: SetFocus must run while attached: it targets the calling thread's
	//NOTE: input queue, so calling it after wintest_detach had no effect. Grant
	//NOTE: focus only when the app thread reports none inside the front window.
	if (tid) {
		gi.cbSize = sizeof gi;
		if (GetGUIThreadInfo (tid, &gi)
		    && (gi.hwndActive != front || !wintest_focus_is_in (gi.hwndFocus, front)))
			SetFocus (front);
	}
	wintest_detach (atid);
}


// Find the first shown window of any pid in pids (npids of them); 0 when none
// yet. Used by the launch wait, which accepts a window from the launched process
// or from any process it spawned.
static HWND
wintest_find_pids_window (const DWORD* pids, size_t npids)
{
	struct wintest_enum_ctx ctx = { 0 };
	ctx.pids = pids;
	ctx.npids = npids;
	ctx.cap = 1;
	ctx.out = (struct wintest_window[1]) { 0 };
	//NOTE: cap 1 with out set collects into the array; a match shows up as n==1.
	//NOTE: cap MUST be set: with the zeroed cap below the callback overflows
	//NOTE: and never collects, which once made the launch wait time out forever.
	EnumDesktopWindows (wintest_desktop, wintest_enum_cb, (LPARAM) &ctx);
	return ctx.n == 1 ? ctx.out[0].hwnd : NULL;
}


//
//	launch (agent thread)
//

struct wintest_launch_args {
	const char* path;
	const char* const* args;
	size_t nargs;
	const char* cwd;
	int wait_ms;
	int hook;			// inject the input hook (see hook/wintest_hook.h)
	int debug;			// launch under gdb (debug.c): resume-then-attach
	DWORD pid;
	DWORD exit_code;		// when the child exited before showing a window
	DWORD window_pid;		// the pid whose window ended the wait (0 before one)
	DWORD desc_pid;			// first live process the child spawned, if any
	int debug_rc;			// wintest_debug_start's result (0 = attached,
					// -1 no gdb, -2 the attach failed; the app
					// runs un-debugged on either, and the
					// launch reply says which)
	char hook_note[1024];		// the launch reply's one-line hook note
					// (empty = nothing to tell)
	char debug_note[1024];		// the launch reply's one-line debug note
					// (a configured gdb source — --gdb= or
					// WINTEST_GDB_PATH — that was not used or
					// not found at all; empty = nothing to
					// tell)
};

// Quote one command-line token the CreateProcess way: always quoted when it
// contains spaces or quotes; embedded quotes doubled.
static ssize_t
wintest_quote (char* dst, size_t cap, const char* s)
{
	bool need = strchr (s, ' ') != NULL || strchr (s, '\t') != NULL
		 || strchr (s, '"') != NULL || *s == '\0';
	if (!need)
		return (ssize_t) snprintf (dst, cap, "%s", s);
	ssize_t n = snprintf (dst, cap, "\"");
	for (const char* p = s; *p; p++) {
		if (*p == '"') {
			if ((size_t) n + 3 >= cap) return -1;
			n += snprintf (dst + n, cap - (size_t) n, "\\\"");
		} else {
			if ((size_t) n + 2 >= cap) return -1;
			n += snprintf (dst + n, cap - (size_t) n, "%c", *p);
		}
	}
	if ((size_t) n + 2 >= cap) return -1;
	n += snprintf (dst + n, cap - (size_t) n, "\"");
	return n;
}

// Copy a path with forward slashes normalized to backslashes: CreateProcess
// does not accept '/' in the module path (nor in a working directory).
static char*
wintest_path_fix (const char* path)
{
	size_t len = strlen (path);
	char* out = malloc (len + 1);
	if (!out) return NULL;
	for (size_t i = 0; i <= len; i++)
		out[i] = path[i] == '/' ? '\\' : path[i];
	return out;
}

wchar_t*
wintest_launch_cmdline (const char* path, const char* const* args, size_t nargs)
{
	char* fixed = wintest_path_fix (path);
	if (!fixed) return NULL;
	char* cmdline = malloc (WINTEST_CMDLINE_CAP);
	if (!cmdline) { free (fixed); return NULL; }
	ssize_t n = wintest_quote (cmdline, WINTEST_CMDLINE_CAP, fixed);
	free (fixed);
	if (n < 0 || (size_t) n >= WINTEST_CMDLINE_CAP) { free (cmdline); return NULL; }
	for (size_t i = 0; i < nargs; i++) {
		if ((size_t) n + 2 >= WINTEST_CMDLINE_CAP) break;
		cmdline[n++] = ' ';
		ssize_t q = wintest_quote (cmdline + n, WINTEST_CMDLINE_CAP - (size_t) n, args[i]);
		if (q < 0 || (size_t) n + (size_t) q >= WINTEST_CMDLINE_CAP) { free (cmdline); return NULL; }
		n += q;
	}
	//NOTE: -1 makes MultiByteToWideChar include the terminator. An explicit
	//NOTE: byte count would leave wcmd[n] uninitialized, and CreateProcessW
	//NOTE: would read garbage past the module path (ERROR_FILE_NOT_FOUND 2).
	wchar_t* wcmd = malloc (((size_t) n + 1) * sizeof (wchar_t));
	if (!wcmd) { free (cmdline); return NULL; }
	int wn = MultiByteToWideChar (CP_UTF8, 0, cmdline, -1, wcmd, (int) n + 1);
	free (cmdline);
	if (wn <= 0) { free (wcmd); return NULL; }
	return wcmd;
}

// Keep the launched process watched while it lives, with the handle CreateProcess
// handed us. A root that already exited is not watched on purpose: then nothing of
// this launch is in the watch table, and the agent thread does not tear the
// session down over a launch that found nothing. Idempotent on the pid.
static void
wintest_launch_watch (HANDLE hnd, DWORD pid)
{
	if (WaitForSingleObject (hnd, 0) == WAIT_OBJECT_0) {
		CloseHandle (hnd);
		return;
	}
	wintest_tree_add_watched (pid, hnd);
}

// Put the input hook in the app, once its window is up.
//
//NOTE: after the window, not before: the DLL patches the imports of every module
//NOTE that is loaded when it runs, and the modules that matter (SDL2, a game's
//NOTE own DLLs) are loaded on the way to the window. Injecting into a suspended
//NOTE process would patch almost nothing.
//
//NOTE: the pid that gets the hook is the one that owns the window, which is not
//NOTE always the one CreateProcess made — a launcher, an exec shim or a Store
//NOTE stub shows its window through a child. The block is created here rather
//NOTE than at CreateProcess time for the same reason: the DLL opens it by its own
//NOTE pid when it loads, which is microseconds after this creates it.
//
//NOTE: no failure here is a launch failure. An app that cannot be hooked — 32-bit,
//NOTE access denied, no DLL anywhere — is still on the desktop, still
//NOTE screenshottable and still driven through the message path; the reason
//NOTE lands in la->hook_note (empty when the hook went in cleanly) and the
//NOTE launch reply carries it; describe_window then says hook=block only (the
//NOTE block exists, the DLL is not in the process) — or hook=none when even the
//NOTE state block could not be made.
static void
wintest_launch_hook (struct wintest_launch_args* la, DWORD root_pid, HANDLE root_hnd,
		     DWORD window_pid)
{
	if (!la->hook) return;
	DWORD pid = window_pid ? window_pid : root_pid;
	HANDLE hnd = root_hnd;
	if (window_pid && window_pid != root_pid) {
		hnd = OpenProcess (PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION
				   | PROCESS_VM_WRITE | PROCESS_VM_READ | PROCESS_QUERY_INFORMATION,
				   FALSE, window_pid);
		if (!hnd) {
			DWORD err = GetLastError ();
			fprintf (stderr, "wintest: hook: cannot open the window's process "
				 "pid=%lu (err %lu); it runs unhooked\n",
				 (unsigned long) window_pid, (unsigned long) err);
			snprintf (la->hook_note, sizeof la->hook_note,
				  "cannot open the window's process pid=%lu (err %lu); it runs "
				  "unhooked", (unsigned long) window_pid, (unsigned long) err);
			return;
		}
	}
	if (wintest_hook_block_new (pid)) {
		fprintf (stderr, "wintest: hook: cannot create the state block for pid=%lu; "
			 "it runs unhooked\n", (unsigned long) pid);
		snprintf (la->hook_note, sizeof la->hook_note,
			  "cannot create the state block for pid=%lu; it runs unhooked",
			  (unsigned long) pid);
		if (hnd != root_hnd) CloseHandle (hnd);
		return;
	}
	//NOTE: inject fills the note itself for the DLL's own misses (no DLL
	//NOTE anywhere, or a --hook=/WINTEST_HOOK_DLL miss with a fallback used);
	//NOTE what it leaves empty, this records — mirroring the stderr lines.
	int rc = wintest_hook_inject (hnd, pid, la->hook_note, sizeof la->hook_note);
	if (hnd != root_hnd) CloseHandle (hnd);
	if (rc && !la->hook_note[0]) {
		if (rc == -2)
			snprintf (la->hook_note, sizeof la->hook_note,
				  "pid=%lu is 32-bit; the hook DLL is 64-bit, so it runs unhooked",
				  (unsigned long) pid);
		else if (rc == -4)
			snprintf (la->hook_note, sizeof la->hook_note,
				  "the hook DLL's load in pid=%lu did not finish in time; it may "
				  "still load, and the app is drivable either way",
				  (unsigned long) pid);
		else
			snprintf (la->hook_note, sizeof la->hook_note,
				  "pid=%lu is not hooked (%d); the message path drives it as "
				  "before", (unsigned long) pid, rc);
	}
	if (rc)
		fprintf (stderr, "wintest: hook: pid=%lu is not hooked (%d); the message path "
			 "drives it as before\n", (unsigned long) pid, rc);
}


static int
wintest_launch_job (void* arg)
{
	struct wintest_launch_args* la = (struct wintest_launch_args*) arg;

	// Build the command line, then its UTF-16 form for CreateProcessW.
	wchar_t* wcmd = wintest_launch_cmdline (la->path, la->args, la->nargs);
	if (!wcmd) return -1;

	wchar_t* wcwd = NULL;
	if (la->cwd && *la->cwd) {
		char* fixed = wintest_path_fix (la->cwd);
		if (!fixed) { free (wcmd); return -1; }
		size_t len = strlen (fixed);
		wcwd = malloc ((len + 1) * sizeof (wchar_t));
		if (!wcwd) { free (fixed); free (wcmd); return -1; }
		int wn = MultiByteToWideChar (CP_UTF8, 0, fixed, -1, wcwd, (int) len + 1);
		free (fixed);
		if (wn <= 0) { free (wcwd); free (wcmd); return -1; }
	}

	STARTUPINFOW si = { 0 };
	si.cb = sizeof si;
	//NOTE: without this the child lands on the Default desktop even when the
	//NOTE: calling thread is attached to the agent desktop (verified on Win11:
	//NOTE: calling-thread inheritance is NOT honored by CreateProcessW here).
	//NOTE: lpDesktop is non-const in the SDK; we never write through it. The
	//NOTE: station-qualified name leaves no resolution ambiguity.
	si.lpDesktop = (LPWSTR) wintest_lp_desktop;
	//NOTE: the child's stdin goes to NUL and its stdout/stderr to per-app capture
	//NOTE pipes (output.c): the server's own stdout *is* the JSON-RPC stream, so an
	//NOTE app that printed there put its text where a response is expected — a
	//NOTE client read "wintest: myapp: hello" as the answer to list_windows
	//NOTE (measured 2026-12-29 with smoke/gfx/sdlinput.exe). The pipes keep that
	//NOTE fixed and make the output readable afterwards through get_output /
	//NOTE grep_output; nothing is ever forwarded to wintest's own stdout or stderr
	//NOTE (its stderr is an undrained pipe a chatty writer could block — see
	//NOTE wsession_cs). The read ends are kept here and handed to
	//NOTE wintest_output_attach once the process exists; the write ends are
	//NOTE inheritable for the child only. bInheritHandles is TRUE because
	//NOTE STARTF_USESTDHANDLES needs them; nothing else is marked, and the
	//NOTE protocol pipe ends are not (a caller that marks them its own business).
	HANDLE nul = CreateFileW (L"NUL:", GENERIC_READ | GENERIC_WRITE,
				  FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
				  OPEN_EXISTING, 0, NULL);
	HANDLE out_rd = INVALID_HANDLE_VALUE, err_rd = INVALID_HANDLE_VALUE;
	HANDLE out_wr = INVALID_HANDLE_VALUE, err_wr = INVALID_HANDLE_VALUE;
	BOOL inherit = FALSE;
	if (nul != INVALID_HANDLE_VALUE) {
		si.hStdInput = nul;
		si.dwFlags |= STARTF_USESTDHANDLES;
		SetHandleInformation (nul, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
		inherit = TRUE;
	}
	if (CreatePipe (&out_rd, &out_wr, NULL, 0)
	    && CreatePipe (&err_rd, &err_wr, NULL, 0)) {
		//NOTE: the write ends go to the child; the read ends stay here, made
		//NOTE non-inheritable so no grandchild ever holds them open (a held
		//NOTE read end would keep the pipe alive after the app exits and the
		//NOTE reader would never see EOF).
		SetHandleInformation (out_wr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
		SetHandleInformation (err_wr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
		SetHandleInformation (out_rd, HANDLE_FLAG_INHERIT, 0);
		SetHandleInformation (err_rd, HANDLE_FLAG_INHERIT, 0);
		si.hStdOutput = out_wr;
		si.hStdError = err_wr;
		si.dwFlags |= STARTF_USESTDHANDLES;
		inherit = TRUE;
	} else {
		//NOTE: no pipes: fall back to NUL for stdout/stderr like before —
		//NOTE capture is best effort, the launch is not.
		if (out_rd != INVALID_HANDLE_VALUE) { CloseHandle (out_rd); out_rd = INVALID_HANDLE_VALUE; }
		if (out_wr != INVALID_HANDLE_VALUE) { CloseHandle (out_wr); out_wr = INVALID_HANDLE_VALUE; }
		if (err_rd != INVALID_HANDLE_VALUE) { CloseHandle (err_rd); err_rd = INVALID_HANDLE_VALUE; }
		if (err_wr != INVALID_HANDLE_VALUE) { CloseHandle (err_wr); err_wr = INVALID_HANDLE_VALUE; }
		if (nul != INVALID_HANDLE_VALUE) {
			si.hStdOutput = nul;
			si.hStdError = nul;
		}
	}
	PROCESS_INFORMATION pi = { 0 };
	//NOTE: called from the agent thread, so the child and its primary thread
	//NOTE: inherit the agent desktop — that is the whole point. Created suspended:
	//NOTE: the job assignment below must land before the first process it spawns.
	BOOL ok = CreateProcessW (NULL, wcmd, NULL, NULL, inherit, CREATE_SUSPENDED,
				  NULL, wcwd, &si, &pi);
	if (nul != INVALID_HANDLE_VALUE)
		CloseHandle (nul);
	if (out_wr != INVALID_HANDLE_VALUE) CloseHandle (out_wr);
	if (err_wr != INVALID_HANDLE_VALUE) CloseHandle (err_wr);
	if (!ok) {
		DWORD err = GetLastError ();
		//NOTE: the command line in the message: "file not found" is only
		//NOTE: actionable knowing which file was not found. The desktop and
		//NOTE: station name: an access/desktop failure is only diagnosable
		//NOTE: knowing which desktop the child was pointed at.
		fprintf (stderr, "wintest: CreateProcess failed (err %lu) for '%ls' "
			 "(lpDesktop '%ls')\n",
			 (unsigned long) err, wcmd, wintest_lp_desktop);
		if (out_rd != INVALID_HANDLE_VALUE) CloseHandle (out_rd);
		if (err_rd != INVALID_HANDLE_VALUE) CloseHandle (err_rd);
		free (wcmd);
		free (wcwd);
		return -(int) err;	//NOTE: negative rc carries the Win32 error.
	}
	//NOTE: capture is best effort, never a launch failure: hand the read ends to
	//NOTE output.c (one reader thread per pipe) and let the app run uncaptured on
	//NOTE any failure, exactly like before the pipes existed.
	if (out_rd != INVALID_HANDLE_VALUE && err_rd != INVALID_HANDLE_VALUE) {
		if (wintest_output_attach (pi.dwProcessId, out_rd, err_rd))
			fprintf (stderr, "wintest: cannot start output capture for pid=%lu; "
				 "it runs uncaptured\n", (unsigned long) pi.dwProcessId);
	} else {
		if (out_rd != INVALID_HANDLE_VALUE) CloseHandle (out_rd);
		if (err_rd != INVALID_HANDLE_VALUE) CloseHandle (err_rd);
	}
	free (wcmd);
	free (wcwd);
	la->pid = pi.dwProcessId;
	//NOTE: the child was created suspended and goes into its own job *before* it
	//NOTE: runs, so the job holds the whole tree from the first process onward: a
	//NOTE: launcher that spawns within microseconds of starting cannot slip out of
	//NOTE: attribution (job membership is inherited by children). The launch job is
	//NOTE: nested in the session job, so the kill-on-close guard still covers the
	//NOTE: lot: when this server dies the kernel kills the app too. Best effort — a
	//NOTE: failure only loses the attribution or the guard, never the launch.
	HANDLE ljob = NULL;
	if (wintest_job) {
		ljob = CreateJobObjectW (NULL, NULL);
		if (ljob) {
			JOBOBJECT_EXTENDED_LIMIT_INFORMATION eli = { 0 };
			eli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
			if (!SetInformationJobObject (ljob, JobObjectExtendedLimitInformation,
						      &eli, sizeof eli)) {
				CloseHandle (ljob);
				ljob = NULL;
			}
		}
		if (ljob && !AssignProcessToJobObject (ljob, pi.hProcess)) {
			fprintf (stderr, "wintest: cannot put pid=%lu in its launch job (err %lu)\n",
				 (unsigned long) pi.dwProcessId, (unsigned long) GetLastError ());
			CloseHandle (ljob);
			ljob = NULL;
		}
	}
	if (!ljob && wintest_job
	    && !AssignProcessToJobObject (wintest_job, pi.hProcess))
		fprintf (stderr, "wintest: cannot put pid=%lu in the job (err %lu)\n",
			 (unsigned long) pi.dwProcessId, (unsigned long) GetLastError ());
	if (ljob && wlaunch_n < WINTEST_MAX_TREE) {
		//NOTE: under the session lock (see wsession_cs): a tool on the server
		//NOTE thread reads this table between jobs.
		wintest_session_lock ();
		wlaunch[wlaunch_n].job = ljob;
		wlaunch[wlaunch_n].root = pi.dwProcessId;
		//NOTE: the idle clock starts now: an app nothing ever touches is closed
		//NOTE after WINTEST_IDLE_MS (see wintest_reap_idle).
		wlaunch[wlaunch_n].touched = GetTickCount64 ();
		wlaunch[wlaunch_n].reaped = false;
		wlaunch[wlaunch_n].closing = 0;
		wlaunch_n++;
		wintest_session_unlock ();
	} else if (ljob) {
		fprintf (stderr, "wintest: the launch list reached the %d-entry cap; pid=%lu "
			 "spawns will not be tracked\n", WINTEST_MAX_TREE,
			 (unsigned long) pi.dwProcessId);
		CloseHandle (ljob);
	}
	//NOTE: only now does it run.
	ResumeThread (pi.hThread);
	CloseHandle (pi.hThread);

	//NOTE: debug:1 from here: gdb attaches to the running process and the
	//NOTE app is continued (resume-then-attach — see debug.c's header for why
	//NOTE not attach-while-suspended). This blocks the launch job for the
	//NOTE attach handshake (bounded, ~a second in the common case); the window
	//NOTE wait below runs unchanged alongside it. Neither a missing gdb (-1)
	//NOTE nor an attach failure (-2) is a launch failure: the app keeps
	//NOTE running un-debugged and debug_rc says which, for the reply. gdb
	//NOTE joins the launch job (a handle of its own) so the server's death
	//NOTE takes it too.
	if (la->debug)
		la->debug_rc = wintest_debug_start (pi.dwProcessId, ljob,
						    la->debug_note, sizeof la->debug_note);

	// Poll for the first visible window of the child OR of any process in its job —
	// the launcher, bootstrapper, IFEO shim and Store-stub pattern, where the
	// created process shows its window through a child, however many levels down. A
	// child that exits with nothing alive behind it is a stub and waiting it out
	// teaches nothing; a child that exits leaving something alive keeps the wait
	// going.
	ULONGLONG deadline = GetTickCount64 () + (ULONGLONG) la->wait_ms;
	static DWORD lset[WINTEST_MAX_TREE];
	size_t ltree = 0;
	DWORD solo[1];
	solo[0] = pi.dwProcessId;
	bool root_gone = false;
	DWORD desc_pid = 0;
	do {
		//NOTE: the session tree first, so a late spawn is watched and in scope
		//NOTE: from here on; this launch's own set comes from its job and must
		//NOTE: not wait for the idle tick's refresh.
		wintest_tree_refresh (false);
		ltree = wintest_job_pids (ljob, lset, WINTEST_MAX_TREE);
		//NOTE: the first live process below the root, for the caller's "the
		//NOTE: launcher exited, pid=N may still be starting" note.
		desc_pid = 0;
		for (size_t i = 0; i < ltree && !desc_pid; i++) {
			if (lset[i] == pi.dwProcessId) continue;
			HANDLE hnd = OpenProcess (SYNCHRONIZE, FALSE, lset[i]);
			if (!hnd) continue;
			if (WaitForSingleObject (hnd, 0) != WAIT_OBJECT_0)
				desc_pid = lset[i];
			CloseHandle (hnd);
		}
		//NOTE: the launched pid alone when its job cannot be read: a window of
		//NOTE: another app of the session must never answer for this launch.
		const DWORD* want = ltree ? lset : solo;
		size_t nwant = ltree ? ltree : 1;
		HWND hwnd = wintest_find_pids_window (want, nwant);
		if (hwnd) {
			DWORD wpid = 0;
			GetWindowThreadProcessId (hwnd, &wpid);
			la->window_pid = wpid;
			//NOTE: the app is the session's from here on: watch the root while
			//NOTE: it lives; the descendant that showed the window is already
			//NOTE: watched by the adopt above.
			wintest_launch_watch (pi.hProcess, pi.dwProcessId);
			wintest_launch_hook (la, pi.dwProcessId, pi.hProcess, wpid);
			return 0;
		}
		if (WaitForSingleObject (pi.hProcess, 0) == WAIT_OBJECT_0) {
			root_gone = true;
			if (!desc_pid)
				break;	//NOTE: nothing alive behind it: a stub, report it.
		}
		Sleep (100);
		wintest_pump ();
	} while (GetTickCount64 () < deadline);

	//NOTE: only when the launched process is gone: the caller's note says "the
	//NOTE: launched process exited", so a live root with a helper must not claim it.
	if (root_gone)
		la->desc_pid = desc_pid;
	if (root_gone) {
		//NOTE: the exit code is the signature of a failed launch: 0xC0000142
		//NOTE: means the child could not initialize on this desktop (window
		//NOTE: station/desktop access, or desktop-heap exhaustion — MS KB
		//NOTE: 184802), not that it is a stub. Hand it to the caller.
		GetExitCodeProcess (pi.hProcess, &la->exit_code);
		if (!desc_pid) {
			//NOTE: nothing to watch: the handle goes away untracked, so a
			//NOTE: launch that found nothing does not end the session.
			CloseHandle (pi.hProcess);
			return 2;
		}
		CloseHandle (pi.hProcess);
		return 1;
	}

	//NOTE: one last look before calling it a timeout: the window can land
	//NOTE: while the loop sleeps or pumps other jobs, and reporting a timeout
	//NOTE: for a window that is already up is the launch wait's one false alarm.
	HWND late = wintest_find_pids_window (ltree ? lset : solo, ltree ? ltree : 1);
	if (late) {
		DWORD wpid = 0;
		GetWindowThreadProcessId (late, &wpid);
		la->window_pid = wpid;
		wintest_launch_watch (pi.hProcess, pi.dwProcessId);
		wintest_launch_hook (la, pi.dwProcessId, pi.hProcess, wpid);
		return 0;
	}

	//NOTE: no window yet is not necessarily a failure — the process may be a
	//NOTE: slow launcher; the caller reports the pid either way, and a slow
	//NOTE: launcher that never exits is still tracked and watched.
	wintest_launch_watch (pi.hProcess, pi.dwProcessId);
	wintest_launch_hook (la, pi.dwProcessId, pi.hProcess, 0);
	return 1;
}


int
wintest_launch_agent (const char* path, const char* const* args, size_t nargs, const char* cwd,
		      int wait_ms, int hook, int debug, DWORD* pid_out, DWORD* exit_code_out,
		      DWORD* window_pid_out, DWORD* desc_pid_out, int* debug_rc_out,
		      char* hook_note_out, size_t hook_note_cap,
		      char* debug_note_out, size_t debug_note_cap)
{
	struct wintest_launch_args la = { path, args, nargs, cwd, wait_ms, hook, debug,
					  0, 0, 0, 0, 0, { 0 }, { 0 } };
	int rc = wintest_launch_job (&la);
	if (pid_out) *pid_out = la.pid;
	if (exit_code_out) *exit_code_out = la.exit_code;
	if (window_pid_out) *window_pid_out = la.window_pid;
	if (desc_pid_out) *desc_pid_out = la.desc_pid;
	if (debug_rc_out) *debug_rc_out = la.debug_rc;
	//NOTE: the hook and the debug session both ran inside the job above, so
	//NOTE the notes are ready here.
	if (hook_note_out && hook_note_cap)
		snprintf (hook_note_out, hook_note_cap, "%s", la.hook_note);
	if (debug_note_out && debug_note_cap)
		snprintf (debug_note_out, debug_note_cap, "%s", la.debug_note);
	return rc;
}


//
//	cleanup
//

static void
wintest_pid_close (DWORD pid)
{
	//NOTE: the debug session goes first, if there is one: a clean console
	//NOTE detach before the app is closed, so gdb lets go of the inferior
	//NOTE instead of watching it get terminated from under it. The terminate
	//NOTE in wintest_debug_detach_pid is the guarantee; this is the courtesy.
	wintest_debug_detach_pid (pid);

	// WM_CLOSE to every shown window of the pid first, so apps can save.
	static struct wintest_window wins[WINTEST_MAX_WINDOWS];
	struct wintest_enum_ctx ctx = { 0 };
	ctx.pid = pid;
	ctx.out = wins;
	ctx.cap = WINTEST_MAX_WINDOWS;
	EnumDesktopWindows (wintest_desktop, wintest_enum_cb, (LPARAM) &ctx);
	for (ssize_t i = 0; i < ctx.n; i++)
		PostMessageW (wins[i].hwnd, WM_CLOSE, 0, 0);

	HANDLE proc = OpenProcess (PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
	if (!proc) return;
	ULONGLONG deadline = GetTickCount64 () + WINTEST_KILL_WAIT_MS;
	while (GetTickCount64 () < deadline) {
		if (WaitForSingleObject (proc, 100) == WAIT_OBJECT_0) break;
	}
	if (WaitForSingleObject (proc, 0) != WAIT_OBJECT_0)
		TerminateProcess (proc, 1);
	CloseHandle (proc);
}


void
wintest_desktop_cleanup (void)
{
	//NOTE: stop the audio watcher first: it reads the launch jobs below, and
	//NOTE closing them out from under a sweep would point it at dead handles.
	wintest_audio_stop ();
	for (size_t i = 0; i < wintest_nprocs; i++) {
		wintest_pid_close (wintest_procs[i]);
		if (wintest_phnd[i]) {
			CloseHandle (wintest_phnd[i]);
			wintest_phnd[i] = NULL;
		}
	}
	wintest_nprocs = 0;
	//NOTE: the tree goes with the session: the launch jobs and their members are
	//NOTE: this desktop's apps, and the desktop is gone. Closing a launch job
	//NOTE: handle would kill its processes, so they are closed after the sweep.
	wtree_n = 0;
	for (size_t i = 0; i < wlaunch_n; i++) {
		if (wlaunch[i].job) CloseHandle (wlaunch[i].job);
		wlaunch[i].job = NULL;
	}
	wlaunch_n = 0;
	//NOTE: the hook's blocks with them: the apps are being closed.
	wintest_hook_drop_all ();
	//NOTE: the captured output goes too: the server is done, and its rings die
	//NOTE with it (output.c keeps them only to outlive an app, not a server).
	wintest_output_detach_all ();
	//NOTE: the debug sessions with them: every gdb is terminated (the plan's
	//NOTE teardown rule — no gdb.exe outlives the server), whether or not its
	//NOTE app was closed cleanly above.
	wintest_debug_detach_all ();
	if (wintest_desktop) {
		CloseDesktop (wintest_desktop);
		wintest_desktop = NULL;
	}
}
