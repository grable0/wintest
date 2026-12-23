// wintest desktop session: the private desktop, the agent thread that owns
// it, launch, window enumeration and process cleanup.

#include "wintest.h"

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
// open so the agent thread can watch them: a launched app that exits or
// crashes closes the whole session (the server stops), and the kill-on-close
// job below does the reverse (a dead server kills its apps).
static DWORD wintest_procs[WINTEST_MAX_PROCS];
static HANDLE wintest_phnd[WINTEST_MAX_PROCS];
static size_t wintest_nprocs;
static HANDLE wintest_job;		// KILL_ON_JOB_CLOSE, created at init
void (*wintest_session_exit) (void);	// set by main.c: stops the mcpc server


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


// Watch the launched apps: the session ends when the last one exits or
// crashes — a single exit must not tear down its siblings, so a multi-app
// session survives one app going away. Returns true when the session was
// torn down. Runs on the agent thread, which is attached to the desktop.
static bool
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
			wintest_desktop_cleanup ();
			if (wintest_session_exit)
				wintest_session_exit ();
			return true;
		}
	}
	return false;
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
		//NOTE: bounded, not INFINITE: idle time watches the launched apps
		//NOTE: so their exit closes the session (see wintest_watch).
		if (WaitForSingleObject (wjob_work, 200) == WAIT_TIMEOUT) {
			if (wintest_watch ())
				break;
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
		eli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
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
	const char* title_contains;	// NULL: any title
	const char* cls;		// NULL: any class
	HWND match;			// find this exact window
	bool scoped;			// only the session's apps (see wintest_pid_tracked)
	struct wintest_window* out;
	size_t cap;
	ssize_t n;
	bool overflow;
};

//NOTE: the session's apps: the pids this server launched. The window set we
//NOTE: report is theirs and theirs only; anything else on the agent desktop is
//NOTE: disregarded.
static bool
wintest_pid_tracked (DWORD pid)
{
	for (size_t i = 0; i < wintest_nprocs; i++)
		if (wintest_procs[i] == pid)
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
	static HWND wlast_front;
	ssize_t n = wintest_list_windows (wins, WINTEST_MAX_WINDOWS);
	if (n <= 0) return;
	HWND front = wins[0].hwnd;
	for (ssize_t i = 0; i < n; i++)
		if (wins[i].front) {
			front = wins[i].hwnd;
			break;
		}
	if (front == wlast_front)
		return;
	bool first = (wlast_front == NULL);
	wlast_front = front;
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


// Find the first shown window of pid; 0 when none yet.
static HWND
wintest_find_pid_window (DWORD pid)
{
	struct wintest_enum_ctx ctx = { 0 };
	ctx.pid = pid;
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
	//NOTE: inherit the agent desktop — that is the whole point.
	BOOL ok = CreateProcessW (NULL, wcmd, NULL, NULL, FALSE, 0, NULL, wcwd, &si, &pi);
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
	CloseHandle (pi.hThread);
	la->pid = pi.dwProcessId;
	//NOTE: put the child in the kill-on-close job: when this server dies (crash
	//NOTE: or kill) the kernel kills the app too, so the session and its app
	//NOTE: live and die together. Best effort: a failure only loses that guard.
	if (wintest_job && !AssignProcessToJobObject (wintest_job, pi.hProcess))
		fprintf (stderr, "wintest: cannot put pid=%lu in the job (err %lu)\n",
			 (unsigned long) pi.dwProcessId, (unsigned long) GetLastError ());

	// Poll for the first visible window of the child, with a second indicator:
	// a child that exits before showing anything is a stub or a launcher, and
	// waiting it out teaches nothing.
	ULONGLONG deadline = GetTickCount64 () + (ULONGLONG) la->wait_ms;
	bool exited = false;
	do {
		HWND hwnd = wintest_find_pid_window (pi.dwProcessId);
		if (hwnd) {
			//NOTE: tracked from here on: the app is the session's, and the
			//NOTE: agent thread watches it until the session closes.
			if (wintest_nprocs < WINTEST_MAX_PROCS) {
				wintest_procs[wintest_nprocs] = pi.dwProcessId;
				wintest_phnd[wintest_nprocs] = pi.hProcess;
				wintest_nprocs++;
			} else
				CloseHandle (pi.hProcess);
			return 0;
		}
		if (WaitForSingleObject (pi.hProcess, 0) == WAIT_OBJECT_0) {
			exited = true;
			break;
		}
		Sleep (100);
		wintest_pump ();
	} while (GetTickCount64 () < deadline);

	if (exited) {
		//NOTE: the exit code is the signature of a failed launch: 0xC0000142
		//NOTE: means the child could not initialize on this desktop (window
		//NOTE: station/desktop access, or desktop-heap exhaustion — MS KB
		//NOTE: 184802), not that it is a stub. Hand it to the caller.
		GetExitCodeProcess (pi.hProcess, &la->exit_code);
	}

	//NOTE: one last look before calling it a timeout: the window can land
	//NOTE: while the loop sleeps or pumps other jobs, and reporting a timeout
	//NOTE: for a window that is already up is the launch wait's one false alarm.
	if (!exited) {
		HWND late = wintest_find_pid_window (pi.dwProcessId);
		if (late) {
			if (wintest_nprocs < WINTEST_MAX_PROCS) {
				wintest_procs[wintest_nprocs] = pi.dwProcessId;
				wintest_phnd[wintest_nprocs] = pi.hProcess;
				wintest_nprocs++;
			} else
				CloseHandle (pi.hProcess);
			return 0;
		}
	}

	//NOTE: no window yet is not necessarily a failure — the process may be a
	//NOTE: slow launcher; the caller reports the pid either way, and a slow
	//NOTE: launcher that never exits is still tracked and watched.
	if (!exited && wintest_nprocs < WINTEST_MAX_PROCS) {
		wintest_procs[wintest_nprocs] = pi.dwProcessId;
		wintest_phnd[wintest_nprocs] = pi.hProcess;
		wintest_nprocs++;
	} else {
		//NOTE: exited before showing a window (or the table is full): nothing
		//NOTE: to watch, so the handle goes away untracked.
		CloseHandle (pi.hProcess);
	}
	return exited ? 2 : 1;
}


int
wintest_launch (const char* path, const char* const* args, size_t nargs, const char* cwd,
		int wait_ms, DWORD* pid_out, DWORD* exit_code_out)
{
	struct wintest_launch_args la = { path, args, nargs, cwd, wait_ms, 0, 0 };
	int rc = wintest_agent_run (wintest_launch_job, &la);
	if (pid_out) *pid_out = la.pid;
	if (exit_code_out) *exit_code_out = la.exit_code;
	return rc;	// 0 window found, 1 timed out, 2 exited without a window,
			//NOTE: negative: -Win32Error from CreateProcess.
}


//NOTE: same as wintest_launch but for callers already running ON the agent
//NOTE: thread (the job queue is single-slot, so nesting would deadlock-fail).
int
wintest_launch_agent (const char* path, const char* const* args, size_t nargs, const char* cwd,
		      int wait_ms, DWORD* pid_out, DWORD* exit_code_out)
{
	struct wintest_launch_args la = { path, args, nargs, cwd, wait_ms, 0, 0 };
	int rc = wintest_launch_job (&la);
	if (pid_out) *pid_out = la.pid;
	if (exit_code_out) *exit_code_out = la.exit_code;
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
	if (wintest_desktop) {
		CloseDesktop (wintest_desktop);
		wintest_desktop = NULL;
	}
}
