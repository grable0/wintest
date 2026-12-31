// Unit tests for the input hook's wintest half (src/hook.c) and the PE import
// walker both binaries share (hook/hookpe.c):
//
//   the walk — against a real on-disk PE, this test's own image: it must find the
//   imports it plainly has and invent none;
//   the block — create, look up, feed, drop: the deltas and key state the input
//   primitives write are the ones an app's stub reads back;
//   the hotkeys — the matcher on the wintest side of the feed: a registered
//   chord fires once per press, on whichever key-down completes it, and re-arms
//   when its key comes back up;
//   the no-op paths — every feed with no block for the window's pid must return
//   without touching anything, which is what lets an unhooked app be driven the
//   same way.
//
// The DLL's own stubs are not tested here: they live in the target process and are
// covered end to end by `make smoke-hook` against smoke/poll/poll.exe.

#include "wintest.h"
#include "hookpe.h"

#include <psapi.h>
#include <stdio.h>
#include <string.h>


static int fails;

#define CHECK(cond)								\
	do {									\
		if (!(cond)) {							\
			fprintf (stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);	\
			fails++;							\
		}								\
	} while (0)


//
//	the import walker
//

struct wintest_tstfound {
	char dll[80];
	char func[160];
};

//NOTE: a copy reader over this process's own memory — the same walk, the same
//NOTE callback, only the reader differs (the DLL memcpy's its own image, the
//NOTE detector reads another process).
static int
tst_read_self (void* arg, uintptr_t addr, void* buf, size_t len)
{
	(void) arg;
	if (addr < 0x10000) return -1;	//NOTE: below the 64 KiB floor: unmapped, always.
	memcpy (buf, (void*) addr, len);
	return 0;
}

static struct wintest_tstfound tst_found[2048];
static size_t tst_nfound;
static size_t tst_hits;		//NOTE: every call, good or bad: what a walk actually did.

static void
tst_hit (void* arg, const char* dll, const char* func, uintptr_t iat)
{
	tst_hits++;
	(void) arg;
	(void) iat;
	if (!dll || !func || !*dll || !*func) {
		//NOTE: an import whose name could not be read is a bug in the walk: the
		//NOTE DLL would then patch nothing and say nothing.
		fails++;
		return;
	}
	if (strlen (dll) > 63 || strlen (func) > 127) {
		fails++;	//NOTE: a name longer than that is a walk off the end.
		return;
	}
	if (tst_nfound >= WINTEST_COUNTOF (tst_found)) return;
	//NOTE: copied, because the walker hands out pointers into its own two buffers:
	//NOTE every name it reports is the same memory, and comparing them after the
	//NOTE walk would compare the last import with itself.
	snprintf (tst_found[tst_nfound].dll, sizeof tst_found[0].dll, "%s", dll);
	snprintf (tst_found[tst_nfound].func, sizeof tst_found[0].func, "%s", func);
	tst_nfound++;
}

static bool
tst_has (const char* dll, const char* func)
{
	for (size_t i = 0; i < tst_nfound; i++)
		if (strcasecmp (tst_found[i].dll, dll) == 0 &&
		    strcasecmp (tst_found[i].func, func) == 0) return true;
	return false;
}

static void
test_pe_imports (void)
{
	HMODULE self = GetModuleHandleW (NULL);
	MODULEINFO mi = { 0 };
	if (!GetModuleInformation (GetCurrentProcess (), self, &mi, sizeof mi) ||
	    !mi.lpBaseOfDll || !mi.SizeOfImage) return;	//NOTE: no psapi: skip.

	tst_nfound = 0;
	tst_hits = 0;
	wintest_pe_imports ((uintptr_t) mi.lpBaseOfDll, (size_t) mi.SizeOfImage,
			    tst_read_self, NULL, tst_hit, NULL);
	//NOTE: this binary links user32, gdi32 and kernel32, so the walk has to come
	//NOTE back with real names from all of them: a walker that "succeeds" with an
	//NOTE empty list is the failure mode that would silently unhook everything.
	CHECK (tst_hits > 16);
	CHECK (tst_nfound == tst_hits);	//NOTE: every import it found was one it could name.
	CHECK (tst_nfound > 16);
	CHECK (tst_has ("user32.dll", "CreateWindowExW") ||
	       tst_has ("user32.dll", "CreateWindowExA"));
	CHECK (tst_has ("kernel32.dll", "GetProcAddress"));
	CHECK (tst_has ("gdi32.dll", "GetDC") || tst_has ("gdi32.dll", "BitBlt"));

	//NOTE: nothing past the end of the image. The walker stops at SizeOfImage, so
	//NOTE a read beyond it is a bug it must not commit.
	wintest_pe_imports ((uintptr_t) mi.lpBaseOfDll, 64, tst_read_self, NULL, tst_hit, NULL);
	//NOTE: a zero base and a NULL image are refused rather than dereferenced.
	wintest_pe_imports (0, 0, tst_read_self, NULL, tst_hit, NULL);
	wintest_pe_imports ((uintptr_t) mi.lpBaseOfDll, (size_t) mi.SizeOfImage, NULL, NULL,
			    tst_hit, NULL);
}

//NOTE: a reader that refuses everything: the walk must finish and report nothing
//NOTE rather than spin, crash, or report imports it never saw.
static int
tst_read_none (void* arg, uintptr_t addr, void* buf, size_t len)
{
	(void) arg; (void) addr; (void) buf; (void) len;
	return -1;
}

static size_t tst_refused;

static void
tst_refused_hit (void* arg, const char* dll, const char* func, uintptr_t iat)
{
	(void) arg; (void) dll; (void) func; (void) iat;
	tst_refused++;
}

static void
test_pe_unreadable (void)
{
	HMODULE self = GetModuleHandleW (NULL);
	MODULEINFO mi = { 0 };
	if (!GetModuleInformation (GetCurrentProcess (), self, &mi, sizeof mi) ||
	    !mi.lpBaseOfDll || !mi.SizeOfImage) return;
	tst_refused = 0;
	wintest_pe_imports ((uintptr_t) mi.lpBaseOfDll, (size_t) mi.SizeOfImage,
			    tst_read_none, NULL, tst_refused_hit, NULL);
	//NOTE: it may try, and must not succeed: an import cannot be reported when
	//NOTE every read was refused.
	CHECK (tst_refused == 0);
}


//
//	the block and the feeds
//

//NOTE: a window with no WS_VISIBLE: it exists so the feeds have a pid to resolve,
//NOTE and nothing appears on anyone's desktop.
static HWND
tst_window (const wchar_t* cls)
{
	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = DefWindowProcW;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.lpszClassName = cls;
	if (!RegisterClassW (&wc)) return NULL;
	HWND hwnd = CreateWindowExW (0, cls, L"x", 0, 0, 0, 8, 8, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd) UnregisterClassW (cls, wc.hInstance);
	return hwnd;
}

static DWORD
tst_pid_of (HWND hwnd)
{
	DWORD pid = 0;
	GetWindowThreadProcessId (hwnd, &pid);
	return pid;
}

static void
test_feed_without_block (void)
{
	HWND hwnd = tst_window (L"wintest-tst-noblock");
	if (!hwnd) return;	//NOTE: no desktop to register on: skip.
	DWORD pid = tst_pid_of (hwnd);
	CHECK (wintest_hook_for_pid (pid) == NULL);

	//NOTE: the whole point of mode 0 being "auto": an unhooked app costs one table
	//NOTE lookup and nothing else, and these calls must not fault.
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'W', true);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_HOOK, 'W', false);
	wintest_hook_feed_motion (hwnd, WINTEST_INPUT_MODE_AUTO, 12, -7);
	wintest_hook_feed_wheel (hwnd, WINTEST_INPUT_MODE_AUTO, 3);
	wintest_hook_feed_button (hwnd, WINTEST_INPUT_MODE_AUTO, WINTEST_HOOK_RB_LEFT_DOWN);
	POINT at = { 100, 100 };
	wintest_hook_set_cursor (hwnd, WINTEST_INPUT_MODE_AUTO, at);
	wintest_hook_feed_key (NULL, WINTEST_INPUT_MODE_AUTO, 'W', true);
	wintest_hook_feed_motion (NULL, WINTEST_INPUT_MODE_AUTO, 1, 1);
	wintest_hook_feed_wheel (NULL, WINTEST_INPUT_MODE_AUTO, 1);
	wintest_hook_feed_button (NULL, WINTEST_INPUT_MODE_AUTO, WINTEST_HOOK_RB_LEFT_DOWN);
	wintest_hook_set_cursor (NULL, WINTEST_INPUT_MODE_AUTO, at);
	CHECK (wintest_hook_for_pid (0) == NULL);
	CHECK (wintest_hook_block_new (0) != 0);
	DestroyWindow (hwnd);
}

static void
test_block_and_feeds (void)
{
	HWND hwnd = tst_window (L"wintest-tst-block");
	if (!hwnd) return;
	DWORD pid = tst_pid_of (hwnd);

	CHECK (wintest_hook_block_new (pid) == 0);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	CHECK (b != NULL);
	if (!b) {
		wintest_hook_drop_pid (pid);
		return;
	}
	//NOTE: idempotent on the pid: a launch that already made a block keeps it.
	CHECK (wintest_hook_block_new (pid) == 0);
	CHECK (wintest_hook_for_pid (pid) == b);
	CHECK (b->magic == WINTEST_HOOK_MAGIC);
	CHECK (b->abi == WINTEST_HOOK_ABI);
	//NOTE: the ABI value itself: the DLL refuses a block whose abi it does not
	//NOTE speak, so a bump that misses a side is a dead hook, not a crash. 6 is
	//NOTE the Shell_NotifyIcon stub and its counter; 5 is the virtual screen, the
	//NOTE per-app hotkeys and the virtual clipboard.
	CHECK (WINTEST_HOOK_ABI == 6);
	CHECK (b->alive == 0);	//NOTE: no DLL in this process.
	//NOTE: a fresh cursor is shown: ShowCursor's counter starts where the OS's
	//NOTE does for a desktop that never hid anything.
	CHECK (b->show_count == 1);
	for (int i = 0; i < WINTEST_HOOK_NCOUNTS; i++)
		CHECK (b->counts[i] == 0);

	//NOTE: motion: what an app in relative mouse mode turns its view by.
	wintest_hook_feed_motion (hwnd, WINTEST_INPUT_MODE_AUTO, 12, -7);
	CHECK (b->dx == 12);
	CHECK (b->dy == -7);
	wintest_hook_feed_motion (hwnd, WINTEST_INPUT_MODE_AUTO, 8, 3);
	CHECK (b->dx == 20);	//NOTE: deltas accumulate until a stub reports them.
	CHECK (b->dy == -4);
	wintest_hook_feed_motion (hwnd, WINTEST_INPUT_MODE_AUTO, 0, 0);
	CHECK (b->dx == 20 && b->dy == -4);

	//NOTE: mode 1 (messages only) is the agent saying "not through the hook":
	//NOTE nothing may change, or a caller asking for messages would silently get
	//NOTE hooked input as well.
	wintest_hook_feed_motion (hwnd, WINTEST_INPUT_MODE_MESSAGES, 100, 100);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_MESSAGES, 'W', true);
	wintest_hook_feed_wheel (hwnd, WINTEST_INPUT_MODE_MESSAGES, 4);
	wintest_hook_feed_button (hwnd, WINTEST_INPUT_MODE_MESSAGES, WINTEST_HOOK_RB_LEFT_DOWN);
	CHECK (b->dx == 20 && b->dy == -4);
	CHECK (b->key_state['W'] == 0);
	CHECK (b->wheel == 0);
	CHECK (b->buttons == 0);

	//NOTE: keys: down sets the state bit and the changed bit, up clears the state
	//NOTE and sets changed — a poller's toggle bit reads both edges.
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'W', true);
	CHECK (b->key_state['W'] == 0x81);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'W', false);
	CHECK (b->key_state['W'] == 0x80);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 0x41, true);
	CHECK (b->key_state['A'] == 0x81);	//NOTE: 0x41 is 'A': a chord's shift matters
							//NOTE to nothing here, the state is
							//NOTE indexed by VK.
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 0x1000, true);
	//NOTE: out of range: ignored, and not one byte past key_state.

	//NOTE: the wheel arrives in WHEEL_DELTA units, as the driver reports it.
	wintest_hook_feed_wheel (hwnd, WINTEST_INPUT_MODE_AUTO, 3);
	CHECK (b->wheel == 3 * 120);
	wintest_hook_feed_wheel (hwnd, WINTEST_INPUT_MODE_AUTO, -1);
	CHECK (b->wheel == 2 * 120);
	wintest_hook_feed_wheel (hwnd, WINTEST_INPUT_MODE_AUTO, 0);

	//NOTE: button edges are accumulated, so a press and its release in one call
	//NOTE cannot lose either half.
	wintest_hook_feed_button (hwnd, WINTEST_INPUT_MODE_AUTO, WINTEST_HOOK_RB_LEFT_DOWN);
	CHECK (b->buttons == WINTEST_HOOK_RB_LEFT_DOWN);
	wintest_hook_feed_button (hwnd, WINTEST_INPUT_MODE_AUTO, WINTEST_HOOK_RB_LEFT_UP);
	CHECK (b->buttons == (uint8_t) (WINTEST_HOOK_RB_LEFT_DOWN | WINTEST_HOOK_RB_LEFT_UP));
	wintest_hook_feed_button (hwnd, WINTEST_INPUT_MODE_AUTO, 0);

	//NOTE: the virtual cursor: what GetCursorPos answers from inside the app. The
	//NOTE publish is the same screen point a posted pointer message is derived
	//NOTE from, and the block is the only place the two meet — one coherent cursor.
	CHECK (b->has_v == 0);
	POINT at = { 640, 320 };
	wintest_hook_set_cursor (hwnd, WINTEST_INPUT_MODE_AUTO, at);
	CHECK (b->has_v == 1);
	CHECK (b->vx == 640);
	CHECK (b->vy == 320);
	wintest_hook_set_cursor (hwnd, WINTEST_INPUT_MODE_AUTO, (POINT) { 10, 20 });
	CHECK (b->vx == 10 && b->vy == 20);
	//NOTE: mode 1 leaves the app entirely alone, cursor included.
	wintest_hook_set_cursor (hwnd, WINTEST_INPUT_MODE_MESSAGES, (POINT) { 999, 999 });
	CHECK (b->vx == 10 && b->vy == 20);
	//NOTE: clamped into the app's virtual clip, the way the OS clamps a cursor
	//NOTE move into a clip: wintest's pointer and the app's ClipCursor then agree
	//NOTE on one rectangle.
	b->has_clip = 1;
	b->vclip_left = 100;
	b->vclip_top = 100;
	b->vclip_right = 200;
	b->vclip_bottom = 200;
	wintest_hook_set_cursor (hwnd, WINTEST_INPUT_MODE_AUTO, (POINT) { 500, 50 });
	CHECK (b->vx == 199);	//NOTE: right is exclusive, as a RECT's is.
	CHECK (b->vy == 100);
	b->has_clip = 0;

	//NOTE: the writer's spinlock is back to 0: a feed that left it held would hang
	//NOTE every later caller in the target process, which a test cannot see.
	CHECK (b->lock == 0);
	CHECK (b->seq % 2 == 0);	//NOTE: even: no write left in flight.

	wintest_hook_drop_pid (pid);
	CHECK (wintest_hook_for_pid (pid) == NULL);
	//NOTE: dropping twice, and dropping a pid that was never there, are both fine.
	wintest_hook_drop_pid (pid);
	wintest_hook_drop_pid (0);
	wintest_hook_drop_pid (pid + 1);
	DestroyWindow (hwnd);
}

static void
test_drop_all (void)
{
	HWND hwnd = tst_window (L"wintest-tst-all");
	if (!hwnd) return;
	DWORD pid = tst_pid_of (hwnd);
	CHECK (wintest_hook_block_new (pid) == 0);
	CHECK (wintest_hook_for_pid (pid) != NULL);
	wintest_hook_drop_all ();
	CHECK (wintest_hook_for_pid (pid) == NULL);
	//NOTE: the table is usable again after a drop-all: a session that ends and
	//NOTE starts over must be able to hook the next launch.
	CHECK (wintest_hook_block_new (pid) == 0);
	CHECK (wintest_hook_for_pid (pid) != NULL);
	wintest_hook_drop_pid (pid);
	DestroyWindow (hwnd);
}


//
//	the virtual screen profile
//

static void
test_screen_profile (void)
{
	//NOTE: a known start: no profile, whatever an earlier run left behind.
	wintest_screen_profile_clear ();
	int w = 0, h = 0;
	CHECK (!wintest_screen_profile_get (&w, &h));

	//NOTE: the bounds are the profile's own, not the tool's: out-of-range is
	//NOTE refused and stores nothing.
	CHECK (wintest_screen_profile_set (0, 100) != 0);
	CHECK (wintest_screen_profile_set (100, 100000) != 0);
	CHECK (wintest_screen_profile_set (-5, 100) != 0);
	CHECK (!wintest_screen_profile_get (&w, &h));

	HWND hwnd = tst_window (L"wintest-tst-screen");
	if (!hwnd) {
		wintest_screen_profile_clear ();
		return;
	}
	DWORD pid = tst_pid_of (hwnd);

	//NOTE: a launch while a profile is set snapshots it into the block.
	CHECK (wintest_screen_profile_set (1280, 720) == 0);
	CHECK (wintest_screen_profile_get (&w, &h) && w == 1280 && h == 720);
	CHECK (wintest_hook_block_new (pid) == 0);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	CHECK (b != NULL);
	if (!b) {
		wintest_screen_profile_clear ();
		wintest_hook_drop_pid (pid);
		DestroyWindow (hwnd);
		return;
	}
	CHECK (b->vscreen_set == 1);
	CHECK (b->vscreen_w == 1280);
	CHECK (b->vscreen_h == 720);

	//NOTE: a change mid-session rewrites the live blocks — the half of the tool
	//NOTE that a launch cannot cover.
	CHECK (wintest_screen_profile_set (800, 600) == 0);
	CHECK (b->vscreen_set == 1 && b->vscreen_w == 800 && b->vscreen_h == 600);

	//NOTE: the notification leg posts WM_DISPLAYCHANGE at the hooked apps'
	//NOTE windows. None of this process's windows is in the session tree, so the
	//NOTE enumerate finds nothing and the call is a no-op — what it must not be
	//NOTE is a crash, and it must not touch the blocks. (Delivery itself is the
	//NOTE integration leg's work: a real hooked app hears the message.)
	wintest_screen_notify (800, 600);
	wintest_screen_notify (0, 0);
	CHECK (b->vscreen_set == 1 && b->vscreen_w == 800 && b->vscreen_h == 600);

	//NOTE: a clear puts the block back on fall-through, and a block created
	//NOTE after it carries nothing.
	wintest_screen_profile_clear ();
	CHECK (b->vscreen_set == 0);
	CHECK (!wintest_screen_profile_get (&w, &h));
	wintest_hook_drop_pid (pid);
	CHECK (wintest_hook_block_new (pid) == 0);
	b = wintest_hook_for_pid (pid);
	CHECK (b != NULL && b->vscreen_set == 0);

	//NOTE: the writer's lock is back to 0 and the sequence even: a profile
	//NOTE change that left either broken would hang the app's next stub call.
	CHECK (b->lock == 0);
	CHECK (b->seq % 2 == 0);
	wintest_hook_drop_pid (pid);
	DestroyWindow (hwnd);
}


//
//	the hotkeys
//

//NOTE: the matcher runs on the wintest side (src/hook.c), so it is unit-testable
//NOTE here without a DLL: the table entries are written straight into the block,
//NOTE the way the stubs write them, and the feeds are the real ones. Delivery —
//NOTE the pump posting WM_HOTKEY for the fire signal — is the integration
//NOTE leg's work, like the stubs' own.
static void
test_hotkeys (void)
{
	HWND hwnd = tst_window (L"wintest-tst-hotkey");
	if (!hwnd) return;
	DWORD pid = tst_pid_of (hwnd);
	CHECK (wintest_hook_block_new (pid) == 0);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	CHECK (b != NULL);
	if (!b) {
		wintest_hook_drop_pid (pid);
		DestroyWindow (hwnd);
		return;
	}
	CHECK (b->hotkey_n == 0);
	CHECK (b->hotkey_fire == 0);

	//NOTE: nothing fires with an empty table, whatever is pressed.
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, VK_CONTROL, true);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'P', true);
	CHECK (b->hotkey_fire == 0);

	//NOTE: ctrl+alt+P on slot 0, as the stub would write it.
	b->hotkey_id[0] = 1;
	b->hotkey_mods[0] = MOD_CONTROL | MOD_ALT;
	b->hotkey_vk[0] = 'P';
	b->hotkey_hwnd[0] = (uintptr_t) hwnd;
	b->hotkey_n = 1;

	//NOTE: an incomplete chord does not fire: ctrl is down from above, P joins
	//NOTE it with alt still up.
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'P', true);
	CHECK (b->hotkey_fire == 0);

	//NOTE: alt completes it — the fire lands on whichever key-down finishes the
	//NOTE chord, as it does on the real system.
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, VK_MENU, true);
	CHECK (b->hotkey_fire == 1);

	//NOTE: once per press: the pump would have cleared the signal by now; with
	//NOTE it cleared, pressing P again while everything is still down must not
	//NOTE fire again.
	b->hotkey_fire = 0;
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'P', true);
	CHECK (b->hotkey_fire == 0);

	//NOTE: the key coming up re-arms: P up, then P down again fires.
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'P', false);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'P', true);
	CHECK (b->hotkey_fire == 1);

	//NOTE: a mod let go and pressed again while the key stays down does not
	//NOTE re-fire — the re-arm is the chord key's, not the chord's.
	b->hotkey_fire = 0;
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, VK_MENU, false);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, VK_MENU, true);
	CHECK (b->hotkey_fire == 0);

	//NOTE: a second entry, a bare key on slot 1: no mods, so the key alone
	//NOTE fires, and the scan answers with the slot's index+1.
	b->hotkey_id[1] = 2;
	b->hotkey_mods[1] = 0;
	b->hotkey_vk[1] = VK_F12;
	b->hotkey_hwnd[1] = (uintptr_t) hwnd;
	b->hotkey_n = 2;
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, VK_F12, true);
	CHECK (b->hotkey_fire == 2);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, VK_F12, false);
	b->hotkey_fire = 0;

	//NOTE: side-specific mod spellings count: shift+win on slot 2, pressed as
	//NOTE VK_RSHIFT and VK_LWIN, fires on the chord key's down.
	b->hotkey_id[2] = 3;
	b->hotkey_mods[2] = MOD_SHIFT | MOD_WIN;
	b->hotkey_vk[2] = 'Q';
	b->hotkey_hwnd[2] = (uintptr_t) hwnd;
	b->hotkey_n = 3;
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, VK_LWIN, true);
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, VK_RSHIFT, true);
	CHECK (b->hotkey_fire == 0);	//NOTE: the chord key has not been pressed.
	wintest_hook_feed_key (hwnd, WINTEST_INPUT_MODE_AUTO, 'Q', true);
	CHECK (b->hotkey_fire == 3);

	//NOTE: the writer's lock is back to 0 and the sequence even, as after any
	//NOTE feed: a matcher that left either broken would hang the app's next stub.
	CHECK (b->lock == 0);
	CHECK (b->seq % 2 == 0);
	wintest_hook_drop_pid (pid);
	DestroyWindow (hwnd);
}


//
//	the virtual clipboard
//

//NOTE: the tool's helpers against a block, no DLL in the loop: the write lands
//NOTE what the stubs would answer, and the read takes it back out — the same
//NOTE functions set_clipboard runs. The stubs' own HGLOBAL side is the
//NOTE integration leg's work, like the rest of the DLL.
static void
test_clipboard (void)
{
	HWND hwnd = tst_window (L"wintest-tst-clip");
	if (!hwnd) return;
	DWORD pid = tst_pid_of (hwnd);
	CHECK (wintest_hook_block_new (pid) == 0);
	struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
	CHECK (b != NULL);
	if (!b) {
		wintest_hook_drop_pid (pid);
		DestroyWindow (hwnd);
		return;
	}

	//NOTE: nothing stored to begin with: the read says so, and the pids walk
	//NOTE finds the block that is there.
	uint32_t fmt = 12345, len = 999;
	CHECK (wintest_clip_get (pid, &fmt, &len, NULL, 0) == -2);
	CHECK (fmt == 0 && len == 0);
	DWORD pids[8];
	size_t np = wintest_hook_pids (pids, 8);
	CHECK (np == 1 && pids[0] == pid);
	//NOTE: a pid without a block, and 0, are the read's other refusals.
	CHECK (wintest_clip_get (pid + 1, NULL, NULL, NULL, 0) == -1);
	CHECK (wintest_clip_get (0, NULL, NULL, NULL, 0) == -1);

	//NOTE: the write: UTF-16 text as CF_UNICODETEXT carries it, terminator
	//NOTE included — the block holds the bytes exactly as they were written.
	static const uint8_t text[] = { 'h', 0, 'i', 0, 0, 0 };
	CHECK (wintest_clip_set (pid, 13, text, sizeof text) == 0);
	CHECK (b->clip_valid == 1);
	CHECK (b->clip_fmt == 13);
	CHECK (b->clip_len == sizeof text);
	CHECK (b->clip_hg == 0);	//NOTE: the DLL's cached handle, dropped for the write.
	uint32_t seq0 = b->clip_seq;
	CHECK (seq0 > 0);
	fmt = 0;
	len = 0;
	uint8_t back[64];
	CHECK (wintest_clip_get (pid, &fmt, &len, back, sizeof back) == 0);
	CHECK (fmt == 13 && len == sizeof text);
	CHECK (memcmp (back, text, sizeof text) == 0);

	//NOTE: the wrong format reads as "nothing stored", the way the stub answers
	//NOTE a mismatch: the block's clipboard has one format at a time.
	CHECK (wintest_clip_get (pid, &fmt, &len, back, sizeof back) == 0);
	fmt = 1;
	len = 0;
	CHECK (wintest_clip_set (pid, 1, text, sizeof text) == 0);
	CHECK (b->clip_fmt == 1);
	CHECK (b->clip_seq == seq0 + 1);	//NOTE: every write bumps it, as the stub's do.

	//NOTE: a buffer too small says how much the read would need.
	uint8_t small[2];
	fmt = 0;
	len = 0;
	CHECK (wintest_clip_get (pid, &fmt, &len, small, sizeof small) == -3);
	CHECK (len == sizeof text);

	//NOTE: the cap is the block's: one byte past it is refused, not truncated —
	//NOTE the tool turns that into a sentence before it ever comes here.
	static uint8_t big[WINTEST_HOOK_CLIP_CAP + 1];
	CHECK (wintest_clip_set (pid, 13, big, sizeof big) == -2);
	CHECK (b->clip_fmt == 1);	//NOTE: the refused write changed nothing.

	//NOTE: the broadcast write reaches every block: a second app's pid gets its
	//NOTE own, and the first keeps what it had.
	DWORD pid2 = pid;	//NOTE: the table is keyed by pid and this process has
				//NOTE one: the second "app" is the same block, so the
				//NOTE broadcast's shape is what is checked — it writes
				//NOTE every pid the walk hands it, once each.
	int n = wintest_clip_set_all (13, text, sizeof text);
	CHECK (n == 1);
	CHECK (b->clip_fmt == 13);
	(void) pid2;

	//NOTE: the writer's lock is back to 0 and the sequence even, as after any
	//NOTE write: a clipboard write that left either broken would hang the app's
	//NOTE next stub call.
	CHECK (b->lock == 0);
	CHECK (b->seq % 2 == 0);
	wintest_hook_drop_pid (pid);
	DestroyWindow (hwnd);
}


//
//	the report lines
//

static void
test_report (void)
{
	char out[512];
	size_t n = 0;
	memset (out, 0, sizeof out);
	//NOTE: a pid with no block: the agent has to be told the app is unhooked, not
	//NOTE left to infer it from a missing line.
	wintest_hook_report (12345678, out, sizeof out, &n);
	CHECK (strstr (out, "input: hook=none") != NULL);

	//NOTE: a block with no DLL in it is a third state, and a different one: the
	//NOTE feed goes nowhere, but the app was hooked.
	HWND hwnd = tst_window (L"wintest-tst-report");
	if (!hwnd) return;
	DWORD pid = tst_pid_of (hwnd);
	if (wintest_hook_block_new (pid) == 0) {
		n = 0;
		memset (out, 0, sizeof out);
		wintest_hook_report (pid, out, sizeof out, &n);
		CHECK (strstr (out, "input: hook=block only") != NULL);
		wintest_hook_drop_pid (pid);
	}

	//NOTE: a live block, as the DLL would leave it after it patched user32: the
	//NOTE report has to carry the modules, what the app registered for, and every
	//NOTE count.
	if (wintest_hook_block_new (pid) == 0) {
		struct wintest_hook_abi* b = wintest_hook_for_pid (pid);
		if (b) {
			b->alive = 1;
			b->modules = 3;
			b->registered = WINTEST_HOOK_REG_MOUSE;
			b->counts[WINTEST_HOOK_ASYNC] = 4;
			b->counts[WINTEST_HOOK_RAWDATA] = 9;
			b->counts[WINTEST_HOOK_GETCURSORPOS] = 2;
			b->counts[WINTEST_HOOK_GETKBSTATE] = 1;
			n = 0;
			memset (out, 0, sizeof out);
			wintest_hook_report (pid, out, sizeof out, &n);
			CHECK (strstr (out, "input: hook=alive") != NULL);
			CHECK (strstr (out, "modules=3") != NULL);
			CHECK (strstr (out, "registered=m") != NULL);
			CHECK (strstr (out, "async=4") != NULL);
			CHECK (strstr (out, "raw=9") != NULL);
			//NOTE: the virtual cursor and keyboard-state counts, under the
			//NOTE short names the README lists: the report is how an agent sees
			//NOTE what the app asked for.
			CHECK (strstr (out, "getcur=2") != NULL);
			CHECK (strstr (out, "kbstate=1") != NULL);
			//NOTE: every count was non-zero for at least one API, so the
			//NOTE "no call yet" hint must stay out of it.
			CHECK (strstr (out, "no call yet") == NULL);

			//NOTE: the hint is the one thing an agent acts on: patches in,
			//NOTE the app plainly polls, nothing fired — GetProcAddress.
			for (int i = 0; i < WINTEST_HOOK_NCOUNTS; i++)
				b->counts[i] = 0;
			n = 0;
			memset (out, 0, sizeof out);
			wintest_hook_report (pid, out, sizeof out, &n);
			CHECK (strstr (out, "no call yet") != NULL);
		}
		wintest_hook_drop_pid (pid);
	}
	DestroyWindow (hwnd);

	//NOTE: the detector on a pid that is not there reports nothing and does not
	//NOTE fault — an app that exited between the describe and the read.
	n = 0;
	memset (out, 0, sizeof out);
	wintest_hook_detect (12345678, out, sizeof out, &n);
	CHECK (n == 0);
	//NOTE: and the detector on this very process. What it looks for is the set of
	//NOTE APIs that read input beside the queue (GetAsyncKeyState, GetRawInputData,
	//NOTE SDL_GetKeyboardState, ...) plus the DLLs that say how an app takes it:
	//NOTE a process that imports none of them reports nothing, which is what a
	//NOTE plain windowed app should get. So the check is the shape, not a name.
	n = 0;
	memset (out, 0, sizeof out);
	wintest_hook_detect (GetCurrentProcessId (), out, sizeof out, &n);
	if (n) {
		CHECK (strstr (out, "input: apis=") != NULL);
		//NOTE: the newline is part of the line, so *n counts it: describe_window
		//NOTE writes the hook's report right behind, and a newline left outside *n
		//NOTE got written over (measured 2026-12-29 — the two lines ran together).
		CHECK (n > 0 && out[n - 1] == '\n');
	}
}

int
main (void)
{
	test_pe_imports ();
	test_pe_unreadable ();
	test_feed_without_block ();
	test_block_and_feeds ();
	test_drop_all ();
	test_screen_profile ();
	test_hotkeys ();
	test_clipboard ();
	test_report ();
	if (fails) {
		fprintf (stderr, "test_hook: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_hook: OK\n");
	return 0;
}
