# wintest

An MCP server that lets an agent drive Windows applications **on a private
desktop**, away from the user's screen and input devices. The apps run on a
hidden desktop inside the user's own window station; wintest synthesizes their
input and captures their screen there, and the user's mouse, keyboard and
monitor are never touched.

Source repository: <https://github.com/grable0/wintest>.

Windows only, stdio transport. A release is **two files**: the server (~1 MiB)
and `wintest_hook.dll`, expected beside the server executable (its `hook\`
subdirectory also works, and `WINTEST_HOOK_DLL` or `--hook=PATH` can point
anywhere). The server runs without the DLL too: every app still launches,
unhooked, and the launch reply says so. No installation: build it, point an
MCP client at it.

## Highlights

- **The user's machine stays out of it.** Apps are launched onto a private
  desktop in `WinSta0`; nothing wintest does reaches the user's input devices,
  cursor, clipboard or screen. If the server dies, the kernel kills its apps
  with it (job objects).
- **Games work, not just controls.** An injected hook reaches the input paths
  a posted message cannot: key-state *polling* (`GetAsyncKeyState`), *raw
  input* deltas (relative mouse mode — mouse look turns the view), and the
  cursor and keyboard-state APIs the app is given a **virtual** cursor and
  keyboard of its own, so a relative-mouse app can never capture the user's
  real one.
- **A hooked app's world is its own.** It gets a virtual screen it can be set
  to (`set_screen`), its own clipboard (`set_clipboard`) that never touches the
  user's, its own global-hotkey registrations, and display *changes* are
  refused — so a hooked app cannot leak input state, disturb the user's
  resolution, or read or write the user's clipboard.
- **Real captures.** `PrintWindow` grabs (DWM frame included), PNG-encoded in
  memory, optionally downscaled, with a recording mode that captures before
  and after every state-changing tool call and drops duplicate frames.
- **Apps talk back.** Every launch captures the app's stdout and stderr into
  per-app ring buffers (64 KiB each); `get_output` reads them line-first (or by
  byte when you need exact offsets), `grep_output` searches them line by line
  with line numbers and offsets on every hit, and `list_outputs` inventories
  every captured app in the session. The output outlives the app — a crash's
  last words are still readable for 5 minutes after it exits.
- **A debugger beside the driver.** `launch` with `debug:1` attaches gdb to
  the app after it starts: breakpoints, stepping, backtraces, memory reads
  and expression printing through the `debug` tool — while the app keeps its
  real pid, its hook and its output capture, and the other tools keep working
  against it. See [Debugging](#debugging).
- **Robust against the weird.** A hung app cannot take the server down (bounded
  capture, retired agent threads), forgotten apps are closed, and an app that
  dies on its own is reported to the agent instead of vanishing.
- **Proven end to end.** An interactive smoke driver exercises every tool
  against real apps, including legs that can only pass if the hook works.

## Quick start

Requirements: GCC (developed with [w64devkit]), GNU Make, and static
libpng16 + zlib (located via pkg-config, or pointed at directly with
`PNGROOT=` / `ZLIBROOT=`). The MCP protocol
library [mcpc](https://github.com/matu6968/mcpc) ships with the repo as a
slightly modified vendored copy under `mcpc/`: a handful of local patches
(JSON-RPC conformance fixes, a metadata-length bug fix, and compile-time
transport guards, the last inert by default), each marked with a greppable
comment in the source and documented in [`mcpc/PATCHES.md`](mcpc/PATCHES.md).

```sh
make            # builds wintest.exe and hook/wintest_hook.dll
make test       # unit tests
make smoke      # end-to-end driver (see Testing below)
```

The hook DLL is looked for in this order: `--hook=PATH` (server CLI), when it
names a file; then `WINTEST_HOOK_DLL`, when it names a file; then
`wintest_hook.dll` beside `wintest.exe` — the expected location; then the
`hook\` subdirectory beside it, where `make` puts the build's copy. Every
candidate is existence-checked and the first hit wins, the CLI flag beating the
env var; a source that names no file falls through to the next and the launch
reply says which was used. With no DLL anywhere the apps still launch —
unhooked, and the reply says that too. `make release` produces the size-optimised
build.

Point an MCP client at it:

```json
{
  "mcpServers": {
    "wintest": {
      "command": "C:/path/to/wintest.exe",
      "args": ["--scale=0.5"]
    }
  }
}
```

The full command line (`--help` prints the same set):

| Flag | Meaning |
| --- | --- |
| `--scale=FACTOR` | downscale captures and the coordinate space to FACTOR of real pixels, e.g. `0.5` turns a 2560x1440 window into a 1280x720 image; input coordinates are in that same space. Must be in `(0, 1]`; default `1.0`. |
| `--desktop=NAME` | the private desktop to run on: valid UTF-8, 1–63 characters (the desktop name's own limit). Default `wintest-<pid>`, unique per server process. **One wintest process owns one desktop** — run one server per desktop you want isolated, and never two servers on the same name: they would fight over its foreground and tear down each other's windows on cleanup. |
| `--gdb=PATH` | the gdb a `launch debug:1` attaches — the [debug tool](#debugging)'s debugger. Default resolution: the `WINTEST_GDB_PATH` env var when it names a file, then `gdb.exe` from `PATH`; every candidate is existence-checked and the first hit wins, and `--gdb=` beats the env var. A source that names no file falls through to the next and the launch reply says which gdb was used; with no gdb anywhere the app still launches, un-debugged, and the reply says the server's gdb configuration is wrong. |
| `--hook=PATH` | the hook DLL a launch injects. Default resolution: the `WINTEST_HOOK_DLL` env var when it names a file, then `wintest_hook.dll` beside the executable, then its `hook\` subdirectory; every candidate is existence-checked and the first hit wins, and `--hook=` beats the env var. A source that names no file falls through and the launch reply says which DLL was used; with no DLL anywhere the app still launches, unhooked, and the reply says so. |
| `-h`, `--help` | print the usage message and exit. |

The two env vars — `WINTEST_GDB_PATH` and `WINTEST_HOOK_DLL` — are read, never
written, and the matching CLI flag overrides the env var; launched apps inherit
the server's environment untouched.

## Tools

`hwnd` values are JSON numbers, exactly as `list_windows` reports them.
`*` marks required properties. Every response starts with a leading `note:`
line when there is news — an app that ended for a reason the agent did not ask
for.

| Tool | Properties |
| --- | --- |
| `launch` | `path*`, `args[]`, `cwd`, `wait_ms` (default 3000, max 20000), `hook` (default 1; 0 starts the app unhooked — an app that cannot be hooked never fails the launch, the reply says so; see [Hooking](#hooking-the-input-apis)), `debug` (default 0; 1 attaches gdb after the app starts — a gdb that cannot be found or fails to attach never fails the launch, the reply says debug mode failed and why; see [Debugging](#debugging)) |
| `list_windows` | — (the apps' window set: hwnd, pid, exe, title, class, rect; the frontmost is marked `[front]`) |
| `screenshot` | `hwnd` (required in window mode), `mode` (`window` the default, or `desktop`: every visible window composited at its real position on the virtual screen) |
| `capture_start` | `every_ms` (time trigger, 0 = off, min 200), `before` (default 1), `after` (default 1), `max_frames` (default 120, max 500) — at least one trigger |
| `capture_stop` | — (final screenshot + the manifest; the images are *not* sent) |
| `capture_frame` | `index` (1-based frame number from the manifest, `-1` default = last kept frame) |
| `mouse_move` | `hwnd*`, `x*`, `y*` (image point; the hook also gets the *delta* from the previous point in that window) |
| `mouse_click` | `hwnd*`, `x*`, `y*` (image point), `button` (left/right/middle), `clicks` (1 or 2) |
| `mouse_drag` | `hwnd*`, `x1*`, `y1*`, `x2*`, `y2*` (image points), `button`, `duration_ms` (default 300) |
| `mouse_scroll` | `hwnd*`, `delta*` (wheel notches, positive up; lands on the control under the last point touched in that window) |
| `type_text` | `hwnd*`, `text*` (UTF-8; one `WM_CHAR` per character, immune to keyboard layout; 4095 characters at most) |
| `press_keys` | `keys*` (array of key names, pressed in order, released in reverse), `hold_ms` (default 20, max 10000 — how long the chord stays down) |
| `set_window_rect` | `hwnd*`, `x`, `y` (new top-left, both or neither), `width`, `height` (both or neither); at least one pair |
| `window_state` | `hwnd*`, `action*` (`minimize`, `maximize`, `restore` or `front`) |
| `close_window` | `hwnd*`, `timeout_ms` (default 3000) |
| `kill` | `pid*` |
| `debug` | `pid*` (any pid of the app, resolved through the launch tree), `action` (`status`, `run`, `continue`, `interrupt`, `step`, `next`, `finish`, `backtrace`, `print`, `breakpoint`, `threads`, `memory`, `detach` or `kill`), `expr`, `where`, `bp`, `addr`, `length`, `wait_ms`, `timeout_ms`, and `raw` (one gdb console command verbatim, exclusive with `action`) — see [Debugging](#debugging) |
| `get_output` | `pid*` (any pid of the app, resolved to its launch), `stream` (`stdout`, `stderr` or `both`, default), `mode` (`lines` default — `line` (1-based first line, negative from the end) and `count` (how many, default to the end); or `bytes` — `offset`, `length`, `tail` (newest N bytes); the wrong mode family's parameters are an error), `peek` (1: sizes/counts only, dropped bytes reported with their `evicted_lines` count), `clear` (1: drop the buffers — a finished app with both streams empty is released at once), `clear_after_read` (1: clear the returned streams in the same call); every reply carries `seq` (the entry's clear counter) so a poller can tell "cleared under me" from "new output" |
| `grep_output` | `pid*`, `pattern*` (case-insensitive substring, per line, no regex), `stream`, `line`/`count` (scan only this line range), `max_lines` (default 256); matching lines come with their line number and byte offset — `@line` feeds `get_output {line}`, `@off` its bytes mode; the reply counts the lines ring eviction lost at the head |
| `list_outputs` | no arguments; every app whose output this session has captured — pid, exe, running state, `seq` and per-stream line/byte counts (dropped bytes with their line counts) |
| `wait_for_window` | `pid`, `title_contains`, `class` (at least one), `timeout_ms` (default 10000, max 120000) |
| `describe_window` | `hwnd*` (identity, styles, z-index, geometry, state flags, responsiveness, focus chain), `texts` (1: also child-control texts and a one-level UI Automation tree) |
| `hit_test` | `hwnd*`, `x*`, `y*` (which control a click at that image point would hit) |
| `get_pixel` | `hwnd*`, `x*`, `y*` (R/G/B/#RRGGBB from a real capture) |
| `send_message` | `hwnd*`, `msg*` (decimal), `wparam`, `lparam`, `text` (UTF-8 → UTF-16 lparam buffer), `timeout_ms` |
| `uia_tree` | `hwnd*`, `max_depth` (default 6), `max_elements` (default 256), `bounds` (1: each element's screen rect) |
| `uia_action` | `hwnd*`, `pattern*` (invoke/toggle/set_value/select/expand/collapse/focus), `name` (target a descendant by UIA Name), `value` (for set_value) |
| `set_screen` | `action*` (`set`, `clear` or `get`), `width`, `height` (`set`: the virtual screen hooked apps see, 16..16384; a change notifies running apps with `WM_DISPLAYCHANGE`, a `clear` falls back to the machine's own) |
| `set_clipboard` | `action*` (`set` or `get`), `hwnd` (target the app this window belongs to; omit to reach every hooked app), `format` (default 13 `CF_UNICODETEXT`; 1 is `CF_TEXT`), `text` (`set`: UTF-8), `data_b64` (`set`: explicit-format bytes, base64) |
| `shutdown` | — |

Key names for `press_keys`: `ctrl`/`control`, `alt`/`menu`, `shift`,
`win`/`meta`/`super`, `enter`/`return`, `esc`/`escape`, `tab`, `space`,
`backspace`/`bs`, `delete`/`del`, `insert`/`ins`, `home`, `end`,
`pgup`/`pageup`, `pgdn`/`pagedown`, `up`, `down`, `left`, `right`, `f1`..`f24`,
or a single letter/digit (a capital keeps its case, so `"A"` types `A`).

Every input tool (`mouse_move`, `mouse_click`, `mouse_drag`, `mouse_scroll`,
`type_text`, `press_keys`) also takes `mode`: `0` or omitted is **auto** —
posted messages, plus the hook feed when this app has one; `1` is **posted
messages only**; `2` is **the hook feed only**. `describe_window` says which of
the two an app has, and a mode is refused on an app that has no hook rather
than quietly doing nothing.

## Coordinate space and scaling

The agent works entirely in **screenshot-pixel space**:

- Input `x`/`y` arrive in the same space the images are delivered in; the
  server maps them to real pixels. Image point `(0, 0)` is the PNG's top-left
  corner, mapped through the same DWM frame rect the capture uses, so a click
  at the pixel a control appears at lands on that control.
- Every geometry report is dual — scaled first, real in parentheses:
  `rect=8,33 246x219 (real 15,65 491x437, scale 0.5)`.
- Every image is accompanied by a text line giving its size, the window's real
  size and the scale factor.

## How input works

wintest drives an app by **posting Win32 messages** (`WM_CHAR`,
`WM_KEYDOWN`/`WM_KEYUP`, `WM_MOUSE*`). `SendInput` cannot be used — win32k
only injects into the window station's *input* desktop, so synthetic input
from a thread on a private desktop is rejected, and making the agent desktop
the input desktop would hijack the user's screen. Two consequences shape the
design:

- **Keys to the right control.** Keyboard messages go to the app's focused
  child when it reports one, otherwise to the control the agent last clicked —
  so *click a control, then press keys* works as it does on a visible desktop.
  A drag belongs to the child that took the press for its whole path
  (capture semantics); the wheel lands on the control under the last touched
  point.
- **`type_text` sends `WM_CHAR` alone, and `press_keys` sends keys.** The
  target translates its own `WM_KEYDOWN`, so posting the key *and* the
  character would deliver every character twice — hence `type_text` posts only
  the character (layout-immune). But an app that reads keyboard *state* rather
  than events (`SDL_GetKeyboardState`, `GetAsyncKeyState`, most games) sees
  nothing of a `WM_CHAR`, so `press_keys` posts real `WM_KEYDOWN`/`hold`/
  `WM_KEYUP`, with `hold_ms` keeping the chord down long enough for a game
  polling at 60 Hz to see it (walking wants 150–400 ms).

### Hooking the input APIs

Two paths sit beside the message queue and a posted message cannot reach them:

- **polling** — `GetAsyncKeyState`/`GetKeyState` read the keyboard's state out
  of the input system, not out of a queue;
- **raw input** — `RegisterRawInputDevices` + `GetRawInputData` deliver
  `WM_INPUT` carrying **per-device deltas**. This is what mouse look reads:
  `SDL_SetRelativeMouseMode` turns the view by `lLastX`/`lLastY`, and an
  absolute `WM_MOUSEMOVE` is meaningless to it.

So `launch` **injects a hook** (`hook/wintest_hook.dll`) into the app once its
window is up. The DLL patches the import slots of thirty-four APIs in
every loaded module — the key-state and raw-input APIs above, the queue-status
and wait APIs an SDL raw-input thread blocks on, `GetForegroundWindow` (a
private desktop has none, and SDL gates raw reports on it), the cursor and
keyboard-state APIs, the display and metrics APIs, global-hotkey registration,
the clipboard, and shell32's `Shell_NotifyIcon` (the tray-icon API, the first
non-user32 one: stubbed so a hooked app cannot put an icon on the user's
taskbar) — and reads synthetic state from a shared block
(`Local\wintest_hook_<pid>`) that the agent's tools write. Where there is
nothing synthetic pending, stubs fall through to the real API, so an idle hook
is invisible; the screen, clipboard, hotkey and tray-icon stubs below are the
deliberate exception, and never fall through while a profile or a clipboard is
in use.

The cursor and keyboard are the deliberate exception: the app is given
**hardware of its own**.

- **A virtual cursor.** The clip rectangle `ClipCursor` installs is *session*
  state, not desktop state — an app in relative mouse mode on a private
  desktop can otherwise capture the cursor the user is moving, from across
  desktops. And there is no per-desktop cursor to read either: `GetCursorPos`
  from an app here answers 0,0, outside every window. So the six cursor calls
  (`ClipCursor`, `SetCursorPos`, `ShowCursor`, `GetCursorPos`,
  `GetClipCursor`) are answered from a virtual cursor in the block — position,
  clip and `ShowCursor`'s counter — and never passed on. Pointer tools publish
  the same screen point the posted message is derived from, so the cursor and
  the messages can never disagree; the app's own warps and clips move that
  cursor between feeds. The user's real cursor never enters it: **hooking an
  app is what keeps a hooked app from capturing it.**
- **A virtual keyboard.** `GetAsyncKeyState`, `GetKeyState`,
  `GetKeyboardState`/`SetKeyboardState` answer from the block alone — the
  machine's physical keyboard is not what an app here should read — with the
  documented bit meanings: bit 15 "down", bit 0 "changed since the last call"
  for `GetAsyncKeyState` (consumed on the read, so an edge fires once).

The injection is **on by default** and never fails a launch: an app that
cannot be hooked (32-bit, access denied, a missing DLL, an injection failure)
keeps running and is still drivable through the message path — the launch
reply names the reason, the server logs it on stderr, and `describe_window`
reports `hook=none`. `launch` takes `hook: 0` to leave an app alone entirely.

**`describe_window` reports both halves** — which input APIs the app imports
(read out of its images, so it works even for an app that could not be
hooked), and the hook's own state:

```
input: apis=SDL_GetKeyboardState GetAsyncKeyState GetRawInputData RegisterRawInputDevices SDL2.dll
input: hook=alive modules=20 registered=m counts async=10 keystate=8 raw=2 reg=1 ... getcur=52 getclip=50 kbstate=0 setkb=0 sysmetrics=14 spi=15 enummon=3 moninfo=7 chgdisp=3 clipset=1 clipget=2
```

The per-API counts are the point: patches in, the app plainly polls, nothing
fired means an API the app resolved once through `GetProcAddress`, which no
import-table patch can reach — and the line says so.

### Beyond input: screen, clipboard and hotkeys

The hook gives a hooked app its own world for the system state an app would
otherwise share with the user's machine:

- **A virtual screen.** `set_screen` sets the screen a hooked app sees:
  `GetSystemMetrics`, `SystemParametersInfo`'s work area, `EnumDisplayMonitors`
  and `GetMonitorInfo` answer from the profile, `QueryDisplayConfig` reports a
  single synthetic monitor, and a running app is notified with `WM_DISPLAYCHANGE`
  — window by window, never a broadcast, which would reach the user's desktop
  too. Display *changes* are refused: `ChangeDisplaySettings*` comes back
  `DISP_CHANGE_BADFLAGS` and `SetDisplayConfig` with access denied, so no app
  can move the user's real resolution. Unset, every stub falls through to the
  machine's own. `screenshot mode=desktop` composites the desktop onto the same
  canvas.
- **A clipboard of its own.** An app's clipboard calls (`OpenClipboard` through
  `GetClipboardSequenceNumber`) are answered from a per-app buffer and never
  open the real one, so a hooked app can neither read nor write the user's
  clipboard. The agent reaches an app's clipboard with `set_clipboard` — one
  app, or every hooked app at once — and the app's next read sees it, with a
  `WM_CLIPBOARDUPDATE` posted to its windows. One format at a time, rendered
  immediately, 64 KiB at most; an app is never asked to render on demand.
- **Hotkeys of its own.** `RegisterHotKey`/`UnregisterHotKey` are answered from
  the block — the real API is never called — so a hooked app's global hotkeys
  stay on its own desktop and never steal the user's. Chords are matched from
  the virtual keyboard, and the DLL posts the app its `WM_HOTKEY` when one
  completes.

## Capture and recording

`capture_start` begins an independent recording session and `capture_stop`
ends it with everything at once (a single still grab is just `screenshot`):

- **Initial capture** at start, then frames until stopped, from a **time
  trigger** (`every_ms`) and/or **action triggers** — frames before and/or
  after every state-changing tool call.
- **Target**: the front window, so message boxes and dialogs are followed as
  they appear; each frame records its own hwnd and title.
- **Stop returns the manifest, not the images**: per frame (time, trigger,
  window, sizes) and per action event. The frames are **kept** —
  `capture_frame` delivers one as a PNG on request.
- **Duplicate frames** (an identical image of the same window) keep their slot
  and trigger but store no pixels.
- **Payload policy**: the scale auto-halves past 8 MiB, frames stop at
  `max_frames` or a 16 MiB hard cap; the manifest says which happened.
- A running recording dies with the session; call `capture_stop` before the
  last app exits.

## Debugging

Launch an app with `debug:1` to attach gdb after the app starts. The `debug`
tool controls the session: set breakpoints, step through code, inspect memory,
read the backtrace, and print expressions.

```json
{"tool":"launch","params":{"path":"C:/apps/myapp.exe","debug":1}}
{"tool":"debug","params":{"pid":1234,"action":"status"}}
{"tool":"debug","params":{"pid":1234,"action":"breakpoint","where":"main"}}
{"tool":"debug","params":{"pid":1234,"action":"continue","wait_ms":5000}}
{"tool":"debug","params":{"pid":1234,"action":"backtrace"}}
{"tool":"debug","params":{"pid":1234,"action":"print","expr":"x + 1"}}
{"tool":"debug","params":{"pid":1234,"raw":"show version"}}
```

The actions are `status`, `run`, `continue`, `interrupt`, `step`, `next`,
`finish`, `backtrace`, `print` (`expr`), `threads`, `memory` (`addr`, `length`),
`detach`, and `kill`. `breakpoint` sets one with `where` (a function, file:line,
or address), clears one with `bp` (its number), and lists them with neither.
Every call also returns the async gdb events it has seen since the last call.
`raw` runs any other gdb console command verbatim; `raw` and `action` are
exclusive, the same discipline as the output tools' lines/bytes.

The attach model is: wintest creates and resumes the app normally, then gdb
attaches afterwards and continues it. The app keeps its real pid, launch-job
membership, hook injection, output capture, and window wait. Use `--gdb=PATH`
or the `WINTEST_GDB_PATH` env var to point at a specific gdb binary; wintest
otherwise searches PATH — every candidate existence-checked, first hit wins,
the CLI flag beating the env var. A source that names no file falls through to
the gdb that is there, and the launch reply says which one was used, so an
agent expecting a particular version learns it did not get the one it asked
for. Neither a gdb that cannot be found nor one that fails to attach stops the
launch: the app runs on, un-debugged, and the launch reply (and `debug
action:status`) says which failed and why — with a configured `--gdb` or
`WINTEST_GDB_PATH` that named no file and no gdb anywhere, the reply says the
server's gdb configuration is wrong, so the agent can tell the user whose
config it is.

**Console commands, not MI commands.** The gdb on this machine (w64devkit
17.2) has no MI command table: every `-`-prefixed MI command (`-gdb-attach`,
`-exec-continue`, …) answers `Undefined command`, under every
`--interpreter=mi*`. Console commands, however, work and still produce
MI-style output (records, tokens, `~` console text) under `--interpreter=mi2`,
so wintest spawns gdb with `--interpreter=mi2` and drives it with console
commands (`attach`, `bt`, `print`, `break`, `continue&`, …). That is why the
tool returns gdb's own console text for a backtrace, a print, a thread list, or
a memory dump rather than a parsed structure, and why `raw` is a *console*
pass-through. gdb joins the app's launch job, so it dies with the server; it
therefore also shows up in the session's process tree, and after a `detach` or
`kill` you may see a "gdb.exe exited by itself" note — that is gdb finishing
its work, not a fault.

**While the app is paused** (gdb has stopped it — after `interrupt` or a
breakpoint), the capture tools refuse immediately instead of waiting out the
PrintWindow deadline on a thread that cannot answer: `screenshot` (window mode)
and `get_pixel` say the app is paused and point at `debug` `continue` (or
`capture_frame`, which still serves a frame retained before the pause). The
input tools (`press_keys`, `type_text`, the mouse tools) still take the input —
it queues and reaches the app when it continues — but the reply says so, so an
"ok" is never a silent no-op. `screenshot` in `desktop` mode is unaffected (it
composites whatever windows are up).

## Under the hood

- **Private desktop.** At startup wintest creates a desktop in `WinSta0` and
  keeps a dedicated agent thread attached to it; every Win32 operation runs
  there. Apps are created with `STARTUPINFO.lpDesktop` pointing at it, so
  their windows exist only there.
- **The launch tree is real.** The launched process is created suspended and
  put in a job object before it runs, so the tree is attributed by job
  membership, not parent pids: launchers, bootstrappers and exec shims that
  exit within microseconds do not lose the app they started. The session ends
  with its last app — its state is dropped and the next `launch` starts fresh
  on the same desktop — while the server keeps serving. If the *server* dies,
  `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` takes its apps with it.
- **Activation is real, not simulated.** A desktop foregrounds a window when
  its app shows it; when an app shows a window without activating it, wintest
  forces activation through the app's own thread.
- **A hung app cannot take the server down.** The capture runs on a thread of
  its own with a 3 s deadline; UI Automation is only reached when the window's
  thread just answered a `WM_NULL`; a window operation that outlives 30 s
  retires the agent thread and starts a replacement, so the next call works.
- **Apps the agent forgets are closed.** After 5 minutes without the agent
  naming one of an app's windows or processes, wintest posts `WM_CLOSE` (the
  way a user closes a window, so the app can save and can refuse) and
  terminates it 3 s later. Naming a window or starting a recording restarts
  the clock.
- **Unasked-for ends are reported.** A crash, an exit of its own, or an idle
  close comes out at the top of the next tool call's answer and on stderr.
- `shutdown` closes every launched app, destroys the desktop and exits; a
  stdin EOF ends the server cleanly too.

## Testing

- `make test` — unit tests: scale mapping, PNG codec round-trip, key names,
  the launch command-line and desktop-string builders, and the hook's
  plumbing (PE import walker, block create/feed/consume, report lines).
- `make smoke` — an interactive driver spawns `wintest.exe`, speaks JSON-RPC
  over pipes, and exercises the whole surface against `charmap` on the agent
  desktop: launch, wait, list, screenshot, describe, type, click, record,
  resize, close, shutdown. It never touches the user's desktop.
- `make smoke-input` — the same driver with an input leg against an SDL2
  probe that logs every message and SDL event it receives: the leg drives
  every primitive and fails if the pixels did not change or a message is
  missing from the log — which tells a broken input path from an app that
  ignores its input.
- `make smoke-hook` — the same driver against a Win32 **polling probe** that
  handles *no* posted key or mouse message at all: it draws from polled key
  state and raw-input deltas only, so a pixel change can only have come
  through the hook. The leg asserts both halves, the virtual cursor's
  position and clip round trip, the hook's counts, and that `mode: 1` and
  `hook: 0` leave the app alone.
- `make msglog` — a message-conformance probe (one control of each kind) that
  logs every message it receives with timings and coordinate-space checks,
  for comparing synthesized input against real interaction by hand.
- `make hangwin` — a window that never answers, for checking the hang bounds
  above.
- `make echo` — an output probe (writes known lines to stdout/stderr, with
  `--hold`, `--flood N` and `--crash` modes) for exercising `get_output`,
  `grep_output` and `list_outputs` by hand; `tst/test_output.c` pins the ring,
  line-range, grep and sanitizer logic as a unit test — including a
  content-integrity test that fills the ring with a per-offset pattern (the
  eviction bug it caught was invisible to uniform fill bytes) and a test
  pinning the evicted-lines tally at both drop sites.

## Limitations

- **Message input reaches an app that reads its queue**; the hook reaches the
  paths beside it. Held-key state is reachable both ways, but only for the
  length of a press: a key held *until further notice* means posting the
  `WM_KEYDOWN` with `send_message` and the `WM_KEYUP` when you let go.
- **The hook is 64-bit only**; a 32-bit app is refused by name and runs
  unhooked. An API resolved once through `GetProcAddress` is out of reach of
  an import-table patch (the counts say so), and XInput/DirectInput/COM
  controllers are not hooked. An app launched with `hook: 0` gets none of the
  hook — including no cursor protection.
- **Audio is muted, not virtualised.** wintest does not hook audio — that
  surface is too large to be worth it. A background watcher instead mutes every
  session a launched app owns at the OS audio subsystem (per-session
  `ISimpleAudioVolume::SetMute`, matched by process id), so a game or media app
  on the private desktop is never heard on the user's speakers. The muting is
  unconditional and always on — no tool, no per-app control — and the watcher
  re-sweeps, so audio an app starts later is muted too. The user's own sessions
  and the system-sounds placeholder are never touched.
- **The app's view of the session is not filtered.** A hooked app can still
  enumerate the session's processes and windows; wintest virtualises input,
  screen, clipboard and hotkeys, not what an app sees of its own session.
- **The clipboard is one format, immediate, 64 KiB.** `set_clipboard` stores a
  single format per app (last write wins), the bytes are copied at set time so
  an app is never asked to render on demand (`WM_RENDERFORMAT` is not
  delivered), and 64 KiB is the cap.
- **The keyboard layout and DPI are not virtualisable**: `TranslateMessage`
  converts a VK to a character inside user32, not through an import slot, so an
  app's own character generation keeps using the machine's layout (`send_message`
  posting `WM_CHAR` is the escape hatch); the virtual screen sets the pixel
  size, but an app that scales by DPI sees the machine's DPI.
- **The virtual cursor is the app's own**: coherent with the posted messages
  and `GetCursorPos`, but the user's real cursor never feeds it — it does not
  reach the agent desktop.
- **Nothing in wintest touches the host's cursor or keyboard** — no
  `SetCursorPos`, `ClipCursor`, `SendInput` or `mouse_event` anywhere in it —
  so there is no state of wintest's to release when an app exits.
- Some apps misbehave on a non-input desktop (Store stubs never show a
  window); `charmap.exe` is a reliable target but starts slowly — give it a
  generous `wait_ms`.
- A child that deliberately shows its window on *another* desktop is
  unreachable. A process that breaks away from its job leaves the tree.
- **Elevation**: wintest runs at the user's integrity level; it cannot drive
  elevated apps or the secure desktop (and must not). If the MCP client
  starts the server from a service, an ssh session, or a mismatched elevated
  context, apps launched onto the desktop die during user32 initialization
  (`0xC0000142`) — the startup log names the window station and session, and
  warns when it is not the interactive `WinSta0`.
- The message-input choice is corroborated by independent projects doing the
  same thing: [offstage-windows](https://github.com/LippInc/offstage-windows),
  [ghostdriver](https://github.com/steiner385/ghostdriver) and the
  [Synapse hidden-desktop ADR #741](https://github.com/ChrisRoyse/Synapse/issues/741).
  Raw-input apps were out of reach for all of them; wintest reaches them from
  inside the app instead.

## Repository layout

- `src/` — the server: `desktop.c` (agent thread, desktop lifecycle, launch),
  `winops.c` (window ops), `input.c` (message synthesis), `hook.c` (the
  hook's half: state block, injection, import detector), `scale.c`,
  `capture.c` (PrintWindow + PNG), `text.c`, `rec.c` (recorder),
  `output.c` (stdout/stderr capture: pipes, reader threads, rings),
  `tools.c` (the MCP tool layer).
- `hook/` — `wintest_hook.dll` (the patches, the stubs, the `WM_INPUT` pump),
  `wintest_hook.h` (the shared ABI), `hookpe.c` (the PE import walker both
  binaries use).
- `mcpc/` — the vendored MCP protocol library: a slightly modified copy of
  [matu6968/mcpc](https://github.com/matu6968/mcpc) (stdio transport, local
  patches marked in-source, see `mcpc/PATCHES.md`).
- `smoke/` — the end-to-end driver and the verification targets it drives.
- `tst/` — unit tests.

## License

MIT — see [LICENSE](LICENSE). The vendored `mcpc/` tree (and the mjson file
inside it) keep their own MIT copyrights; nothing in `mcpc/` is relicensed.
