// wintest desktop session: the private desktop, the agent thread that owns
// it, launch, window enumeration and process cleanup.

#include "wintest.h"

#include <tlhelp32.h>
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
//NOTE: qualified form leaves no name-resolution ambiguity.
static wchar_t wintest_lp_desktop[160];

// Launched process table, filled by launch jobs on the agent thread and read
// by cleanup on the server thread once the queue is idle. The handles stay
// open so the agent thread can watch them: when the last of them exits the
// session is reset and the server keeps serving (wintest_session_reset), and
// the kill-on-close job below does the reverse (a dead server kills its apps).
static DWORD wintest_procs[WINTEST_MAX_PROCS];
static HANDLE wintest_phnd[WINTEST_MAX_PROCS];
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
};

static struct wintest_launch_tree wlaunch[WINTEST_MAX_TREE];
static size_t wlaunch_n;
static DWORD wtree[WINTEST_MAX_TREE];
static size_t wtree_n;
static bool wtree_truncated;		// a refresh hit the cap since the last log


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


static bool
wintest_pid_watched (DWORD pid)
{
	for (size_t i = 0; i < wintest_nprocs; i++)
		if (wintest_procs[i] == pid)
			return true;
	return false;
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
	wintest_procs[wintest_nprocs] = pid;
	wintest_phnd[wintest_nprocs] = hnd;
	wintest_nprocs++;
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
			HANDLE hnd = OpenProcess (SYNCHRONIZE, FALSE, pid);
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
		fprintf (stderr, "wintest: launched app pid=%lu exited or crashed "
			 "(exit code 0x%08lx)\n",
			 (unsigned long) wintest_procs[i], (unsigned long) code);
		CloseHandle (wintest_phnd[i]);
		//NOTE: drop it from the tracked set and keep watching the rest.
		for (size_t j = i; j + 1 < wintest_nprocs; j++) {
			wintest_procs[j] = wintest_procs[j + 1];
			wintest_phnd[j] = wintest_phnd[j + 1];
		}
		wintest_nprocs--;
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
	//NOTE: the next session's first window is a first again.
	wfront_last = NULL;
}


static void wintest_keep_focus (void);

static DWORD WINAPI
wintest_agent_main (void* arg)
{
	(void) arg;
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
		//NOTE: bounded, not INFINITE: idle time watches the launched apps so
		//NOTE: their exit ends the session state (see wintest_watch).
		if (WaitForSingleObject (wjob_work, 200) == WAIT_TIMEOUT) {
			wintest_watch ();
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
		wjob.rc = job.rc;
		wjob_pending = false;
		LeaveCriticalSection (&wjob_cs);
		SetEvent (wjob_done);
	}
	//NOTE: the loop ended (quit request or session closed): mark it so a
	//NOTE: late wintest_agent_run fails fast instead of polling wjob_done
	//NOTE: forever — that hang once made list_windows stall the server.
	EnterCriticalSection (&wjob_cs);
	wagent_exit = true;
	LeaveCriticalSection (&wjob_cs);
	return 0;
}


int
wintest_agent_start (void)
{
	InitializeCriticalSection (&wjob_cs);
	wjob_work = CreateEvent (NULL, FALSE, FALSE, NULL);
	wjob_done = CreateEvent (NULL, FALSE, FALSE, NULL);
	if (!wjob_work || !wjob_done) return -1;
	HANDLE th = CreateThread (NULL, 0, wintest_agent_main, NULL, 0, NULL);
	if (!th) return -1;
	CloseHandle (th);
	return 0;
}


int
wintest_agent_run (wintest_jobfn fn, void* arg)
{
	EnterCriticalSection (&wjob_cs);
	if (wjob_pending) {
		LeaveCriticalSection (&wjob_cs);
		return -1;
	}
	wjob.fn = fn;
	wjob.arg = arg;
	wjob_pending = true;
	LeaveCriticalSection (&wjob_cs);
	SetEvent (wjob_work);
	//NOTE: wait, but give up if the agent thread died on the way in.
	while (WaitForSingleObject (wjob_done, 100) == WAIT_TIMEOUT) {
		EnterCriticalSection (&wjob_cs);
		//NOTE: wagent_exit too: once the session closed the agent thread is
		//NOTE: gone and no job can ever complete; fail fast, do not hang.
		bool dead = wagent_dead || wagent_exit;
		LeaveCriticalSection (&wjob_cs);
		if (dead) return -1;
	}
	EnterCriticalSection (&wjob_cs);
	int rc = wjob.rc;
	LeaveCriticalSection (&wjob_cs);
	return rc;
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
static bool
wintest_pid_tracked (DWORD pid)
{
	for (size_t i = 0; i < wtree_n; i++)
		if (wtree[i] == pid)
			return true;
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
	LONG_PTR ex = GetWindowLongPtr (hwnd, GWL_EXSTYLE);
	if (ex & WS_EX_TOOLWINDOW) return false;
	BOOL cloaked = FALSE;
	if (SUCCEEDED (DwmGetWindowAttribute (hwnd, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked)
		return false;
	RECT r;
	if (!GetWindowRect (hwnd, &r)) return false;
	return (r.right - r.left > 0 && r.bottom - r.top > 0) || IsIconic (hwnd);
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
		char title[512];
		GetWindowTextA (hwnd, title, (int) sizeof title);
		if (!strstr (title, ctx->title_contains)) return TRUE;
	}
	if (ctx->cls) {
		char cls[256];
		if (!GetClassNameA (hwnd, cls, (int) sizeof cls)) return TRUE;
		if (strcmp (cls, ctx->cls) != 0) return TRUE;
	}
	if (ctx->out && ctx->n < (ssize_t) ctx->cap) {
		struct wintest_window* w = &ctx->out[ctx->n];
		w->hwnd = hwnd;
		w->pid = pid;
		w->title[0] = w->cls[0] = '\0';
		GetWindowTextA (hwnd, w->title, (int) sizeof w->title);
		GetClassNameA (hwnd, w->cls, (int) sizeof w->cls);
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
	DWORD pid;
	DWORD exit_code;		// when the child exited before showing a window
	DWORD window_pid;		// the pid whose window ended the wait (0 before one)
	DWORD desc_pid;			// first live process the child spawned, if any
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
	char* cmdline = malloc (8192);
	if (!cmdline) { free (fixed); return NULL; }
	ssize_t n = wintest_quote (cmdline, 8192, fixed);
	free (fixed);
	if (n < 0 || (size_t) n >= 8192) { free (cmdline); return NULL; }
	for (size_t i = 0; i < nargs; i++) {
		if ((size_t) n + 2 >= 8192) break;
		cmdline[n++] = ' ';
		ssize_t q = wintest_quote (cmdline + n, 8192 - (size_t) n, args[i]);
		if (q < 0 || (size_t) n + (size_t) q >= 8192) { free (cmdline); return NULL; }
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
	PROCESS_INFORMATION pi = { 0 };
	//NOTE: called from the agent thread, so the child and its primary thread
	//NOTE: inherit the agent desktop — that is the whole point. Created suspended:
	//NOTE: the job assignment below must land before the first process it spawns.
	BOOL ok = CreateProcessW (NULL, wcmd, NULL, NULL, FALSE, CREATE_SUSPENDED,
				  NULL, wcwd, &si, &pi);
	if (!ok) {
		DWORD err = GetLastError ();
		//NOTE: the command line in the message: "file not found" is only
		//NOTE: actionable knowing which file was not found. The desktop and
		//NOTE: station name: an access/desktop failure is only diagnosable
		//NOTE: knowing which desktop the child was pointed at.
		fprintf (stderr, "wintest: CreateProcess failed (err %lu) for '%ls' "
			 "(lpDesktop '%ls')\n",
			 (unsigned long) err, wcmd, wintest_lp_desktop);
		free (wcmd);
		free (wcwd);
		return -(int) err;	//NOTE: negative rc carries the Win32 error.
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
		wlaunch[wlaunch_n].job = ljob;
		wlaunch[wlaunch_n].root = pi.dwProcessId;
		wlaunch_n++;
	} else if (ljob) {
		fprintf (stderr, "wintest: the launch list reached the %d-entry cap; pid=%lu "
			 "spawns will not be tracked\n", WINTEST_MAX_TREE,
			 (unsigned long) pi.dwProcessId);
		CloseHandle (ljob);
	}
	//NOTE: only now does it run.
	ResumeThread (pi.hThread);
	CloseHandle (pi.hThread);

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
		return 0;
	}

	//NOTE: no window yet is not necessarily a failure — the process may be a
	//NOTE: slow launcher; the caller reports the pid either way, and a slow
	//NOTE: launcher that never exits is still tracked and watched.
	wintest_launch_watch (pi.hProcess, pi.dwProcessId);
	return 1;
}


int
wintest_launch (const char* path, const char* const* args, size_t nargs, const char* cwd,
		int wait_ms, DWORD* pid_out, DWORD* exit_code_out,
		DWORD* window_pid_out, DWORD* desc_pid_out)
{
	struct wintest_launch_args la = { path, args, nargs, cwd, wait_ms, 0, 0, 0, 0 };
	int rc = wintest_agent_run (wintest_launch_job, &la);
	if (pid_out) *pid_out = la.pid;
	if (exit_code_out) *exit_code_out = la.exit_code;
	if (window_pid_out) *window_pid_out = la.window_pid;
	if (desc_pid_out) *desc_pid_out = la.desc_pid;
	return rc;	// 0 a window of the app or a process it spawned is up,
			//NOTE: 1 timed out, 2 exited with nothing alive behind it,
			//NOTE: negative: -Win32Error from CreateProcess.
}


//NOTE: same as wintest_launch but for callers already running ON the agent
//NOTE: thread (the job queue is single-slot, so nesting would deadlock-fail).
int
wintest_launch_agent (const char* path, const char* const* args, size_t nargs, const char* cwd,
		      int wait_ms, DWORD* pid_out, DWORD* exit_code_out,
		      DWORD* window_pid_out, DWORD* desc_pid_out)
{
	struct wintest_launch_args la = { path, args, nargs, cwd, wait_ms, 0, 0, 0, 0 };
	int rc = wintest_launch_job (&la);
	if (pid_out) *pid_out = la.pid;
	if (exit_code_out) *exit_code_out = la.exit_code;
	if (window_pid_out) *window_pid_out = la.window_pid;
	if (desc_pid_out) *desc_pid_out = la.desc_pid;
	return rc;
}


//
//	cleanup
//

static void
wintest_pid_close (DWORD pid)
{
	// WM_CLOSE to every shown window of the pid first, so apps can save.
	static struct wintest_window wins[WINTEST_MAX_WINDOWS];
	struct wintest_enum_ctx ctx = { 0 };
	ctx.pid = pid;
	ctx.out = wins;
	ctx.cap = WINTEST_MAX_WINDOWS;
	EnumDesktopWindows (wintest_desktop, wintest_enum_cb, (LPARAM) &ctx);
	for (ssize_t i = 0; i < ctx.n; i++)
		PostMessage (wins[i].hwnd, WM_CLOSE, 0, 0);

	HANDLE proc = OpenProcess (PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
	if (!proc) return;
	ULONGLONG deadline = GetTickCount64 () + 2000;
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
	if (wintest_desktop) {
		CloseDesktop (wintest_desktop);
		wintest_desktop = NULL;
	}
}
