// wintest's half of the input hook: the shared block, the injection, the feed
// the input primitives write through, and the two report lines describe_window
// prints (see hook/wintest_hook.h for what the hook is for).
//
// Three pieces of state live here:
//
//   the block table — one mapped view per launched app, keyed by pid, created
//   while the child is still suspended so the DLL can open it by its own pid;
//   the feeds — key state, motion deltas, wheel and button edges, written under
//   the block's seqlock;
//   the detector — a static read of the target's import tables, which needs no
//   DLL and so works on an app wintest did not hook, or could not.
//
// Nothing here ever fails a launch: a target that cannot be hooked (32-bit,
// access denied, no DLL anywhere) is still driven through the message path
// exactly as before — the report says hook=none and the launch reply says why.

#include "wintest.h"
#include "wintest_hook.h"
#include "hookpe.h"

#include <psapi.h>
#include <stdio.h>
#include <string.h>


//
//	the block table
//

#ifndef WINTEST_MAX_HOOKS
	#define WINTEST_MAX_HOOKS	WINTEST_MAX_TREE
#endif

struct wintest_hookent {
	DWORD pid;
	void* view;
	HANDLE map;
	//NOTE: which hotkey slots have already fired since their key came down —
	//NOTE the matcher's own memory (see wintest_hook_hotkey_match). The block
	//NOTE carries the registration and the one fire signal; the once-per-press
	//NOTE state belongs to the matcher, and lives and dies with the entry.
	uint32_t hotkey_fired;
};

static struct wintest_hookent wintest_hooks[WINTEST_MAX_HOOKS];
static size_t wintest_hook_n;
static CRITICAL_SECTION wintest_hook_cs;
static bool wintest_hook_cs_ready;

// The virtual screen profile set_screen stores (see the section below for the
// accessors): the geometry a hooked app's metrics and enumeration stubs report.
// Unset is the default and means "the real machine" — every stub falls through.
// Session state on the agent thread like everything here; a launch snapshots it
// into the new block, a change rewrites the live ones.
static int32_t wintest_screen_w;
static int32_t wintest_screen_h;
static bool wintest_screen_in_use;

static void
wintest_hook_lock (void)
{
	if (!wintest_hook_cs_ready) {
		InitializeCriticalSection (&wintest_hook_cs);
		wintest_hook_cs_ready = true;
	}
	EnterCriticalSection (&wintest_hook_cs);
}

static void
wintest_hook_unlock (void)
{
	LeaveCriticalSection (&wintest_hook_cs);
}

// The table entry for a pid, or NULL when this app was not hooked (or has gone).
// The caller keeps using it without the lock, like the view below: feeds and
// drops both run on the agent thread.
static struct wintest_hookent*
wintest_hook_ent_for_pid (DWORD pid)
{
	if (!pid) return NULL;
	wintest_hook_lock ();
	struct wintest_hookent* out = NULL;
	for (size_t i = 0; i < wintest_hook_n; i++)
		if (wintest_hooks[i].pid == pid) {
			out = &wintest_hooks[i];
			break;
		}
	wintest_hook_unlock ();
	return out;
}

// The block's writable view for a pid, or NULL when this app was not hooked (or
// has gone). The caller reads and writes it without the lock: the mapping outlives
// the table entry only until the entry is dropped, and a dropped view is unmapped
// under a reader — which is why the drop happens on the agent thread, where every
// feed also runs.
struct wintest_hook_abi*
wintest_hook_for_pid (DWORD pid)
{
	struct wintest_hookent* e = wintest_hook_ent_for_pid (pid);
	return e ? (struct wintest_hook_abi*) e->view : NULL;
}

// The block's name for a pid, built the same way the DLL builds its own (see
// WINTEST_HOOK_NAME_PREFIX): a fixed prefix and the number, by hand because
// mingw's swprintf is the Microsoft one in this build.
static void
wintest_hook_block_name (wchar_t* buf, size_t cap, unsigned long pid)
{
	static const wchar_t* prefix = WINTEST_HOOK_NAME_PREFIX;
	size_t plen = wcslen (prefix);
	wchar_t digits[12];
	size_t nd = 0;
	if (pid == 0) {
		digits[nd++] = L'0';
	} else {
		unsigned long v = pid;
		wchar_t rev[12];
		size_t nr = 0;
		while (v && nr < sizeof rev / sizeof *rev) {
			rev[nr++] = (wchar_t) (L'0' + (v % 10));
			v /= 10;
		}
		while (nr > 0 && nd < sizeof digits / sizeof *digits) digits[nd++] = rev[--nr];
	}
	if (plen + nd + 1 > cap) {
		buf[0] = L'\0';
		return;
	}
	memcpy (buf, prefix, plen * sizeof *prefix);
	for (size_t i = 0; i < nd; i++)
		buf[plen + i] = digits[i];
	buf[plen + nd] = L'\0';
}

// Create the block for a pid, before its first thread runs: the DLL opens the
// mapping named after its own process, so there is no race between the two.
// 0 success, negative failure (the name is too long, the mapping cannot be
// created, the table is full).
int
wintest_hook_block_new (DWORD pid)
{
	if (!pid) return -1;
	wchar_t name[64];
	wintest_hook_block_name (name, sizeof name / sizeof *name, (unsigned long) pid);
	if (!name[0]) return -1;
	wintest_hook_lock ();
	//NOTE: idempotent on the pid: a recycled pid with a live entry keeps it.
	for (size_t i = 0; i < wintest_hook_n; i++)
		if (wintest_hooks[i].pid == pid) {
			wintest_hook_unlock ();
			return 0;
		}
	if (wintest_hook_n >= WINTEST_MAX_HOOKS) {
		wintest_hook_unlock ();
		fprintf (stderr, "wintest: hook: the block table is full (%d); pid=%lu is "
			 "not hooked\n", (int) WINTEST_MAX_HOOKS, (unsigned long) pid);
		return -1;
	}
	HANDLE map = CreateFileMappingW (INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
					 (DWORD) WINTEST_HOOK_BLOCK_SIZE, name);
	if (!map) {
		wintest_hook_unlock ();
		return -1;
	}
	void* view = MapViewOfFile (map, FILE_MAP_WRITE, 0, 0, WINTEST_HOOK_BLOCK_SIZE);
	if (!view) {
		CloseHandle (map);
		wintest_hook_unlock ();
		return -1;
	}
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) view;
	memset (b, 0, sizeof *b);
	b->magic = WINTEST_HOOK_MAGIC;
	b->abi = WINTEST_HOOK_ABI;
	//NOTE: ShowCursor's counter starts at 1, the cursor shown — the state a fresh
	//NOTE desktop's app would find, and 0 would read as "hidden once too often".
	b->show_count = 1;
	//NOTE: a launch snapshots the screen profile: an app launched while one is set
	//NOTE sees it from its first GetSystemMetrics, and one launched without sees
	//NOTE the real machine's.
	if (wintest_screen_in_use) {
		b->vscreen_w = wintest_screen_w;
		b->vscreen_h = wintest_screen_h;
		b->vscreen_set = 1;
	}
	wintest_hooks[wintest_hook_n].pid = pid;
	wintest_hooks[wintest_hook_n].view = view;
	wintest_hooks[wintest_hook_n].map = map;
	//NOTE: zeroed, not inherited: a slot recycled after a drop would otherwise
	//NOTE carry the former occupant's fired mask, and a hotkey whose key is
	//NOTE still down would never fire for the new app.
	wintest_hooks[wintest_hook_n].hotkey_fired = 0;
	wintest_hook_n++;
	wintest_hook_unlock ();
	return 0;
}

// Forget a pid's block: the app is gone (reaped, closed, killed) or the session
// ended with it. The mapping dies with the last handle either way; this is what
// stops the table filling up and what unmaps the view a feed may still hold.
void
wintest_hook_drop_pid (DWORD pid)
{
	if (!pid) return;
	wintest_hook_lock ();
	for (size_t i = 0; i < wintest_hook_n; i++) {
		if (wintest_hooks[i].pid != pid) continue;
		if (wintest_hooks[i].view) UnmapViewOfFile (wintest_hooks[i].view);
		if (wintest_hooks[i].map) CloseHandle (wintest_hooks[i].map);
		for (size_t j = i; j + 1 < wintest_hook_n; j++)
			wintest_hooks[j] = wintest_hooks[j + 1];
		wintest_hook_n--;
		break;
	}
	wintest_hook_unlock ();
}

// Every block gone: the session reset or the desktop is closing.
void
wintest_hook_drop_all (void)
{
	wintest_hook_lock ();
	for (size_t i = 0; i < wintest_hook_n; i++) {
		if (wintest_hooks[i].view) UnmapViewOfFile (wintest_hooks[i].view);
		if (wintest_hooks[i].map) CloseHandle (wintest_hooks[i].map);
		wintest_hooks[i].view = NULL;
		wintest_hooks[i].map = NULL;
	}
	wintest_hook_n = 0;
	wintest_hook_unlock ();
}


//
//	injection
//

// The hook DLL override main.c's --hook= stores (static, NULL when not
// given). argv lives as long as the process, so the pointer is kept as-is.
// Checked before WINTEST_HOOK_DLL and the default locations, so the CLI beats
// the env var.
static const char* wintest_hook_dll_override;

void
wintest_hook_set_dll (const char* path)
{
	wintest_hook_dll_override = path;
}

// The DLL's path, by the resolution rules (first hit wins):
//
//   1. the --hook= override, when set and the file is there;
//   2. WINTEST_HOOK_DLL, when set and the file is there;
//   3. a miss is not a failure: fall through to the defaults below, and
//      *cli_miss / *env_miss say so — the caller's note names the source;
//   4. wintest_hook.dll beside this exe — the location a release keeps it in;
//   5. hook\wintest_hook.dll beside this exe — where the build tree puts it;
//   6. nothing anywhere: the app is simply not hooked, and the caller says so
//      rather than failing the launch.
//
// The CLI override beats the env var: a --hook= hit returns before the env is
// read, so a bogus WINTEST_HOOK_DLL behind a working --hook= is never noticed.
//
// 0 the path in out is the one to use, 1 it is a default found after a
// configured source missed (note the miss), -1 nothing anywhere. cli_miss (when
// not NULL) reports a --hook= that was given and named no file; env_miss (when
// not NULL) receives the env value that was set and named no file, for the
// note — both stay empty when they did not miss.
static int
wintest_hook_dll_path (wchar_t* out, size_t cap, bool* cli_miss,
		       wchar_t* env_miss, size_t env_cap)
{
	if (cli_miss) *cli_miss = false;
	if (env_miss && env_cap) env_miss[0] = L'\0';
	if (wintest_hook_dll_override && *wintest_hook_dll_override) {
		wchar_t wov[32768];
		int wn = MultiByteToWideChar (CP_UTF8, 0, wintest_hook_dll_override, -1,
					      wov, (int) (sizeof wov / sizeof *wov));
		if (wn > 0 && (size_t) wn < sizeof wov / sizeof *wov
		    && GetFileAttributesW (wov) != INVALID_FILE_ATTRIBUTES) {
			size_t len = wcslen (wov);
			if (len + 1 > cap) return -1;
			memcpy (out, wov, (len + 1) * sizeof *out);
			return 0;
		}
		if (cli_miss) *cli_miss = true;
		//NOTE: the miss falls through — a DLL that is there is a DLL,
		//NOTE however it was found.
	}
	const wchar_t* env = _wgetenv (L"WINTEST_HOOK_DLL");
	bool env_missed = false;
	if (env && *env) {
		if (GetFileAttributesW (env) != INVALID_FILE_ATTRIBUTES) {
			size_t len = wcslen (env);
			if (len + 1 > cap) return -1;
			memcpy (out, env, (len + 1) * sizeof *out);
			return 0;
		}
		env_missed = true;
		if (env_miss && env_cap) {
			size_t len = wcslen (env);
			if (len + 1 > env_cap) len = env_cap - 1;
			memcpy (env_miss, env, len * sizeof *env_miss);
			env_miss[len] = L'\0';
		}
	}
	wchar_t exe[MAX_PATH * 4];
	DWORD n = GetModuleFileNameW (NULL, exe, (DWORD) (sizeof exe / sizeof *exe));
	if (!n || n >= sizeof exe / sizeof *exe) return -1;
	wchar_t* slash = wcsrchr (exe, L'\\');
	if (!slash) return -1;
	//NOTE: joined by hand rather than with a printf family: mingw's swprintf is
	//NOTE the Microsoft one unless __USE_MINGW_ANSI_STDIO is set, and this build
	//NOTE sets it the other way.
	static const wchar_t* const tails[] = { L"wintest_hook.dll", L"hook\\wintest_hook.dll" };
	size_t base = (size_t) (slash - exe) + 1;	//NOTE: up to and including the slash.
	bool configured_missed = (cli_miss && *cli_miss) || env_missed;
	for (size_t i = 0; i < WINTEST_COUNTOF (tails); i++) {
		size_t tlen = wcslen (tails[i]);
		if (base + tlen + 1 > cap) continue;
		memcpy (out, exe, base * sizeof *out);
		memcpy (out + base, tails[i], (tlen + 1) * sizeof *out);
		if (GetFileAttributesW (out) == INVALID_FILE_ATTRIBUTES) continue;
		return configured_missed ? 1 : 0;
	}
	return -1;
}

// Is the target 32-bit? The DLL is 64-bit, and a 32-bit process cannot load it.
static bool
wintest_hook_is_wow (HANDLE hproc)
{
	typedef BOOL (WINAPI *t) (HANDLE, BOOL*);
	t fn = (t) (void*) GetProcAddress (GetModuleHandleW (L"kernel32.dll"), "IsWow64Process");
	if (!fn) return false;
	BOOL wow = FALSE;
	if (!fn (hproc, &wow)) return false;
	return wow != FALSE;
}

// Load the DLL into the target. The child was created by wintest, so it is ours
// to write to; the classic remote-thread recipe, with a deadline so a target that
// refuses remote threads costs a wait and not the launch.
// 0 injected, negative why: -1 no DLL to inject, -2 32-bit target, -3 the write
// or the thread failed, -4 the load did not finish in time.
// note/notecap (when not NULL) receive the launch reply's one-line hook note:
// the -1 reason, or the configured-source fallback ("--hook=... /
// WINTEST_HOOK_DLL=... not found — using ... instead") when the DLL was found
// after all; untouched otherwise, and the caller fills in its own reasons for
// the other negative rcs.
int
wintest_hook_inject (HANDLE hproc, DWORD pid, char* note, size_t notecap)
{
	if (!hproc) return -3;
	if (wintest_hook_is_wow (hproc)) {
		fprintf (stderr, "wintest: hook: pid=%lu is 32-bit; the hook DLL is 64-bit, "
			 "so it runs unhooked\n", (unsigned long) pid);
		return -2;
	}
	wchar_t dll[MAX_PATH * 4];
	wchar_t env_miss[MAX_PATH * 4];
	bool cli_miss = false;
	int found = wintest_hook_dll_path (dll, sizeof dll / sizeof *dll, &cli_miss,
					   env_miss, sizeof env_miss / sizeof *env_miss);
	//NOTE: the configured sources that missed, as the note names them. A hit
	//NOTE at any source stops the resolve, so miss stays empty on a clean one.
	bool env_given_missed = env_miss[0] != L'\0';
	bool both = cli_miss && env_given_missed;
	char miss[512];
	miss[0] = '\0';
	if (both || cli_miss || env_given_missed) {
		char envu[MAX_PATH * 4] = { 0 };
		if (env_given_missed)
			wintest_wtext_to_utf8 (env_miss, (int) wcslen (env_miss), envu, sizeof envu);
		if (both)
			snprintf (miss, sizeof miss, "--hook=%s and WINTEST_HOOK_DLL=%s",
				  wintest_hook_dll_override, envu);
		else if (cli_miss)
			snprintf (miss, sizeof miss, "--hook=%s", wintest_hook_dll_override);
		else
			snprintf (miss, sizeof miss, "WINTEST_HOOK_DLL=%s", envu);
	}
	if (found < 0) {
		fprintf (stderr, "wintest: hook: no hook DLL beside wintest.exe, in its "
			 "hook\\ directory, in WINTEST_HOOK_DLL, or in --hook=; pid=%lu runs "
			 "unhooked\n", (unsigned long) pid);
		if (note && notecap) {
			if (miss[0])
				snprintf (note, notecap,
					  "the %s configured for this server %s not found, and "
					  "there is no hook DLL beside wintest.exe (or in its "
					  "hook\\ directory) either — the app runs unhooked; "
					  "the message path drives it",
					  miss, both ? "were" : "was");
			else
				snprintf (note, notecap,
					  "no hook DLL beside wintest.exe (or in its hook\\ directory) "
					  "— the app runs unhooked; the message path drives it");
		}
		return -1;
	}
	if (found == 1 && note && notecap && miss[0]) {
		char dllu[MAX_PATH * 4] = { 0 };
		wintest_wtext_to_utf8 (dll, (int) wcslen (dll), dllu, sizeof dllu);
		snprintf (note, notecap, "%s not found — using %s instead", miss, dllu);
		fprintf (stderr, "wintest: hook: %s not found; using %ls instead\n", miss, dll);
	}
	if (!wintest_hook_for_pid (pid)) {
		//NOTE: the block is what the DLL opens; without one it would load and
		//NOTE do nothing, so there is no point loading it.
		if (wintest_hook_block_new (pid)) return -3;
	}

	//NOTE: kernel32 sits at the same address in every process on Windows (system
	//NOTE DLLs are mapped once per session), so the address resolved here is the
	//NOTE target's LoadLibraryW.
	typedef HMODULE (WINAPI *loadlib_t) (LPCWSTR);
	loadlib_t loadlib = (loadlib_t) (void*) GetProcAddress (GetModuleHandleW (L"kernel32.dll"),
								"LoadLibraryW");
	if (!loadlib) return -3;

	size_t bytes = (wcslen (dll) + 1) * sizeof (wchar_t);
	void* remote = VirtualAllocEx (hproc, NULL, bytes, MEM_COMMIT | MEM_RESERVE,
				       PAGE_READWRITE);
	if (!remote) return -3;
	SIZE_T wrote = 0;
	if (!WriteProcessMemory (hproc, remote, dll, bytes, &wrote) || wrote != bytes) {
		VirtualFreeEx (hproc, remote, 0, MEM_RELEASE);
		return -3;
	}
	HANDLE thread = CreateRemoteThread (hproc, NULL, 0, (LPTHREAD_START_ROUTINE) (void*) loadlib,
					   remote, 0, NULL);
	if (!thread) {
		VirtualFreeEx (hproc, remote, 0, MEM_RELEASE);
		return -3;
	}
	DWORD wait = WaitForSingleObject (thread, WINTEST_HOOK_INJECT_MS);
	//NOTE: the string stays allocated until the load is done: freeing it while
	//NOTE LoadLibraryW is still reading it would be a use-after-free in the target.
	if (wait != WAIT_OBJECT_0) {
		CloseHandle (thread);
		fprintf (stderr, "wintest: hook: LoadLibraryW in pid=%lu did not finish within "
			 "%d ms; it may still load, and the app is drivable either way\n",
			 (unsigned long) pid, WINTEST_HOOK_INJECT_MS);
		return -4;
	}
	//NOTE: the block's own state is what the DLL marks when its patches are in;
	//NOTE the thread's exit code (LoadLibraryW's return, truncated to a DWORD) is
	//NOTE printed with it, because a 0 there does not mean it failed: a 64-bit
	//NOTE module can load above the 4 GiB line at an address whose low half is
	//NOTE zero (measured 2026-12-29: a DLL that loaded and installed cleanly
	//NOTE reported 0). So what decides is the block, waited for briefly.
	DWORD loaded = 0;
	GetExitCodeThread (thread, &loaded);
	CloseHandle (thread);
	VirtualFreeEx (hproc, remote, bytes, MEM_RELEASE);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	for (int i = 0; i < 20; i++) {
		if (b && b->alive) return 0;
		Sleep (25);
	}
	fprintf (stderr, "wintest: hook: the DLL loaded into pid=%lu but did not mark the "
		 "block alive (LoadLibraryW returned %p); the app runs unhooked\n",
		 (unsigned long) pid, (void*) (uintptr_t) loaded);
	return -3;
}


//
//	the feeds
//

// Should this call feed the hook at all? mode 1 (messages only) says no; mode 2
// (hook only) and 0 (auto) say yes — an app with no block costs one lookup and
// nothing else, so "auto" needs no cleverness to be safe.
static bool
wintest_hook_feed_ok (int mode)
{
	return mode != WINTEST_INPUT_MODE_MESSAGES;
}

// Take the block under the write lock. The seqlock alone would let two writers
// (wintest feeding, the stub consuming) interleave; `lock` keeps them apart and
// `seq` tells a reader the snapshot it has is whole.
static void
wintest_hook_begin (struct wintest_hook_abi* b)
{
	while (InterlockedExchange ((volatile LONG*) &b->lock, 1))
		Sleep (0);
	b->seq += 1;
}

static void
wintest_hook_end (struct wintest_hook_abi* b)
{
	//NOTE: one batch. The DLL's pump posts one WM_INPUT per bump, so what wintest
	//NOTE fed is delivered once and an app that ignores it is not spammed.
	b->notify += 1;
	b->seq += 1;
	InterlockedExchange ((volatile LONG*) &b->lock, 0);
}

// Are every mod in the mask down? The feed writes what the agent pressed: ctrl
// arrives as VK_CONTROL, alt as VK_MENU or a side-specific spelling, shift as
// VK_SHIFT or a side, win as VK_LWIN or VK_RWIN — the mask accepts each
// spelling, the way a real chord fires whichever side was pressed.
static bool
wintest_hook_mods_down (const volatile uint8_t* ks, uint32_t mods)
{
	if ((mods & MOD_ALT) && !(ks[VK_MENU] & 1) &&
	    !(ks[VK_LMENU] & 1) && !(ks[VK_RMENU] & 1))
		return false;
	if ((mods & MOD_CONTROL) && !(ks[VK_CONTROL] & 1) && !(ks[VK_RCONTROL] & 1))
		return false;
	if ((mods & MOD_SHIFT) && !(ks[VK_SHIFT] & 1) &&
	    !(ks[VK_LSHIFT] & 1) && !(ks[VK_RSHIFT] & 1))
		return false;
	if ((mods & MOD_WIN) && !(ks[VK_LWIN] & 1) && !(ks[VK_RWIN] & 1))
		return false;
	return true;
}

// The hotkey table as the app filled it through the stubs. A chord fires once
// per press — when its own key is down and every mod in the mask is down, on
// whichever key-down completes it — and re-arms when its key comes back up.
// `fired` is the matcher's own per-slot memory, wintest side: the block carries
// the registration and the one fire signal, and the once-per-press state belongs
// to neither. Returns the slot's index+1 to fire, or 0.
static uint32_t
wintest_hook_hotkey_match (struct wintest_hookent* ent, struct wintest_hook_abi* b,
			   WORD vk, bool down)
{
	uint32_t n = b->hotkey_n;
	if (n > WINTEST_HOOK_HOTKEY_MAX) n = WINTEST_HOOK_HOTKEY_MAX;
	if (!down) {
		//NOTE: the chord's key coming up re-arms its entries — the only
		//NOTE re-arm there is, so a mod let go and pressed again while the
		//NOTE key stays down does not fire twice.
		for (uint32_t i = 0; i < n; i++)
			if (b->hotkey_hwnd[i] && (WORD) b->hotkey_vk[i] == vk)
				ent->hotkey_fired &= ~(1u << i);
		return 0;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (!b->hotkey_hwnd[i] || (ent->hotkey_fired & (1u << i))) continue;
		uint32_t k = (uint32_t) b->hotkey_vk[i];
		if (k >= (uint32_t) sizeof b->key_state || !(b->key_state[k] & 1))
			continue;	//NOTE: the chord's own key is not down.
		if (!wintest_hook_mods_down (b->key_state, b->hotkey_mods[i]))
			continue;
		ent->hotkey_fired |= (1u << i);
		return i + 1;
	}
	return 0;
}

// A key's state: down, and "changed" so a poller's toggle bit reads as an edge.
// The hotkey table rides along: a key-down that completes a registered chord
// sets the block's fire signal, which the DLL's pump turns into WM_HOTKEY.
void
wintest_hook_feed_key (HWND hwnd, int mode, WORD vk, bool down)
{
	if (!wintest_hook_feed_ok (mode) || !hwnd) return;
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	struct wintest_hookent* ent = wintest_hook_ent_for_pid (pid);
	if (!ent) return;
	struct wintest_hook_abi* b = (struct wintest_hook_abi*) ent->view;
	if (!b || (unsigned) vk >= (unsigned) sizeof b->key_state) return;
	wintest_hook_begin (b);
	if (down) {
		b->key_state[vk] |= 0x81;	//NOTE: down, and changed.
	} else {
		b->key_state[vk] &= (uint8_t) ~0x01;
		b->key_state[vk] |= 0x80;	//NOTE: the release is an edge too.
	}
	uint32_t fire = wintest_hook_hotkey_match (ent, b, vk, down);
	if (fire) b->hotkey_fire = fire;
	wintest_hook_end (b);
}

// A pointer motion as the delta raw input wants: what an app in relative mode
// turns its view by, and the one thing a posted WM_MOUSEMOVE cannot say.
void
wintest_hook_feed_motion (HWND hwnd, int mode, int dx, int dy)
{
	if (!wintest_hook_feed_ok (mode) || (!dx && !dy)) return;
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	if (!b) return;
	wintest_hook_begin (b);
	//NOTE: the window this feed is aimed at, so the DLL's pump can post the raw
	//NOTE report to it: an app that registered for raw input before the DLL landed
	//NOTE never tells us, and its registration is the only other source.
	b->target = (uintptr_t) hwnd;
	b->dx += dx;
	b->dy += dy;
	//NOTE: an app that pulls raw input from its own thread is blocked waiting for
	//NOTE the queue's raw-input flag, which nothing posted sets, so the DLL answers
	//NOTE that wait out of hand — up to this many times per feed, which bounds an
	//NOTE app that waits and then never reads.
	b->wake_budget = WINTEST_HOOK_WAKE_BUDGET;
	wintest_hook_end (b);
}

// The wheel, in notches: the block carries WHEEL_DELTA units, as the driver does.
void
wintest_hook_feed_wheel (HWND hwnd, int mode, int notches)
{
	if (!wintest_hook_feed_ok (mode) || !notches) return;
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	if (!b) return;
	wintest_hook_begin (b);
	b->wheel += notches * 120;
	b->wake_budget = WINTEST_HOOK_WAKE_BUDGET;
	wintest_hook_end (b);
}

// A button press or release, as the RI_MOUSE_* edges the raw report carries.
void
wintest_hook_feed_button (HWND hwnd, int mode, uint8_t edges)
{
	if (!wintest_hook_feed_ok (mode) || !edges) return;
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	if (!b) return;
	wintest_hook_begin (b);
	b->buttons |= edges;
	b->wake_budget = WINTEST_HOOK_WAKE_BUDGET;
	wintest_hook_end (b);
}

// The virtual cursor's position: what GetCursorPos answers from inside the app.
// `screen` is the same agent-desktop screen point the posted pointer message is
// derived from (wintest_hook_motion has both), so the cursor and the messages can
// never disagree — one coherent cursor. wintest re-anchors here on every pointer
// primitive; the app's own SetCursorPos moves the cursor between feeds. mode 1
// leaves the app entirely alone, like every feed.
void
wintest_hook_set_cursor (HWND hwnd, int mode, POINT screen)
{
	if (!wintest_hook_feed_ok (mode) || !hwnd) return;
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	if (!b) return;
	wintest_hook_begin (b);
	//NOTE: clamped into the app's virtual clip, the way the OS clamps a cursor
	//NOTE move into a clip: wintest's pointer and the app's own ClipCursor then
	//NOTE agree on one rectangle. The agent's points are inside the window they
	//NOTE were computed from, so this only bites an app that clips to something
	//NOTE smaller than the window.
	int32_t x = (int32_t) screen.x;
	int32_t y = (int32_t) screen.y;
	if (b->has_clip) {
		if (x < b->vclip_left) x = b->vclip_left;
		if (x > b->vclip_right - 1) x = b->vclip_right - 1;
		if (y < b->vclip_top) y = b->vclip_top;
		if (y > b->vclip_bottom - 1) y = b->vclip_bottom - 1;
	}
	b->vx = x;
	b->vy = y;
	b->has_v = 1;
	wintest_hook_end (b);
}


//
//	the virtual screen profile
//
// set_screen's state and the two things a change has to do: reach the blocks
// that already exist (rewrite them under each block's write lock) and reach the
// apps inside them (the display-change notifications a real resolution change
// would fire). A launch in between snapshots whatever is stored, so an app that
// starts mid-session gets the current profile like any other.

// The geometry's bounds: below 16 px nothing renders, above 16384 the numbers
// stop fitting a RECT's comfortable arithmetic. One place, so the tool and any
// later caller cannot disagree about what a valid screen is.
#ifndef WINTEST_SCREEN_MIN
	#define WINTEST_SCREEN_MIN 16
#endif
#ifndef WINTEST_SCREEN_MAX
	#define WINTEST_SCREEN_MAX 16384
#endif

// Store a profile and rewrite every live block with it. 0 success, -1 out of
// range (nothing stored, nothing rewritten).
int
wintest_screen_profile_set (int width, int height)
{
	if (width < WINTEST_SCREEN_MIN || width > WINTEST_SCREEN_MAX ||
	    height < WINTEST_SCREEN_MIN || height > WINTEST_SCREEN_MAX)
		return -1;
	wintest_screen_w = (int32_t) width;
	wintest_screen_h = (int32_t) height;
	wintest_screen_in_use = true;
	wintest_hook_lock ();
	for (size_t i = 0; i < wintest_hook_n; i++) {
		struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_hooks[i].view;
		if (!b) continue;
		wintest_hook_begin (b);
		b->vscreen_w = wintest_screen_w;
		b->vscreen_h = wintest_screen_h;
		b->vscreen_set = 1;
		wintest_hook_end (b);
	}
	wintest_hook_unlock ();
	return 0;
}

// Drop the profile: every live block goes back to fall-through, the real
// machine's metrics.
void
wintest_screen_profile_clear (void)
{
	wintest_screen_in_use = false;
	wintest_hook_lock ();
	for (size_t i = 0; i < wintest_hook_n; i++) {
		struct wintest_hook_abi* b = (struct wintest_hook_abi*) wintest_hooks[i].view;
		if (!b) continue;
		wintest_hook_begin (b);
		b->vscreen_set = 0;
		wintest_hook_end (b);
	}
	wintest_hook_unlock ();
}

// The stored profile, and whether one is stored at all.
bool
wintest_screen_profile_get (int* width, int* height)
{
	if (width) *width = wintest_screen_in_use ? (int) wintest_screen_w : 0;
	if (height) *height = wintest_screen_in_use ? (int) wintest_screen_h : 0;
	return wintest_screen_in_use;
}

// The notification a real display change fires, at the apps that are running:
// WM_DISPLAYCHANGE carrying the packed geometry (0,0 for a clear — an app
// re-queries either way), to every top-level window of every hooked app on the
// agent desktop.
//
//NOTE: window by window, never HWND_BROADCAST: a broadcast reaches the user's
//NOTE own desktop too, which is the one audience these messages must not have.
//
//NOTE: WM_SETTINGCHANGE is not sent alongside it, though a real display change
//NOTE fires both, because Windows refuses it cross-process in the only form an
//NOTE app can usefully send. PostMessage and SendNotifyMessage reject it with
//NOTE ERROR_MESSAGE_SYNC_ONLY (measured 2026-12-31), and a synchronous send only
//NOTE goes through with an integer lParam: a string lParam is rejected whether it
//NOTE points into wintest's address space (not delivered at all) or into the app's
//NOTE own memory (the sender's pointer check fails — measured the same day). The
//NOTE integer-lParam form does go through a synchronous send, but it carries no
//NOTE string and a send to a hung app blocks the notify loop. WM_DISPLAYCHANGE is
//NOTE the message a display-aware app re-queries on, geometry and all, so the
//NOTE notification is complete without WM_SETTINGCHANGE.
void
wintest_screen_notify (int width, int height)
{
	static struct wintest_window wins[WINTEST_MAX_WINDOWS];
	ssize_t n = wintest_list_windows (wins, WINTEST_MAX_WINDOWS);
	LPARAM wp = 0;
	LPARAM lp = MAKELPARAM ((WORD) (int16_t) width, (WORD) (int16_t) height);
	for (ssize_t i = 0; i < n; i++) {
		if (!wintest_hook_for_pid (wins[i].pid)) continue;
		PostMessageW (wins[i].hwnd, WM_DISPLAYCHANGE, wp, lp);
	}
}


//
//	the virtual clipboard (the set_clipboard tool's half)
//

//NOTE: the write path, as the stubs' inverse: under each target block's write
//NOTE lock the bytes and the format land in the block and clip_seq bumps, so
//NOTE the app's GetClipboardData stub sees a coherent new clipboard — and the
//NOTE sequence bump is what invalidates the DLL's cached HGLOBAL for it, the
//NOTE stub rebuilding the handle on the app's next read. wintest never touches
//NOTE that handle (see the block's note on clip_hg).

//NOTE: the plain lock, the DLL's reader side mirrored here: the writers — the
//NOTE feeds above and the DLL's own stubs — hold it across their whole write,
//NOTE so the tool's clipboard read takes it too and cannot catch the header and
//NOTE the bytes from two different states. No sequence dance: a read changes
//NOTE nothing, and the bytes live past the snapshot's header.
static void
wintest_hook_read_lock (struct wintest_hook_abi* b)
{
	while (InterlockedExchange ((volatile LONG*) &b->lock, 1))
		Sleep (0);
}

static void
wintest_hook_read_unlock (struct wintest_hook_abi* b)
{
	InterlockedExchange ((volatile LONG*) &b->lock, 0);
}

// The pids that have a block, up to cap; how many were copied. The tool walks
// these for a broadcast; a pid that goes away in between costs its step a
// lookup that finds nothing, which the steps below already handle.
size_t
wintest_hook_pids (DWORD* pids, size_t cap)
{
	wintest_hook_lock ();
	size_t n = 0;
	for (size_t i = 0; i < wintest_hook_n && n < cap; i++)
		pids[n++] = wintest_hooks[i].pid;
	wintest_hook_unlock ();
	return n;
}

//NOTE: the notification the real clipboard makes to windows that listen for
//NOTE format changes: posted at the app's top-level windows after a write, the
//NOTE way a real clipboard change reaches an app that asked with
//NOTE AddClipboardFormatListener. The stubs do not track listeners, so every
//NOTE top-level window hears it — an app that did not ask ignores a message
//NOTE DefWindowProc knows nothing of. The walk is by pid through the desktop's
//NOTE top-level windows, never EnumThreadWindows: that one takes a thread id,
//NOTE and a pid handed to it enumerates nothing (measured 2026-12-29 — the
//NOTE probe never heard the write it was sent).
static BOOL CALLBACK
wintest_clip_enum_cb (HWND hwnd, LPARAM lp)
{
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	if (pid != (DWORD) lp) return TRUE;
	PostMessageW (hwnd, WM_CLIPBOARDUPDATE, 0, 0);
	return TRUE;
}

static void
wintest_clip_notify (DWORD pid)
{
	EnumWindows (wintest_clip_enum_cb, (LPARAM) (uintptr_t) pid);
}

// The write itself, under the block's lock: bytes, format, sequence bump, and
// the DLL's cached handle dropped.
static void
wintest_clip_write (struct wintest_hook_abi* b, uint32_t fmt, const uint8_t* bytes, size_t len)
{
	wintest_hook_begin (b);
	b->clip_valid = 1;
	b->clip_fmt = fmt;
	b->clip_len = (uint32_t) len;
	if (len) memcpy (b->clip_data, bytes, len);
	b->clip_seq += 1;
	b->clip_hg = 0;
	wintest_hook_end (b);
}

// Set one app's clipboard and tell its windows. 0 ok; -1 no block for the pid;
// -2 the bytes do not fit the block's cap (the tool refuses those first).
int
wintest_clip_set (DWORD pid, uint32_t fmt, const uint8_t* bytes, size_t len)
{
	if (len > WINTEST_HOOK_CLIP_CAP) return -2;
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	if (!b) return -1;
	wintest_clip_write (b, fmt, bytes, len);
	wintest_clip_notify (pid);
	return 0;
}

// Set every hooked app's clipboard and tell their windows: the same write, once
// per block. How many apps were written; 0 when none is hooked, or the bytes do
// not fit.
int
wintest_clip_set_all (uint32_t fmt, const uint8_t* bytes, size_t len)
{
	if (len > WINTEST_HOOK_CLIP_CAP) return 0;
	DWORD pids[WINTEST_MAX_HOOKS];
	size_t n = wintest_hook_pids (pids, WINTEST_MAX_HOOKS);
	int written = 0;
	for (size_t i = 0; i < n; i++) {
		if (wintest_clip_set (pids[i], fmt, bytes, len)) continue;
		written++;
	}
	return written;
}

// Read one app's clipboard out: *fmt and *len say what is stored (0/0 when
// nothing is), and up to cap bytes are copied. 0 ok; -1 no block for the pid;
// -2 nothing stored; -3 the buffer is smaller than what is stored — *len then
// says how much it would need.
int
wintest_clip_get (DWORD pid, uint32_t* fmt, uint32_t* len, uint8_t* buf, size_t cap)
{
	if (fmt) *fmt = 0;
	if (len) *len = 0;
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	if (!b) return -1;
	wintest_hook_read_lock (b);
	uint32_t valid = b->clip_valid;
	uint32_t f = b->clip_fmt;
	uint32_t n = b->clip_len;
	if (n > (uint32_t) WINTEST_HOOK_CLIP_CAP) n = (uint32_t) WINTEST_HOOK_CLIP_CAP;
	if (valid && n && buf && n > cap) {
		wintest_hook_read_unlock (b);
		if (fmt) *fmt = f;
		if (len) *len = n;
		return -3;
	}
	if (valid && n && buf) memcpy (buf, b->clip_data, n);
	wintest_hook_read_unlock (b);
	if (!valid) return -2;
	if (fmt) *fmt = f;
	if (len) *len = n;
	return 0;
}


//
//	the report describe_window prints
//

// Which APIs an app imports, read out of its own images: no DLL, no injection,
// so this works on an app wintest could not hook and on one it never touched.
struct wintest_detectent {
	const char* api;
	const char* module;		// when set, only that module's import counts
};

static const struct wintest_detectent wintest_detected[] = {
	{ "GetAsyncKeyState", NULL },
	{ "GetKeyState", NULL },
	{ "GetRawInputData", NULL },
	{ "GetRawInputBuffer", NULL },
	{ "RegisterRawInputDevices", NULL },
	{ "RegisterHotKey", NULL },
	{ "SetWindowsHookExW", NULL },
	{ "XInputGetState", NULL },
	{ "SDL_GetKeyboardState", NULL },
	{ "SDL_GetMouseState", NULL },
};

// The DLLs whose presence says something about how an app takes input, even
// though nothing is imported from them by name in the list above.
static const char* const wintest_detectdll[] = {
	"dinput8.dll", "xinput1_3.dll", "xinput1_4.dll", "SDL2.dll",
};

// Case-insensitive equality for the DLL names: the import directory spells them
// as the file spells them, but not always the same way twice.
static bool
wintest_ieq (const char* a, const char* b)
{
	while (*a && *b) {
		char ca = *a >= 'A' && *a <= 'Z' ? (char) (*a + 32) : *a;
		char cb = *b >= 'A' && *b <= 'Z' ? (char) (*b + 32) : *b;
		if (ca != cb) return false;
		a++;
		b++;
	}
	return *a == *b;
}

struct wintest_detectctx {
	HANDLE proc;
	char found[WINTEST_COUNTOF (wintest_detected)][96];
	size_t nfound;
	char dlls[WINTEST_COUNTOF (wintest_detectdll)][64];
	size_t ndlls;
};

// The reader the walk goes through: every range bounded by the module's own
// SizeOfImage, so a malformed image cannot walk the walk into unmapped memory.
struct wintest_remoteread {
	HANDLE proc;
	uintptr_t base;
	size_t size;
};

static int
wintest_read_remote (void* arg, uintptr_t addr, void* buf, size_t len)
{
	struct wintest_remoteread* r = (struct wintest_remoteread*) arg;
	if (!r->proc || addr < r->base) return -1;
	if ((size_t) (addr - r->base) + len > r->size) return -1;
	SIZE_T got = 0;
	return ReadProcessMemory (r->proc, (void*) addr, buf, len, &got) && got == len ? 0 : -1;
}

static void
wintest_detect_hit (void* arg, const char* dll, const char* func, uintptr_t iat)
{
	(void) iat;
	struct wintest_detectctx* c = (struct wintest_detectctx*) arg;
	//NOTE: the DLL names are worth knowing on their own: SDL2.dll is what tells
	//NOTE an agent that the app is an SDL app, whatever it imports from it.
	for (size_t i = 0; i < WINTEST_COUNTOF (wintest_detectdll); i++) {
		if (!wintest_ieq (dll, wintest_detectdll[i])) continue;
		bool have = false;
		for (size_t k = 0; k < c->ndlls; k++)
			if (strcmp (c->dlls[k], wintest_detectdll[i]) == 0) { have = true; break; }
		if (!have && c->ndlls < WINTEST_COUNTOF (c->dlls)) {
			memcpy (c->dlls[c->ndlls], wintest_detectdll[i],
				strlen (wintest_detectdll[i]) + 1);
			c->ndlls++;
		}
	}
	for (size_t i = 0; i < WINTEST_COUNTOF (wintest_detected); i++) {
		if (strcmp (wintest_detected[i].api, func) != 0) continue;
		//NOTE: one entry per API, not per module: an app that imports
		//NOTE GetKeyState from user32 and from its own DLL wants one name in the
		//NOTE line, not two. The DLL names are their own list below.
		bool have = false;
		for (size_t k = 0; k < c->nfound; k++)
			if (strcmp (c->found[k], wintest_detected[i].api) == 0) {
				have = true;
				break;
			}
		if (!have && c->nfound < WINTEST_COUNTOF (c->found)) {
			snprintf (c->found[c->nfound], sizeof c->found[0], "%s", func);
			c->nfound++;
		}
	}
}

// One line: "input: apis=GetAsyncKeyState GetRawInputData SDL2.dll" — the APIs
// the app reads beside the message queue, one name each, then the DLLs whose
// presence says how it takes input. Nothing at all when the process cannot be read
// or imports none of them.
void
wintest_hook_detect (DWORD pid, char* out, size_t cap, size_t* n)
{
	if (!pid || !out) return;
	HANDLE proc = OpenProcess (PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
	if (!proc) return;
	struct wintest_detectctx ctx;
	memset (&ctx, 0, sizeof ctx);
	ctx.proc = proc;

	//NOTE: the module list comes from psapi, which needs the full query right;
	//NOTE a process that refuses it (protected, or already gone) reports nothing
	//NOTE rather than guessing.
	static HMODULE mods[512];
	DWORD cb = 0;
	if (EnumProcessModulesEx (proc, mods, sizeof mods, &cb, LIST_MODULES_ALL)) {
		size_t nmods = cb / sizeof (HMODULE);
		if (nmods > sizeof mods / sizeof *mods) nmods = sizeof mods / sizeof *mods;
		for (size_t i = 0; i < nmods; i++) {
			MODULEINFO mi = { 0 };
			if (!GetModuleInformation (proc, mods[i], &mi, sizeof mi)) continue;
			if (!mi.lpBaseOfDll || !mi.SizeOfImage) continue;
			struct wintest_remoteread rr = { proc, (uintptr_t) mi.lpBaseOfDll,
							 (size_t) mi.SizeOfImage };
			wintest_pe_imports ((uintptr_t) mi.lpBaseOfDll, rr.size,
					    wintest_read_remote, &rr, wintest_detect_hit, &ctx);
		}
	}
	CloseHandle (proc);

	if (!ctx.nfound && !ctx.ndlls) return;
	size_t k = *n;
	k = wintest_append (out, cap, k, "input: apis=");
	for (size_t i = 0; i < ctx.nfound; i++)
		k = wintest_append (out, cap, k, "%s%s", i ? " " : "", ctx.found[i]);
	for (size_t i = 0; i < ctx.ndlls; i++)
		k = wintest_append (out, cap, k, " %s", ctx.dlls[i]);
	//NOTE: the newline is part of the line, so *n counts it: leaving it out let the
	//NOTE next reader (the hook's own report, right behind) write over it and the
	//NOTE two lines ran together in describe_window (measured 2026-12-29).
	*n = wintest_append (out, cap, k, "\n");
}

// The hook's own state: whether the patches are in, what the app registered for,
// and how many times each stub has been called. The counts are the point — a hook
// that is alive but never called is an API the app resolved once through
// GetProcAddress, which no IAT patch can reach.
void
wintest_hook_report (DWORD pid, char* out, size_t cap, size_t* n)
{
	if (!out) return;
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	size_t k = *n;
	if (!b) {
		*n = wintest_append (out, cap, k, "input: hook=none (app was not hooked, "
				     "or wintest could not inject)\n");
		return;
	}
	if (!b->alive) {
		*n = wintest_append (out, cap, k,
				     "input: hook=block only (the DLL is not in this process)\n");
		return;
	}
	char reg[32] = { 0 };
	size_t rn = 0;
	if (b->registered & WINTEST_HOOK_REG_MOUSE) reg[rn++] = 'm';
	if (b->registered & WINTEST_HOOK_REG_KEYBOARD) reg[rn++] = 'k';
	if (b->registered & WINTEST_HOOK_REG_HID) reg[rn++] = 'h';
	reg[rn] = '\0';
	//NOTE: the short names keep step with the WINTEST_HOOK_* indices above, which
	//NOTE are what the DLL's counts[] are indexed by; the DLL keeps its own copy
	//NOTE of them for the same reason (no link between the two binaries).
	static const char* const shortnames[WINTEST_HOOK_NCOUNTS] = {
		"async", "keystate", "raw", "reg", "rawbuf", "qstatus", "msgwait", "msgwaitex",
		"foreground", "clip", "curpos", "show", "getcur", "getclip", "kbstate", "setkb",
		"sysmetrics", "spi", "enummon", "moninfo", "qdc", "chgdisp", "setdc",
		"reghotkey", "unreghotkey",
		"clipopen", "clipclose", "clipempty", "clipset", "clipget", "clipenum",
		"clipavail", "clipseq", "notifyicon",
	};
	k = wintest_append (out, cap, k,
			    "input: hook=alive modules=%u registered=%s counts",
			    (unsigned) b->modules, rn ? reg : "-");
	for (int i = 0; i < WINTEST_HOOK_NCOUNTS; i++)
		k = wintest_append (out, cap, k, " %s=%llu", shortnames[i],
				    (unsigned long long) b->counts[i]);
	//NOTE: the signature of a pointer the app cached through GetProcAddress: the
	//NOTE patches are in, the app plainly polls, and nothing has fired.
	uint64_t total = 0;
	for (int i = 0; i < WINTEST_HOOK_NCOUNTS; i++)
		total += b->counts[i];
	if (!total)
		k = wintest_append (out, cap, k,
				    " (no call yet: an API resolved once through GetProcAddress "
				    "slips past an IAT patch)");
	*n = wintest_append (out, cap, k, "\n");
}
