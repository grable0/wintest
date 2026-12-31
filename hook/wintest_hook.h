// wintest's input hook: the ABI shared by wintest and hook/wintest_hook.dll.
//
// wintest synthesises input by posting window messages (see src/input.c), which
// reaches anything that reads its message queue. Two paths sit beside the queue
// and never see a posted message:
//
//   polling — GetAsyncKeyState/GetKeyState read the system's async key-state
//             array, which a message does not touch;
//   raw input — RegisterRawInputDevices + GetRawInputData deliver per-device
//             *deltas*, which is what an FPS in relative mouse mode turns its
//             view with (measured on SDL 2.30.7: WIN_SetRelativeMouseMode
//             registers usagePage 1 / usage 2 for the mouse).
//
// Raw input has a second half that is not an API at all: an app that pulls it
// from its own thread (SDL's raw-input thread is the case that matters) blocks
// in MsgWaitForMultipleObjects waiting for the queue's QS_RAWINPUT flag, and
// nothing wintest posts sets that flag (measured 2026-12-29: PostMessage of
// WM_INPUT leaves GetQueueStatus' QS_RAWINPUT clear). So GetQueueStatus and
// MsgWaitForMultipleObjects are patched too, and answered out of hand while
// synthetic input is pending — see wake_budget.
//
// And a third: SDL reads a raw report only for the window it believes has
// keyboard focus, which it sets only when GetForegroundWindow() is its window —
// and on a private desktop there is no foreground window at all (measured
// 2026-12-29: NULL from the app's own thread, not only from wintest's). So
// GetForegroundWindow is patched to answer with the calling thread's own active
// window when the desktop has none.
//
// That third patch has a consequence that has to be handled, because focus is
// what an app acts on. An app that believes it has focus in relative mouse mode
// takes control of the cursor: SDL clips it (ClipCursor) and warps it
// (SetCursorPos), and the clip rectangle is *session* state, not desktop state —
// measured 2026-12-29: a process on the user's own desktop, which never calls
// ClipCursor itself, read a 1x1 rectangle at the cursor's position while an app
// on the agent desktop was in relative mode. The user's real mouse was theirs no
// longer. And the host's state is not worth giving even read-only: there is no
// per-desktop cursor in Windows, GetCursorPos from inside an app here answers
// 0,0 (the call requires "the input desktop must be the current desktop"), and a
// session clip is not the app's to see. So the cursor's six calls are answered
// from a *virtual cursor* the hook keeps — position, clip and ShowCursor's
// counter — and never passed on: wintest publishes the position of every pointer
// primitive through the block (see wintest_hook_set_cursor in src/hook.c), the
// app's own SetCursorPos/ClipCursor move that cursor between feeds, and nothing
// any of them does can reach the machine the user is sitting at.
//
// The keyboard gets the same treatment for its state: GetAsyncKeyState/GetKeyState/
// GetKeyboardState/SetKeyboardState answer only what the agent typed, with the
// documented bit meanings per API (bit 15 down in both; bit 0 "changed since the
// last call" for GetAsyncKeyState, consumed on the read so an edge fires once;
// GetKeyState's toggle bit stays 0 — a virtual keyboard's CapsLock is off). The
// host's physical keystrokes stay on the host. What cannot be virtualised is the
// keyboard *layout*: TranslateMessage converts VK to a character inside user32,
// not through an import slot, so an app's own character generation keeps using
// the machine's layout (send_message with WM_CHAR is the escape hatch).
//
// So wintest injects this DLL into the apps it launches, patches the user32
// imports above in every loaded module, and feeds synthetic state through one
// shared-memory block. The stubs fall through to the real API whenever there is
// nothing synthetic pending, so an idle hook is invisible.
//
// ONE definition, both sides include it: the DLL and src/hook.c agree on the
// layout through this header and nowhere else. Both are 64-bit.

#pragma once

#include <stddef.h>
#include <stdint.h>

// The mapping's name is "Local\wintest_hook_<pid>": the DLL opens the block
// named after its *own* pid, which is why wintest can create it while the
// child is still suspended and there is no race.
#ifndef WINTEST_HOOK_NAME_FMT
	#define WINTEST_HOOK_NAME_FMT	L"Local\\wintest_hook_%lu"
#endif

#ifndef WINTEST_HOOK_MAGIC
	#define WINTEST_HOOK_MAGIC	0x4b484957		// 'W' 'I' 'H' 'K'
#endif

// Bumped on any change a reader must know about; the DLL refuses a block whose
// abi it does not speak rather than misreading it.
//
//NOTE: 6 stubs Shell_NotifyIcon — the first non-user32 API the patcher takes — so
//NOTE a hooked app's tray icon never reaches the user's taskbar: the notification
//NOTE area is session state on the interactive desktop, and the real API is never
//NOTE called, so the icon goes nowhere. The counter set grew with it, hence the
//NOTE bump. 5 virtualized the rest of the app's environment: a profiled virtual
//NOTE screen (the metrics and enumeration stubs answer from it when one is set),
//NOTE per-app global hotkeys (RegisterHotKey never goes session-wide), and a
//NOTE per-app virtual clipboard (the clipboard stubs never fall through — the
//NOTE user's clipboard is never the app's to see); display *changes* are refused
//NOTE outright, so an agent app can never touch the user's resolution. 4
//NOTE virtualised the cursor (the virtual position, clip and ShowCursor counter
//NOTE live in the block now) and grew the keyboard-state APIs (GetKeyboardState,
//NOTE SetKeyboardState); 3 added the cursor calls (ClipCursor, SetCursorPos,
//NOTE ShowCursor), which are answered rather than passed on; 2 grew the counter set
//NOTE (the queue-status and wait APIs, and GetForegroundWindow) and added the wake
//NOTE budget; 1 was the first layout, with the four input APIs.
#ifndef WINTEST_HOOK_ABI
	#define WINTEST_HOOK_ABI	6
#endif

// Which of the hooked APIs a counter belongs to.
enum {
	WINTEST_HOOK_ASYNC = 0,		// GetAsyncKeyState
	WINTEST_HOOK_KEYSTATE,		// GetKeyState
	WINTEST_HOOK_RAWDATA,		// GetRawInputData
	WINTEST_HOOK_REGDEV,		// RegisterRawInputDevices
	WINTEST_HOOK_RAWBUF,		// GetRawInputBuffer
	WINTEST_HOOK_QUEUESTATUS,	// GetQueueStatus
	WINTEST_HOOK_MSGWAIT,		// MsgWaitForMultipleObjects
	WINTEST_HOOK_MSGWAITEMS,	// MsgWaitForMultipleObjectsEx
	WINTEST_HOOK_FOREGROUND,	// GetForegroundWindow
	WINTEST_HOOK_CLIPCURSOR,	// ClipCursor
	WINTEST_HOOK_SETCURSORPOS,	// SetCursorPos
	WINTEST_HOOK_SHOWCURSOR,	// ShowCursor
	WINTEST_HOOK_GETCURSORPOS,	// GetCursorPos
	WINTEST_HOOK_GETCLIPCURSOR,	// GetClipCursor
	WINTEST_HOOK_GETKBSTATE,	// GetKeyboardState
	WINTEST_HOOK_SETKBSTATE,	// SetKeyboardState
	WINTEST_HOOK_SYSMETRICS,	// GetSystemMetrics (filtered: the screen set only)
	WINTEST_HOOK_SPI,		// SystemParametersInfoA/W (filtered: work area only)
	WINTEST_HOOK_ENUMMON,		// EnumDisplayMonitors
	WINTEST_HOOK_MONINFO,		// GetMonitorInfoA/W
	WINTEST_HOOK_QDC,		// QueryDisplayConfig
	WINTEST_HOOK_CHANGEDISP,	// ChangeDisplaySettings A/W/ExA/ExW (refused)
	WINTEST_HOOK_SETDC,		// SetDisplayConfig (refused)
	WINTEST_HOOK_REGHOTKEY,		// RegisterHotKey (per-app, never session-wide)
	WINTEST_HOOK_UNREGHOTKEY,	// UnregisterHotKey
	WINTEST_HOOK_CLIPOPEN,		// OpenClipboard
	WINTEST_HOOK_CLIPCLOSE,		// CloseClipboard
	WINTEST_HOOK_CLIPEMPTY,		// EmptyClipboard
	WINTEST_HOOK_CLIPSET,		// SetClipboardData
	WINTEST_HOOK_CLIPGET,		// GetClipboardData
	WINTEST_HOOK_CLIPENUM,		// EnumClipboardFormats
	WINTEST_HOOK_CLIPAVAIL,		// IsClipboardFormatAvailable
	WINTEST_HOOK_CLIPSEQ,		// GetClipboardSequenceNumber
	WINTEST_HOOK_NOTIFYICON,		// Shell_NotifyIcon A/W (shell32; never called)
	WINTEST_HOOK_NCOUNTS
};

// What the app registered for through the hooked RegisterRawInputDevices. The
// bits are the RIM_TYPE_* values (0, 1, 2), so a report can name them.
enum {
	WINTEST_HOOK_REG_MOUSE	= 1 << 0,	// RIM_TYPEMOUSE
	WINTEST_HOOK_REG_KEYBOARD	= 1 << 1,	// RIM_TYPEKEYBOARD
	WINTEST_HOOK_REG_HID	= 1 << 2	// RIM_TYPEHID
};

// The RI_MOUSE_* button flags a stub puts in usButtonFlags. Named here rather
// than included from <winuser.h> so this header stays freestanding (the DLL is
// built without the SDK's UI headers).
enum {
	WINTEST_HOOK_RB_LEFT_DOWN	= 0x0001,
	WINTEST_HOOK_RB_LEFT_UP		= 0x0002,
	WINTEST_HOOK_RB_RIGHT_DOWN	= 0x0004,
	WINTEST_HOOK_RB_RIGHT_UP	= 0x0008,
	WINTEST_HOOK_RB_MIDDLE_DOWN	= 0x0010,
	WINTEST_HOOK_RB_MIDDLE_UP	= 0x0020,
	WINTEST_HOOK_RB_WHEEL		= 0x0400
};

// The wintest side's mask bits for wintest_hook_feed_button, which says the
// same things in wintest's own vocabulary.
enum {
	WINTEST_HOOK_BTN_LEFT		= 1 << 0,
	WINTEST_HOOK_BTN_RIGHT		= 1 << 1,
	WINTEST_HOOK_BTN_MIDDLE		= 1 << 2,
	WINTEST_HOOK_BTN_ALL		= (WINTEST_HOOK_BTN_LEFT | WINTEST_HOOK_BTN_RIGHT
					   | WINTEST_HOOK_BTN_MIDDLE)
};

// How many times a wait that asked for QS_RAWINPUT may be answered out of hand
// since the last feed (see wake_budget). One feed normally costs one wakeup — the
// read consumes the state — so this is only the bound on an app that does not.
#ifndef WINTEST_HOOK_WAKE_BUDGET
	#define WINTEST_HOOK_WAKE_BUDGET	64
#endif

// The virtual clipboard's byte cap: what SetClipboardData copies into the block
// and what GetClipboardData hands back. Clipboard content past this is truncated
// (the truncated length is what the app reads), never silently dropped.
#ifndef WINTEST_HOOK_CLIP_CAP
	#define WINTEST_HOOK_CLIP_CAP	65536
#endif

// How many global hotkeys one app may hold through the hook's table.
#ifndef WINTEST_HOOK_HOTKEY_MAX
	#define WINTEST_HOOK_HOTKEY_MAX	16
#endif

// One block of shared state. A writer takes it by making `seq` odd, writing,
// then making it even again (a seqlock); a reader retries while `seq` is odd or
// changed under it. `counts` are written with plain increments — a report that
// is off by one instruction is not worth a lock.
struct wintest_hook_abi {
	uint32_t magic;			// WINTEST_HOOK_MAGIC
	uint32_t abi;			// WINTEST_HOOK_ABI
	volatile uint32_t seq;		// odd while a write is in flight
	volatile uint32_t lock;		// writer's spinlock: wintest and the DLL both write
	uint8_t key_state[256];		// per-VK: 0x01 down, 0x80 changed since the last feed
	int32_t dx;			// pending raw mouse delta x, consumed by GetRawInputData
	int32_t dy;
	int32_t wheel;			// pending wheel, in WHEEL_DELTA (120) units
	uint8_t buttons;			// pending RI_MOUSE_* edges, cleared once reported
	uint8_t pad[3];
	//NOTE: bumped once per feed, under the write lock. Raw input is *events*: an
	//NOTE app waits for WM_INPUT and only then asks for a report, so the DLL's
	//NOTE pump posts one WM_INPUT per bump — each batch delivered once, and an
	//NOTE app that ignores it is not spammed with repeats of the same state.
	volatile uint32_t notify;
	//NOTE: the window wintest is driving, as an HWND: every feed knows it, and an
	//NOTE app that registered for raw input before the DLL was injected never says
	//NOTE so through the hook, so this is how the pump knows where to post.
	volatile uintptr_t target;
	//NOTE: how many times a wait that asked for QS_RAWINPUT may be answered out of
	//NOTE hand since the last feed. An app that pulls raw input from its own thread
	//NOTE (SDL's is the case that matters) blocks in MsgWaitForMultipleObjects on
	//NOTE that queue flag, and nothing wintest posts sets it — so the wait is
	//NOTE answered instead. The budget bounds the damage when an app waits and then
	//NOTE never reads: the state is consumed by the read, so one feed normally costs
	//NOTE one wakeup, and the rest of the budget is for an app that reads nothing.
	volatile int32_t wake_budget;
	//NOTE: the virtual cursor: what GetCursorPos answers, in agent-desktop screen
	//NOTE pixels. wintest publishes the position of every pointer primitive here
	//NOTE (the same screen point a posted WM_MOUSEMOVE is derived from, so the two
	//NOTE never disagree); until one lands, the stub seeds it at the client centre
	//NOTE of the window wintest is driving. The app's own SetCursorPos moves it
	//NOTE between feeds and wintest re-anchors on every primitive — one coherent
	//NOTE cursor, and the machine the user is sitting at never enters it. Plain
	//NOTE int32_t fields, not a POINT/RECT, so this header stays freestanding of
	//NOTE <windef.h>.
	volatile int32_t vx;
	volatile int32_t vy;
	volatile uint32_t has_v;	// 0 until the position is known
	//NOTE: the virtual clip the app set through ClipCursor, as four int32_t
	//NOTE (left, top, right, bottom). SetCursorPos clamps into it and GetClipCursor
	//NOTE reads it back; NULL to ClipCursor clears it. Never the session's.
	volatile uint32_t has_clip;
	volatile int32_t vclip_left;
	volatile int32_t vclip_top;
	volatile int32_t vclip_right;
	volatile int32_t vclip_bottom;
	//NOTE: ShowCursor's counter, the OS's own emulation: it starts at 1 (the
	//NOTE cursor shown), ++ on show and -- on hide, clamped to [-120, 120]. The
	//NOTE session's counter is not this app's business.
	volatile int32_t show_count;
	//NOTE: the virtual screen (ABI 5): the geometry the metrics and enumeration
	//NOTE stubs report when wintest has profiled one (set_screen). vscreen_set 0
	//NOTE is the default and means "the real machine": every stub falls through,
	//NOTE because the app's screen size is not its secret. When set, the primary
	//NOTE monitor is vscreen_w x vscreen_h at 0,0, the virtual screen is the same
	//NOTE rectangle, and there is exactly one monitor. Plain int32_t, as above.
	volatile int32_t vscreen_w;
	volatile int32_t vscreen_h;
	volatile uint32_t vscreen_set;
	//NOTE: the app's global hotkeys (ABI 5), registered through the hook and
	//NOTE never session-wide: an agent app can neither collide with nor steal the
	//NOTE user's. hotkey_fire is index+1 of a chord whose completion wintest has
	//NOTE just fed (the pump posts WM_HOTKEY for it and clears it), 0 = none.
	volatile uint32_t hotkey_n;
	volatile uint32_t hotkey_id[WINTEST_HOOK_HOTKEY_MAX];
	volatile uint32_t hotkey_mods[WINTEST_HOOK_HOTKEY_MAX];
	volatile int32_t hotkey_vk[WINTEST_HOOK_HOTKEY_MAX];
	volatile uintptr_t hotkey_hwnd[WINTEST_HOOK_HOTKEY_MAX];
	volatile uint32_t hotkey_fire;
	//NOTE: the virtual clipboard (ABI 5): this app's own, answered from the block
	//NOTE alone — the stubs never fall through, so the user's clipboard is never
	//NOTE the app's to read or write. One format at a time (the last write wins),
	//NOTE immediate rendering only: SetClipboardData copies the bytes here at once,
	//NOTE so no app is ever asked to render on demand. clip_hg is the DLL's cached
	//NOTE HGLOBAL for the stored bytes (wintest never touches it). Plain integer
	//NOTE fields throughout, as above.
	volatile uint32_t clip_valid;
	volatile uint32_t clip_fmt;
	volatile uint32_t clip_len;
	volatile uint32_t clip_seq;
	volatile uintptr_t clip_hg;
	uint64_t counts[WINTEST_HOOK_NCOUNTS];	// calls per hooked API, for the report
	uint32_t alive;			// the DLL's patches are in
	uint32_t registered;		// what the app registered for (WINTEST_HOOK_REG_*)
	uint32_t modules;			// modules whose imports were patched
	//NOTE: the clipboard bytes, last, as a flexible array: the whole struct is
	//NOTE copied on every stub's snapshot (*snap = *b), and a 64 KiB member there
	//NOTE would put a 64 KiB stack copy in the hottest path in the DLL. The block
	//NOTE is mapped with WINTEST_HOOK_BLOCK_SIZE, header plus cap, and a stub that
	//NOTE needs the bytes reads them from the mapping under the writer's lock.
	uint8_t clip_data[];
};

// The mapped size of the block: the header and the clipboard bytes after it.
// Both sides map and open with this one expression.
#define WINTEST_HOOK_BLOCK_SIZE \
	(sizeof (struct wintest_hook_abi) + WINTEST_HOOK_CLIP_CAP)

//
//	the block's name
//

// Both sides build this name the same way and neither links the other: the DLL
// from its own pid, wintest for the pid it is about to launch. The format lives
// here so the two cannot drift, and the builder is a static in each TU.
#define WINTEST_HOOK_NAME_PREFIX	L"Local\\wintest_hook_"
