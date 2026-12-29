# wintest

An MCP server (Windows-only, stdio transport) that lets an agent drive Windows
native applications **away from the user's desktop and input devices**: the
apps run on a private desktop inside the user's window station, the agent
synthesizes input and captures the screen there, and the user's mouse,
keyboard and screen are never touched.

## How it works

- At startup wintest creates (or reopens) a private desktop in `WinSta0` —
  named `wintest-<pid>` unless `--desktop=NAME` overrides it — and keeps a
  dedicated **agent thread** permanently attached to it. Every Win32 operation
  runs on that thread through a single-slot job queue; tool callbacks on the
  server thread post one job and block for the result.
- `launch` starts the app with `STARTUPINFO.lpDesktop` set to that desktop, so
  its windows exist only there — invisible to the user. `path` and `cwd` may
  use `/` or `\`; forward slashes are normalized to backslashes because
  `CreateProcess` rejects them in the module path (arguments are untouched).
  The wait for the first window covers the launched process **and any process it
  spawns**, which is what launchers, bootstrappers and exec shims do: on this box
  `C:\Windows\System32\notepad.exe` is redirected by an IFEO `Debugger` value to
  `notepad_shim.exe`, which forwards to SciTE — the created process is the shim
  and the window belongs to SciTE. The tree is attributed by **job object**, not
  by parent pids: the process is created suspended, put in a job of its own before
  it runs, and resumed. Job membership is inherited by children, so that job holds
  the launch's whole tree however deep, even when an intermediate launcher exits
  within microseconds (its pid is then in no process list, which is exactly where
  walking `th32ParentProcessID` breaks). A launch whose process exits right after
  spawning keeps waiting (the result names the spawned pid); a launch that exits
  with nothing alive behind it is reported as a stub. Each new process is watched
  from then on and logged as `wintest: tracking spawned pid=…`.
  The default desktop name is unique per server process (`wintest-<pid>`):
  two servers must never share one desktop — they would fight over its
  foreground and could destroy each other's windows. `--desktop=NAME` reuses
  that name on purpose (test drivers rely on it); a name already owned by a
  process in another security context (elevated vs normal) cannot be opened
  (`ERROR_ACCESS_DENIED`).
- **The session ends with its last app; the server does not.** The agent thread
  watches the handles of every process of every launched tree while idle, and
  when the last one exits or crashes the session's state is dropped — launch
  jobs, the process tree, the window set, the front-window memory — while the
  desktop stays and the server keeps serving. The next `launch` starts a fresh
  session on that same desktop, so an agent can launch, close the app and launch
  again without anything restarting the server. A launcher that exits after
  spawning does not end the session under the app it started, and one app
  exiting on its own does not tear down its siblings: a multi-app session
  survives a single exit, and the exit is logged with its code. What ends the
  server is stdin EOF, the `shutdown` tool, or a crash. The reverse holds too:
  every launched child is assigned to a job object (nested in the session job)
  with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, so if this server dies (crash,
  kill, EOF) the kernel kills its apps with it — including any that looked
  healthy a moment ago.
- **The window set is the apps', and something is always active.**
  `list_windows` (and the window list `launch` returns) is scoped to the members
  of every launch's job object — the launched process plus everything it spawned,
  at any depth — and to any windows those processes own (message boxes, owned
  dialogs, even windows another process hosts through the owner chain); anything
  else on the agent desktop is disregarded. When more than one window
  is shown they are all returned, unless a tool call names a specific `hwnd`.
  The topmost window in z-order is marked `[front]` — a z-order marker, not
  an activation state; input does not need a window to be `[front]`.
  Activation is real, not simulated: a desktop usually foregrounds a window the
  moment its app shows it (the app receives `WM_ACTIVATE`/`WM_SETFOCUS` on its
  own), and wintest keeps the invariant by tracking the front. The desktop-wide
  foreground cannot be read from the agent thread (`GetForegroundWindow`
  returns NULL), but each app thread's active and focused windows can with
  `GetGUIThreadInfo` on the thread id. When the app shows its first window with
  `SW_SHOWNOACTIVATE`, or opens a new front without foregrounding it, wintest
  attaches to the app thread and forces activation; when only focus is missing
  it shares the input queue and calls `SetFocus` without touching foreground.
  It never calls `SetForegroundWindow` on a window its thread already reports
  active and focused: `SetForegroundWindow` there makes win32k cycle
  `WM_NCACTIVATE` for seconds.
- **Capture** grabs the window's DWM extended frame bounds into a 32-bpp
  top-down DIB via `PrintWindow(PW_RENDERFULLCONTENT)` (falling back to
  `BitBlt` from `GetWindowDC` when the app paints nothing), downscales with a
  box filter when `--scale` < 1, and encodes PNG in memory (libpng). Each
  image goes out as an MCP image content block
  (`{"type":"image","data":"<base64>","mimeType":"image/png"}`) together with
  a text line stating its size, the window's real size and the scale factor.
  The grab forces the *active* non-client paint (`WM_NCACTIVATE(TRUE)`) for its
  duration and puts the inactive one straight back, so a capture shows the
  title bar the way the user's desktop would rather than the grey win32k gives
  a window that can never be this desktop's foreground; the app's own
  activation state is never touched.
- **Input is synthesized by posting window messages** (`WM_CHAR`,
  `WM_KEYDOWN`/`WM_KEYUP`, `WM_MOUSE*`) on the agent desktop. `SendInput`
  cannot be used: win32k only injects into the window station's *input*
  desktop, so synthetic input from a thread on a private desktop is rejected
  with `ERROR_ACCESS_DENIED` (true since Windows 2000, still true on Windows
  11). Making the agent desktop the input desktop (`SwitchDesktop`) would
  hijack the user's screen, which wintest must never do. Consequence: apps that
  read input *beside* the queue need the [hook](#hooking-the-input-apis) below
  to be driven; standard controls (edits, combos, buttons, lists, dialogs) work
  on messages alone. Keyboard messages go to the app's focused child control when
  it reports one; when only the top-level window holds focus (or none does),
  the keys go to the control the agent last clicked or dragged in that window
  — so *click a control, then press keys* works as it does on a visible
  desktop. A drag belongs to the child that took the press for its
  whole path (capture semantics, like `SetCapture`): every move and the
  release land on that child, even when the path crosses other controls or
  leaves the window. The wheel lands on the control under the point the agent
  last touched in that window — the list under the wheel is the thing that
  scrolls — at a point in *that* control's client space, or in the middle of
  the window when nothing was touched yet.
  Every message is checked against the spec by `smoke/msglog`, a probe window
  that logs what it and its children receive; three defects were found and
  fixed that way (2026-12-23): a trailing `WM_CHAR 0x0000` after typed text,
  a remembered point kept in the child's coordinate space and replayed against
  the parent, and a `WM_CHAR` whose scan code was 0.
- **Typed characters go as `WM_CHAR` alone, and that is deliberate.** The
  target translates its own `WM_KEYDOWN`: post the key *and* the character and
  every character arrives twice, because `TranslateMessage` makes a `WM_CHAR`
  of the `WM_KEYDOWN` on top of ours (measured: `type_text` "ab" put "aabb" in
  the edit). So the character stands for the key, with the scan code a real
  translated `WM_CHAR` would carry. What that costs is the key state: an app
  tracking `GetAsyncKeyState` sees no key down while text is typed, which is
  the price of text that survives the target's keyboard layout.
- **`press_keys` is the key-level tool, and it is what a game needs.** Every
  key goes as `WM_KEYDOWN`, a hold, `WM_KEYUP` — never as a bare `WM_CHAR`.
  That split matters: an app that reads the keyboard *state* rather than the
  events (`SDL_GetKeyboardState`, `GetAsyncKeyState`, DirectInput — most
  games) sees nothing of a `WM_CHAR`, because a character carries no key
  state. Measured 2026-12-29 with a raycast game (`C:\Projects\ai\ray3d`):
  `press_keys ["w"]` moved the player not at all, while the same `WM_KEYDOWN`
  posted on its own and left down walked it down the corridor. `press_keys`
  used to post letters as `WM_CHAR` (the `type_text` rule), so a WASD game was
  undrivable; it now posts the key, and a capital letter as the letter under
  `SHIFT` so the target translates a capital. `hold_ms` says how long the keys
  stay down (default 20 ms, at most 10 s): a game polling at 60 Hz needs the
  key down for at least one of its frames, so walking wants 150–400 ms. To
  hold a key until you let go, post `WM_KEYDOWN` with `send_message` and
  `WM_KEYUP` when you do.
- **Mouse look in relative mode goes through the hook.** An FPS locks the cursor
  (`SDL_SetRelativeMouseMode`) and turns the view by the *delta* of each motion.
  wintest posts absolute client coordinates, and SDL reads the delta from raw
  input in relative mode, so `mouse_move` alone does not turn the view: measured
  2026-12-29, `mouse_move` across the window of that same game
  (`C:\Projects\ai\ray3d`) left the view where it was. What turns it is the
  [hook](#hooking-the-input-apis): `mouse_move` also feeds the delta from the
  previous point, the DLL posts it to the app as a raw-input report, and the
  view follows — which is why `launch` injects by default.
- **Text extraction** reads the window title and the child-control texts
  (`EnumChildWindows` + `WM_GETTEXT`), and marks a control whose thread did not
  answer (`text=<no answer in 300 ms>`) rather than showing it as blank — an
  unreadable label is not an empty one. With `texts=1` it ends with a one-level
  UI Automation tree: control type, Name, Value and the patterns `uia_action`
  can drive, which is what `WM_GETTEXT` cannot say about a control.
- **A hung app cannot take the server down.** The agent thread *is* the server:
  every tool call runs on it, so one call that never returns stops every later
  one. Measured 2026-12-23 against a window whose thread stopped pumping
  (`smoke/hangwin`): `PrintWindow` never came back, so a screenshot never came
  back, and `describe_window texts=1` went with it through the UI Automation
  client, which waits the same way. Four bounds now:
  - the **grab** runs on a thread of its own and is abandoned after
    `WINTEST_CAPTURE_DEADLINE_MS` (3 s); `screenshot` and `get_pixel` then say
    the window's thread did not answer, which is a different thing from a
    window that is too large or gone;
  - **UI Automation** is only reached when `WM_NULL` was just answered, so
    `describe_window` leaves its UI Automation tree out and `uia_tree`/
    `uia_action` are refused with an explanation instead of hanging;
  - a **job** that outlives `WINTEST_JOB_DEADLINE_MS` (30 s) — `SetWindowPos`
    and `ShowWindow` can block too — has its agent thread retired and a
    replacement started, so the next call works; the abandoned call is leaked
    along with the thread that still points at it, which Win32 gives no way to
    stop;
  - an **idle app** is closed (see below).
- **Apps the agent forgets are closed.** Each launch tree keeps its own clock:
  the last moment the agent named one of its windows or processes. After
  `WINTEST_IDLE_MS` (5 minutes) of silence wintest posts `WM_CLOSE` to its
  windows — the way a user closes a window, so the app can save and can refuse —
  and terminates it if it is still running `WINTEST_IDLE_GRACE_MS` (3 s) later.
  Naming a window, naming its pid, or starting a recording starts the clock
  again.
- **An app that ends for a reason the agent did not ask for is reported.** A
  crash, an exit of its own, or an idle close goes into a small queue and comes
  out at the top of the next tool call (`note: huewin.exe (pid 15904) ended
  with exit code 0x00000001 — nothing asked it to end`), and on stderr. MCP has
  no server-initiated message a client is obliged to read, so news that waits is
  news the agent never hears. A `close_window` or `kill` that ends cleanly says
  nothing; one that ends badly always does.
- `shutdown` closes every launched app (WM_CLOSE, then terminate survivors),
  destroys the desktop and exits 0. A stdin EOF also ends the server cleanly.

## Coordinate space and scaling

The agent works entirely in **screenshot-pixel space**:

- `--scale=FACTOR` (default `1.0`, must be in `(0, 1]`) downscales captures:
  a 2560x1440 window becomes 1280x720 at `0.5`.
- Input `x`/`y` arrive in that same scaled space; the server multiplies by
  `1/FACTOR` to get real pixels.
- Image point `(0, 0)` is the delivered PNG's top-left corner: input
  coordinates are mapped through the *same* DWM extended-frame rect capture
  uses, so a click at the pixel a control appears at in the image lands on
  that control (the invisible resize border is excluded from both).
- Every geometry report is dual — scaled first, real in parentheses (the
  parenthetical is omitted at scale 1.0), e.g.
  `rect=8,33 246x219 (real 15,65 491x437, scale 0.5)`.
- Every image is accompanied by a text line giving the mapping:
  `frame 1/5: 246x219 image, 19636 bytes (window 491x437 real, scale 0.5)`.
  The first `WxH` are the PNG's own dimensions.
- For long recordings the scale is halved automatically (floor `0.125`) once
  the accumulated payload approaches the 4 MiB cap, so a capture session stays
  deliverable; the affected frame lines say `, auto-halved`.

## Tools

`hwnd` values are JSON numbers, exactly as `list_windows` reports them.
`*` marks required properties.

Every response starts with the news, when there is any: an app that ended for a
reason the agent did not ask for (a crash, an exit of its own, an idle close)
is reported in a leading `note:` line of the next call's answer, and nothing is
queued most of the time.

| Tool | Properties |
| --- | --- |
| `launch` | `path*`, `args[]`, `cwd`, `wait_ms` (default 3000, max 20000; ends early when the process exits with nothing it spawned still alive), `hook` (default 1: inject the input hook; 0 starts the app unhooked — see [Hooking](#hooking-the-input-apis)) |
| `list_windows` | — (the apps' window set: hwnd, pid, exe, title, class, rect; the frontmost is marked `[front]`) |
| `screenshot` | `hwnd*` |
| `capture_start` | `every_ms` (time trigger, 0 = off, min 200), `before` (default 1), `after` (default 1), `max_frames` (default 120, max 500) — at least one trigger |
| `capture_stop` | — (final screenshot + the manifest; the images are *not* sent) |
| `capture_frame` | `index` (1-based frame number from the manifest, `-1` default = last kept frame) |
| `mouse_move` | `hwnd*`, `x*`, `y*` (image point in screenshot-pixel space; the hook also gets the *delta* from the previous point in that window) |
| `mouse_click` | `hwnd*`, `x*`, `y*` (image point), `button` (left/right/middle), `clicks` (1 or 2) |
| `mouse_drag` | `hwnd*`, `x1*`, `y1*`, `x2*`, `y2*` (image points), `button`, `duration_ms` (default 300) |
| `mouse_scroll` | `hwnd*`, `delta*` (wheel notches, positive up; lands on the control under the last point touched in that window. One message carries at most 273 notches and more is clamped, said out loud in the reply) |
| `type_text` | `hwnd*`, `text*` (UTF-8; one `WM_CHAR` per character, with the scan code of the key that made it. 4095 characters at most per call — a longer text is refused, not truncated) |
| `press_keys` | `keys*` (array of key names, pressed in order, released in reverse; a single letter keeps its case, so `"A"` types `A`; `hold_ms` keeps the chord down for that long) |
| `set_window_rect` | `hwnd*`, `x`, `y` (new top-left, screen space, scaled — both or neither), `width`, `height` (scaled pixels — both or neither); at least one pair |
| `window_state` | `hwnd*`, `action*` (`minimize`, `maximize`, `restore` or `front`; front switches the desktop's active window, a z-order reorder may not commit) |
| `close_window` | `hwnd*`, `timeout_ms` (default 3000) |
| `kill` | `pid*` |
| `wait_for_window` | `pid`, `title_contains`, `class` (at least one), `timeout_ms` (default 10000, max 120000) |
| `describe_window` | `hwnd*` (identity, styles, z-index, geometry, state flags, responsiveness, focus chain), `texts` (1: also the title, the child-control texts and a one-level UI Automation tree) |
| `hit_test` | `hwnd*`, `x*`, `y*` (image point; which control a click there would hit) |
| `get_pixel` | `hwnd*`, `x*`, `y*` (image point; R/G/B/#RRGGBB from a real capture) |
| `send_message` | `hwnd*`, `msg*` (decimal), `wparam`, `lparam`, `text` (UTF-8 → UTF-16 lparam buffer), `timeout_ms` (default 2000, max 30000) |
| `uia_tree` | `hwnd*`, `max_depth` (default 6, max 12), `max_elements` (default 256, max 1024), `bounds` (1: each element's screen rect) |
| `uia_action` | `hwnd*`, `pattern*` (invoke/toggle/set_value/select/expand/collapse/focus — anything else is refused by name, before any COM call), `name` (target a descendant by UIA Name), `value` (for set_value) |
| `shutdown` | — |

Key names for `press_keys`: `ctrl`/`control`, `alt`/`menu`, `shift`,
`win`/`meta`/`super`, `enter`/`return`, `esc`/`escape`, `tab`, `space`,
`backspace`/`bs`, `delete`/`del`, `insert`/`ins`, `home`, `end`,
`pgup`/`pageup`, `pgdn`/`pagedown`, `up`, `down`, `left`, `right`, `f1`..`f24`,
or a single letter/digit (sent as `WM_CHAR`, immune to keyboard layout, and
kept as written: `"A"` types `A`, `"a"` types `a`).

Every input tool (`mouse_move`, `mouse_click`, `mouse_drag`, `mouse_scroll`,
`type_text`, `press_keys`) also takes `mode`, which says which of the two input
paths a call uses: `0` or omitted is **auto** — posted messages, plus the hook
feed when this app has one; `1` is **posted messages only**, the hook left out
of it entirely; `2` is **the hook feed only**, with no posted message at all.
`describe_window` says which of the two an app has, and the tool refuses a mode
on an app that has no hook rather than quietly doing nothing.

## Inspecting and driving an app

Beyond screenshots and synthesized input, the server can *read* an app's state
and *act on its controls directly* — for debugging (where is the focus? which
control took my click? what color is that pixel? which pid is which exe?) and
for driving without coordinates:

- **`describe_window`** — one text block per window: identity (hwnd, pid,
  thread, class, title), `GWL_STYLE`/`GWL_EXSTYLE`, owner and parent, z-order
  index (1 = topmost), frame/client geometry (scaled + real), state flags
  (visible, minimized, cloaked via DWM, zoomed), whether the UI thread answers
  (`WM_NULL` with a 500 ms timeout), and the thread's focus chain
  (`GetGUIThreadInfo`: focused and active windows) plus the capture window.
- **`list_windows`** — the apps' window set, every line carrying the owning
  exe's base name (`exe=`): which pid is which exe. A process whose window is
  not up yet has no line.
- **`hit_test`** — an image point through the same mapping a click uses: the
  child control under it (hwnd, class, title, control id, client rect in real
  and image space), the top-level window itself, or — when the point is outside
  the client area — the frame's own `WM_NCHITTEST` code (`HTCAPTION`, `HTCLOSE`,
  a border) with the client point it maps to. The question behind the earlier
  "input went nowhere" bugs: what actually took the click.
- **Frame clicks** — a click outside the client area is not a control click.
  The caption's buttons post what they mean: `HTCLOSE` → `WM_CLOSE`,
  `HTMINBUTTON` → `SC_MINIMIZE`, `HTMAXBUTTON` → `SC_MAXIMIZE`/`SC_RESTORE`,
  and the reply says so. The caption and the borders are *gestures* and are
  left alone: replaying `WM_NCLBUTTONDOWN` puts the app in DefWindowProc's
  modal loop, which follows the cursor — and the agent desktop has no cursor,
  so the loop never ends (measured 2026-12-23: the target thread stopped
  answering and a probe hung until killed). Move and resize through
  `set_window_rect`, show state through `window_state`.
- **`get_pixel`** — the R/G/B and `#RRGGBB` at an image point, read from a
  real `PrintWindow` capture: assert colors (hue probes, themes) without
  decoding a PNG.
- **`uia_tree`** — the UI Automation tree under a window: per element,
  control type, Name, Value and supported patterns, a coordinate-free control
  map that also sees controls `WM_GETTEXT` cannot. The pattern list says what
  `uia_action` can do to each element. With `bounds: 1`, every element also
  gets its live screen rect — a slider thumb, a combo's arrow, a scrollbar
  button become aimable targets for clicks and drags (`hit_test` reports the
  whole control; the rect reports the part).
- **`send_message`** — `SendMessageTimeoutW` (`SMTO_ABORTIFHUNG | SMTO_BLOCK`)
  straight into the app, reporting the app's return value and whether the send
  timed out; `text` makes lparam a UTF-16 buffer of a string (WM_SETTEXT
  style). Queries (BM_GETCHECK, TBM_GETPOS, WM_GETTEXTLENGTH) and commands
  (WM_COMMAND, BM_CLICK) both work this way. Child controls count as targets
  too — `hit_test` reports their hwnds.
- **`uia_action`** — Invoke/Toggle/SelectionItem/ExpandCollapse/Value/
  RangeValue patterns and `SetFocus`, on the window's element or the first
  descendant with a given UIA Name: press buttons, tick boxes, set slider
  values without coordinates. Robust to scaling and layout. When several
  elements share a Name (a label paired with its edit), the first one the
  pattern can act on wins. A `set_value` number is in the control's *announced*
  range: legacy (comctl v5) controls often announce 0..100 whatever their real
  range, and the provider scales onto it — a value outside the announced range
  is refused with E_INVALIDARG rather than clamped.

**Trust notes.** `send_message` and `uia_action` are manipulation tools at the
same trust level as `kill`: a wrong message or action goes straight into the
target and can crash or confuse it. Nothing here touches the user's desktop,
input devices or clipboard — deliberately so: the hook below patches APIs inside
apps wintest launched, and never installs a system-wide hook, and there is no
clipboard access (it is session-global and the user's). Like every mutating tool,
`send_message` and `uia_action` are recorded by a running capture session.

## Hooking the input APIs

wintest drives an app by **posting Win32 messages**, which reaches anything that
reads its message queue. Two paths sit beside it and a posted message cannot
reach them:

- **polling** — `GetAsyncKeyState`/`GetKeyState`, which read the keyboard's state
  out of the input system rather than out of a queue. A game or engine that
  samples the keyboard once per frame never sees a posted `WM_KEYDOWN`.
- **raw input** — `RegisterRawInputDevices` + `GetRawInputData`, which delivers
  `WM_INPUT` carrying **per-device deltas**. This is what a mouse-look control
  reads: `SDL_SetRelativeMouseMode` registers raw input and turns the view by
  `lLastX`/`lLastY`, so an absolute `WM_MOUSEMOVE` is meaningless to it.

So `launch` **injects a hook** into the app once its window is up:
`hook/wintest_hook.dll` walks every loaded module's import table and patches the
slots of sixteen user32 APIs — `GetAsyncKeyState`, `GetKeyState`,
`GetRawInputData`, `RegisterRawInputDevices`, `GetRawInputBuffer`,
`GetQueueStatus`, `MsgWaitForMultipleObjects`, `MsgWaitForMultipleObjectsEx`,
`GetForegroundWindow`, `ClipCursor`, `SetCursorPos`, `ShowCursor`, `GetCursorPos`,
`GetClipCursor`, `GetKeyboardState`, `SetKeyboardState` — to wintest's stubs. The
stubs answer from a shared state block (`Local\wintest_hook_<pid>`, mapped into
the app) and fall through to the real API when there is nothing synthetic
pending, so an idle hook is invisible — with the cursor and keyboard-state calls
as the exception, which answer from a cursor and keyboard of the app's own (see
below). Input tools feed that block:

- `press_keys`/`type_text` fill the key-state table (down/up per key, the same
  `hold_ms` the posted messages use), which the polled APIs report;
- `mouse_move` feeds the **delta** from the previous point in that window, and
  the DLL posts one `WM_INPUT` per feed to the window wintest is driving, which
  the app reads with `GetRawInputData` — the report carries `lLastX`/`lLastY`,
  the button edges and the wheel exactly as the driver's would;
- `mouse_scroll` feeds the wheel, `mouse_click`/`mouse_drag` the button edges.

Three of the nine are not about reading the input, they are about the app *noticing*
it, and each was found by measuring an app that would not move:

- **`GetQueueStatus` / `MsgWaitForMultipleObjects(+Ex)`** — an app that pulls raw
  input from its own thread (SDL's raw-input thread is the case that matters)
  blocks waiting for the queue's `QS_RAWINPUT` flag, and nothing wintest posts
  sets that flag: `PostMessage` of a `WM_INPUT` leaves `GetQueueStatus`'s
  `QS_RAWINPUT` clear. So those waits are answered out of hand while synthetic
  input is pending, and a `wake_budget` (64 per feed) bounds an app that wakes
  and never reads.
- **`GetForegroundWindow`** — SDL reads a raw report only for the window it
  believes has keyboard focus, which it sets only when `GetForegroundWindow()`
  is its window, and on a private desktop there is no foreground window at all
  (NULL, measured from the app's own thread). The stub answers with the calling
  thread's own active window when the desktop has none, which is what such an app
  would see on a visible desktop; when there is a real foreground window the call
  passes straight through.
- **The cursor — virtualised, not swallowed.** Focus is what an app acts on, and
  an app that believes it has focus in relative mouse mode takes control of the
  cursor. The clip rectangle `ClipCursor` sets is **session** state, not desktop
  state: measured 2026-12-29, a process on the user's own desktop — calling
  nothing itself — read a 1x1 rectangle at the cursor's position while an SDL app
  on the agent desktop was in relative mode. The user's real mouse was theirs no
  longer. And there is nothing honest to answer the reads with either: there is
  no per-desktop cursor in Windows, and `GetCursorPos` from inside an app here
  answers 0,0 — outside every window. So the app is given a **cursor of its own**:
  the six cursor calls (`ClipCursor`, `SetCursorPos`, `ShowCursor`, `GetCursorPos`,
  `GetClipCursor`, counted in `describe_window`) are answered from a virtual
  cursor in the block — position, clip and `ShowCursor`'s counter — and never
  passed on. `mouse_move`/`mouse_click`/`mouse_drag` publish the same screen
  point the posted message is derived from, so the cursor and the messages can
  never disagree; the app's own `SetCursorPos`/`ClipCursor` move it between
  feeds; the user's cursor is untouched, and **hooking an app is what keeps a
  hooked app from capturing it** — an app launched with `hook: 0` is not
  protected.
- **The keyboard's state — the agent's keys only.** `GetAsyncKeyState`,
  `GetKeyState`, `GetKeyboardState` and `SetKeyboardState` answer from the block
  alone: the machine's physical keyboard is not what an app on a desktop the user
  is not sitting at should read. The bits follow the documented meanings per API
  — bit 15 "down" in both state reads, bit 0 "changed since the last call" for
  `GetAsyncKeyState` and **consumed on the read** (an edge fires once), and
  `GetKeyState`'s toggle bit stays 0.

The injection is **on by default** and never fails a launch: an app that cannot
be hooked (32-bit, access denied, a DLL that will not load) keeps running and is
still drivable through the message path, and the server says on stderr
`wintest: hook: ...` why. `launch` takes `hook: 0` to leave an app alone
entirely; every input tool takes `mode` (see [Tools](#tools)) to choose a path
per call, and `mode: 1` is the way to prove a message-only app really is
message-only.

**`describe_window` reports both halves**, which is what an agent chooses a mode
with:

```
input: apis=SDL_GetKeyboardState GetAsyncKeyState GetKeyState GetRawInputData RegisterRawInputDevices SetWindowsHookExW SDL2.dll
input: hook=alive modules=20 registered=m counts async=10 keystate=8 raw=2 reg=1 rawbuf=0 qstatus=0 msgwait=0 msgwaitex=0 foreground=57 clip=50 curpos=0 show=0 getcur=52 getclip=50 kbstate=0 setkb=0
```

`apis=` is read out of the app's own images (it says something even for an app
wintest could not hook, and names the DLLs that say how it takes input: `SDL2`,
`xinput`, `dinput8`); `hook=` is the hook's own state — whether the patches are
in, what the app registered for through them (`registered=mk`), and how many
times each stub has been called (`async`, `keystate`, `raw`, `reg`, `rawbuf`,
`qstatus`, `msgwait`, `msgwaitex`, `foreground`, `clip`, `curpos`, `show`,
`getcur`, `getclip`, `kbstate`, `setkb`). The
counts are the point: patches
in, the app plainly polls, nothing fired means an API the app resolved once through
`GetProcAddress`, which no import-table patch can reach, and the line says so.

## Capture

`capture_start` begins an independent recording session and `capture_stop`
ends it with everything at once (a single still grab is just `screenshot`):

- **Initial capture** at start, then frames until stopped, from:
  - a **time trigger** — one frame every `every_ms` (driven by the agent
    thread's 200 ms idle tick; values below 200 are clamped, 0 disables); and/or
  - **action triggers** — frames **before and/or after** every state-changing
    tool call (input tools, window ops, `launch`, `kill`; read-only tools like
    `list_windows` never trigger).
- **Target**: the **front window** — whichever app window is frontmost of the
  scoped set at each trigger, so message boxes and dialogs are followed as
  they appear (each frame records its own hwnd and title).
- **Final screenshot at stop**: the front window at the moment of stopping goes
  through the same path as every other frame.
- **Stop returns the manifest, not the images**: `capture_stop` lists the kept
  frames (with their indices) plus events, and the frames are **kept** —
  `capture_frame` delivers one as a PNG on request (`index` is the manifest's
  1-based `frame N/M` number, `-1` = last). The kept frames live until the
  next `capture_start`, which replaces them, and die with the session. While a
  session is recording, `capture_frame` reads the frames kept so far the same
  way.
- **Duplicate frames**: every capture is hashed (64-bit FNV-1a over its real,
  pre-scale pixels). An identical image **of the same window** becomes a
  **duplicate frame**: it keeps its slot, time and trigger but stores no
  pixels, and `capture_frame` serves it as a copy of the frame it duplicates
  ("duplicate of frame N"). Identical pixels in a *different* window (two
  instances of one app, a dialog beside its parent) are kept as unique frames:
  they are a different fact, not a duplicate.
- **Payload policy**: the scale auto-halves (floor 0.125) past 8 MiB, frames
  stop at the `max_frames` cap (events keep recording) or a 16 MiB hard cap;
  the manifest says which happened.
- **Manifest** at stop, as text only: per frame
  (`frame 3/24: t=+1234 ms, action#2 after, hwnd=… title="Character Map", real
  491x437, image 246x219, 19636 bytes, scale 0.5`; duplicates get a shorter
  line with their `duplicate of frame N` mark), per action event
  (`event 2: t=+1200 ms, mouse_click, hwnd=…, x=100 y=200 …, rc=0, frames
  3(before) 4(after)`), and a totals line.
- **Lifecycle caveat**: a running recording dies with the session — its frames
  are lost when the last launched app exits (the session resets under it) or
  when the server stops. Call `capture_stop` before that.

## Build

Requirements: GCC (developed with w64devkit), GNU Make, and libpng16 + zlib
(headers and static libs; default `~/usr`, override with `PNGROOT=`). The MCP
protocol library **mcpc** is vendored under `mcpc/` (stdio transport only,
linked statically; local patches are marked `local patch (wintest)`).

```sh
make            # build wintest.exe and hook/wintest_hook.dll (dev, -O2 -g)
make test       # build and run the unit tests in tst/
make smoke      # build and run the end-to-end smoke driver
make hook       # just the DLL (after wintest.exe is built)
make smoke-hook # the driver's --check-hook leg against smoke/poll/poll.exe
make release    # clean rebuild of wintest.exe, size-optimised (REL_OPT)
make clean      # remove objects and binaries
```

`make release` cleans first, then rebuilds with `REL_OPT` — `-O2 -s -DNDEBUG`,
no debug info, no `.ident`, no async unwind tables, no alignment padding:
1.09 MiB against the dev build's 2.9. `make release REL_OPT="-Os ..."` is 4.7%
smaller still (1.05). Two things that do not work on this toolchain:
`-ffunction-sections` with `--gc-sections` is *worse* at 2.1 MiB (every function
in a PE section of its own, each padded), and this gcc has no LTO. The objects
stay release-built, so `make clean && make` is how a dev binary comes back.

## Run

```sh
wintest.exe --scale=0.5
```

The server speaks MCP over stdio; point an MCP client at it, e.g.

```json
{
  "mcpServers": {
    "wintest": {
      "command": "C:/Projects/ai/wintest/wintest.exe",
      "args": ["--scale=0.5"]
    }
  }
}
```

One wintest process owns one agent desktop, named `wintest-<pid>` by default
(`--desktop=NAME` to reuse a name on purpose); run one server per desktop you
want isolated. A desktop name already owned by a process in another security
context cannot be opened, so two servers at different integrity levels need
different names. The name is 1..63 characters — Windows' own limit, counted in
UTF-16 code units, so a CJK name of 30 characters is fine — and it must be
valid UTF-8: a name that is not is refused rather than quietly repaired, since
two different names must never become one desktop.

The server logs its lifecycle to stderr: the pid and desktop at startup, the
window station and session it runs on, the front window it is keeping active,
every process it starts watching (`wintest: tracking spawned pid=…`),
every launched app exiting or crashing (with its exit code), and the loop
ending (stdin EOF, `shutdown`, or the last-app-exit stop hook).

## Troubleshooting: launches that do not start

`launch` can fail to start a process for reasons that are about *context*, not
timing — there is no wait needed after `CreateDesktop` (it is synchronous in
the object manager, and the agent thread attaches before the first job runs).
The documented failure modes (MS KB 184802) are access-related:

- **Wrong window station.** wintest creates its desktop on the window station
  of the process that started it. If the MCP client starts the server from a
  service, an ssh session, or an elevated context that does not match the
  user's, the desktop exists but apps launched onto it either die during
  user32 initialization — exit code `0xC0000142`, which `launch` now reports
  explicitly — or never show a window. The startup log names the window
  station and session, and warns when it is not the interactive `WinSta0`;
  check those lines first.
- **Desktop ownership across security contexts.** A desktop name already owned
  by a process at another integrity level cannot be opened (`ERROR_ACCESS_DENIED`
  at startup); `--desktop=NAME` picks another one.
- **A leftover desktop.** If a crashed run left the desktop behind, the next
  server whose pid matches reuses it and says so in the log; windows on it
  belong to the old session.
- **Dead agent thread.** If the agent thread cannot attach to the desktop at
  startup, every tool call fails with the recorded reason (`failed: agent
  thread cannot attach to the desktop (err N)`) instead of silence; restart the
  server.

A `CreateProcess` failure is never retried blindly: every documented cause is
deterministic for a given context, and the stderr line now carries the command
line plus the `lpDesktop` it targeted, so the next occurrence identifies itself.

## Testing

- `make test` — unit tests: the scale mapping (including the invariant that
  a scaled bitmap's dimensions equal the reported scaled dimensions), the PNG
  codec round-trip (decoded with libpng, orientation pinned), the key name
  table, the launch command-line builder (UTF-16 termination, path slash
  normalization, argument quoting), the `lpDesktop` builder (station-
  qualified form, bare-name fallback, truncation safety), and the hook's own
  plumbing: the PE import walker over this process's loaded image (every name
  it finds, an unreadable range, the budget), the feed protocol with no block
  present (a no-op, never a crash), the block create/feed/consume round trip,
  and the two `describe_window` lines' shape.
- `make smoke` — the interactive driver (`smoke/smoke.c`) spawns
  `wintest.exe`, speaks JSON-RPC over anonymous pipes, checks every tool name
  in `tools/list`, and exercises the surface against `charmap` on the agent
  desktop: launch → wait → list → screenshot (decodes the PNG and checks its
  dimensions) → describe_window (texts=1) → type_text → mouse_click →
  capture round-trip (manifest-only stop + capture_frame) → set_window_rect →
  screenshot → close (verifies the
  window is gone) → shutdown (verifies exit 0). It never touches the user's
  desktop.
- `make smoke-input` — the same driver with `--check-input` against
  `smoke/gfx/sdlinput.exe`, the **input probe**: an SDL2 window whose drawing
  is driven by input (a marker moved by key edges, a dot per click, a status
  line of counts) and which logs every raw `Win32` message through a subclass
  chained onto SDL's own window proc, plus every SDL event. The leg presses
  keys, types, clicks three points, scrolls and drags, then fails if the
  pixels before and after are byte-identical (input had no visible effect) or
  if the probe's log is missing a `WM_KEYDOWN`, `WM_CHAR`, `WM_LBUTTONDOWN`
  or `WM_MOUSEWHEEL` (the message never arrived). The two halves together tell
  a broken input path from an app that ignores its input; the pixel test is a
  difference rather than a colour because this box's graphics stack is
  degraded enough that colours lie. The other graphics probes
  (`d2d`, `d3d11`, `gl`, `vk`, `vid`) render and handle no input at all, so
  they are not part of this leg — `smoke/msglog` covers their message
  conformance.
- `make smoke-hook` — the same driver with `--check-hook` against
  `smoke/poll/poll.exe`, the **polling probe**: a Win32-only window that draws
  from the two paths a posted message cannot reach and handles *no*
  `WM_KEYDOWN`/`WM_KEYUP`/`WM_MOUSEMOVE`/`WM_MOUSEWHEEL` at all —
  `GetAsyncKeyState` walks a marker while a key is held, and a crosshair turns
  by the deltas of the `WM_INPUT` reports it reads with `GetRawInputData`. The
  leg requires both halves and both controls: a held `w` moves the marker and
  the probe logs the walks — under the documented `& 0x8000` idiom, and logging
  the key's own down/up edges so a mapping that reads a released key as down
  fails the leg; two mouse moves turn the crosshair and the probe logs the raw
  reports it read; the probe logs the foreground window it now sees (on this
  desktop there is none until the hook answers the call); the **virtual cursor**
  reads from inside the app sit inside its client area and move with the deltas
  wintest fed; the probe's own `ClipCursor`/`GetClipCursor` round-trip reads back
  what it set; `describe_window`'s `getcur=`/`getclip=`/`clip=` counts rose;
  `mode: 1`
  changes nothing; and the same app
  relaunched with `hook: 0` runs, is listed, captured, driven and closed while
  `describe_window` says `hook=none` and still names its APIs. A pixel change
  here can only have come through the hook.
- `make msglog` — builds `smoke/msglog/msglog.exe`, the **message-conformance
  probe**. It shows one control of each kind an agent aims at (button, edit,
  slider, list, check, combo) inside a normal frame, subclasses itself and
  every child, and logs each message it receives: sequence, wall clock,
  milliseconds since start, the gap since the previous message, the destination
  (`top`, `edit#102`), the message by name, its parameters decoded for their
  kind, and the physical button/key state at delivery. Messages that do not add
  up are marked `<<WARN` and collected for the summary: a client mouse message
  whose point is outside the receiving window's client rect (the wrong
  coordinate space, or a frame point posted as a client click), a non-client
  message whose point is off the virtual screen or inside the client rect, a
  hit code outside the `HT*` vocabulary, a `WM_COMMAND`/`WM_NOTIFY` from a
  control that is not ours, a `WM_CHAR` carrying a C1 control or a surrogate
  half, a wheel delta that is not a multiple of `WHEEL_DELTA`. The summary
  reduces the timings to min/mean/max per kind — move-to-move (a real hover is
  8–16 ms), press-to-release (a real click is held 50–150 ms), key-to-key
  (real typing is 50–200 ms) — and counts the presses that arrived with no
  physical state behind them, which is what a posted message always does.

  Run it by hand to see what a real interaction looks like, then drive the same
  window through wintest and compare the numbers:

  ```powershell
  smoke\msglog\msglog.exe --log="$env:TEMP\msglog.log"
  ```

  With a console attached the log also prints as it goes; without `--log=` and
  without a console it writes `%TEMP%\msglog.log`, and the header says where.
  Driving it: `launch` it with `--log=`, then
  `mouse_click`/`mouse_drag`/`mouse_scroll`/`type_text`/`press_keys` over the
  controls and the frame, and read the log — one line per message, so a click
  that lands on the wrong control, in the wrong space, or at a rhythm no hand
  has is visible at a glance.
- `make hangwin` — builds `smoke/hangwin/hangwin.exe`, the **window that never
  answers**: it shows a window and then stops pumping, so nothing it is sent
  ever comes back. It is what the four bounds above are checked against:

  ```powershell
  smoke\hangwin\hangwin.exe
  ```

  Launch it, then `screenshot` (fails in 3 s, saying the thread did not answer),
  `describe_window texts=1` (no UI Automation tree), `uia_tree` (refused),
  `set_window_rect` (blocks for 30 s, the agent thread is retired and replaced —
  the *next* call still works), and leave it alone for `WINTEST_IDLE_MS` (closed,
  then terminated). Its source lists each of those at the top.

## Limitations

- Message-based input (see above) reaches an app that reads its queue; the
  [hook](#hooking-the-input-apis) reaches the two paths beside it. Held-key
  state *is* reachable both ways — `press_keys` posts real
  `WM_KEYDOWN`/`WM_KEYUP` and feeds the polled APIs, and `hold_ms` keeps a key
  down for as long as asked — but only for the length of the press: an app that
  samples the keyboard once per frame sees a key held for `hold_ms`, never one
  held until further notice, unless the agent posts the `WM_KEYDOWN` with
  `send_message` and the matching `WM_KEYUP` when it lets go. Relative mouse
  motion (`SDL_SetRelativeMouseMode`, DirectInput's relative axes) is
  synthesised **through the hook**: `mouse_move` feeds the delta from the
  previous point, and the app reads it as a raw-input report. Without the hook
  (32-bit, `hook: 0`, an injection that failed) `mouse_move` is absolute client
  coordinates and nothing turns a view.
- The hook's own limits: **64-bit targets only** (the DLL is 64-bit; a 32-bit
  app is refused by name), an API the app resolved once through `GetProcAddress`
  is out of reach of an import-table patch (`describe_window`'s counts say so),
  a slot whose page protection cannot be changed is skipped, XInput/DirectInput/
  COM controllers are not hooked (only the sixteen user32 APIs above), and nothing
  wintest did not launch is hooked. An app that registers for raw input *before*
  the hook lands never says so through it, so the pump posts to the window wintest
  is driving instead.
- The **keyboard layout is not virtualisable**: `TranslateMessage` converts a VK
  to a character *inside* user32, not through an import slot, so an app's own
  character generation keeps using the machine's layout — on a non-US layout a
  letter can still come out wrong no matter what is hooked. `send_message`
  posting `WM_CHAR` is the escape hatch (wintest posting characters itself was
  removed in 2419827: a posted character alone broke apps that read held keys).
- The cursor is **virtual, not the session's**: an app that warps or clips the
  cursor moves its own virtual cursor — coherent with the posted messages and
  with `GetCursorPos`, but a difference from a visible desktop's cursor in that
  the user's real cursor never feeds it (it does not reach the agent desktop).
  An app that resolved `ClipCursor` once through `GetProcAddress` is past an
  import-table patch like every other hooked API. An app launched with
  `hook: 0` is **not** protected: a relative-mouse app there can still clip the
  cursor the user is moving, which is what the virtual cursor exists to prevent.
- Nothing in wintest touches the host's cursor or keyboard — no `SetCursorPos`,
  `ClipCursor`, `ShowCursor`, `SendInput` or `mouse_event` anywhere in it, input
  being posted messages and hook-fed state only — so there is no cursor state of
  wintest's to release when an app exits, and the virtual cursor dies with the
  app that owns it. What an app asked the cursor for is answered in the app's own
  process and never reaches the machine the user is sitting at.
- The `GetForegroundWindow` patch only answers when the desktop has no foreground
  window at all, so an app still sees the real one everywhere else — but an app
  that gates input on it gets a window of its own process rather than NULL, which
  is a change from what it would see on a desktop with no foreground window and
  no hook.
- The desktop-wide foreground window cannot be read back from the agent thread
  (`GetForegroundWindow` returns NULL there — and from an app's own thread on that
  desktop too, measured 2026-12-29, which is why the [hook](#hooking-the-input-apis)
  patches it); per-thread active/focus state is
  checked with `GetGUIThreadInfo` when the tracked front changes, not every
  tick while it stays the same. `window_state` with `action=front` switches
  which window the desktop keeps active; a z-order reorder from outside the
  owning thread does not commit on a private desktop (`BringWindowToTop` and
  `SetWindowPos(HWND_TOP)` both return success yet the order is unchanged), so
  nothing in the product depends on that reorder — input is addressed by hwnd,
  capture is `PrintWindow`.
- Some apps misbehave on a non-input desktop. Store stubs (the modern
  `notepad.exe`) never show a window there; `C:/Windows/System32/charmap.exe`
  is a reliable target but starts slowly — give it a generous `wait_ms`.
- A child that deliberately shows its window on *another* desktop (an explicit
  `lpDesktop` of its own) is unreachable: it is in the tree, its window is not on
  the agent desktop, and the launch reports a timeout naming the spawned pid.
- A process that breaks away from its job (only possible because the session job
  allows silent breakaway) leaves the tree: its windows are outside the scoped
  set. Nothing we launch does this on purpose.
- Elevation: wintest runs at the user's integrity level; it cannot drive
  elevated apps or the secure desktop (and must not).
- The message-input choice is corroborated by independent 2026 projects doing
  the same thing: [offstage-windows](https://github.com/LippInc/offstage-windows)
  ("real OS input (`SendInput`, robotjs) ... do not reach the app"),
  [ghostdriver](https://github.com/steiner385/ghostdriver) (posts to the
  innermost window under the point) and the
  [Synapse hidden-desktop ADR #741](https://github.com/ChrisRoyse/Synapse/issues/741)
  (`sendinput_error=5`, station tricks rejected). Raw-input apps were out of
  reach for all of them; wintest reaches them from inside the app instead.

## Layout

- `src/` — the application: `main.c` (CLI + wiring), `desktop.c` (agent
  thread, desktop lifecycle, launch, enumeration), `winops.c` (window ops),
  `input.c` (message-based input synthesis), `hook.c` (the hook's half: the
  state block, injection, the import detector, the feeds), `scale.c`
  (coordinate scaling), `capture.c` (PrintWindow capture + PNG), `text.c` (text
  extraction), `rec.c` (the capture recorder), `tools.c` (the MCP tool layer).
- `hook/` — the injected DLL and what it shares with the server:
  `wintest_hook.h` (the ABI: the state block's layout, the block name, the API
  indices), `wintest_hook.c` (the DLL: the patches, the stubs, the `WM_INPUT`
  pump), `hookpe.c`/`hookpe.h` (the PE import walker, shared by both binaries —
  the server reads an app's imports out of its image, the DLL patches its own).
- `mcpc/` — vendored MCP protocol library.
- `smoke/` — the end-to-end smoke driver, and the manual-verification targets:
  `anim` (a moving window), `huewin` (a slider that paints the window), `pad`
  (the SDL2 gamepad game), `gfx/` (the renderers, and `sdlinput`, the SDL input
  probe), `poll/` (the polling/raw-input probe), `msglog/` (the
  message-conformance probe) and `hangwin/` (the window that never answers).
- `tst/` — unit tests.
