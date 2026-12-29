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
// longer. So the three cursor calls an app has no use for here are answered
// without reaching the session: ClipCursor, SetCursorPos and ShowCursor are
// counted and swallowed, never passed on. The agent desktop shows no cursor, the
// app is fed deltas through the raw path, and nothing it asks for the cursor can
// reach the machine the user is sitting at.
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
//NOTE: 3 added the cursor calls (ClipCursor, SetCursorPos, ShowCursor), which are
//NOTE swallowed rather than passed on; 2 grew the counter set (the queue-status and
//NOTE wait APIs, and GetForegroundWindow) and added the wake budget; 1 was the first
//NOTE layout, with the four input APIs.
#ifndef WINTEST_HOOK_ABI
	#define WINTEST_HOOK_ABI	3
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

// One page of shared state. A writer takes it by making `seq` odd, writing,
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
	uint64_t counts[WINTEST_HOOK_NCOUNTS];	// calls per hooked API, for the report
	uint32_t alive;			// the DLL's patches are in
	uint32_t registered;		// what the app registered for (WINTEST_HOOK_REG_*)
	uint32_t modules;			// modules whose imports were patched
};

//
//	the block's name
//

// Both sides build this name the same way and neither links the other: the DLL
// from its own pid, wintest for the pid it is about to launch. The format lives
// here so the two cannot drift, and the builder is a static in each TU.
#define WINTEST_HOOK_NAME_PREFIX	L"Local\\wintest_hook_"
