# wintest

An MCP server (Windows-only, stdio transport) that lets an agent drive Windows
native applications **away from the user's desktop and input devices**: the
apps run on a private desktop inside the user's window station, the agent
synthesizes input and captures the screen there, and the user's mouse,
keyboard and screen are never touched.

## How it works

- At startup wintest creates (or reopens) a private desktop — named `wintest`
  unless `--desktop=NAME` overrides it — in `WinSta0` and keeps a dedicated
  **agent thread** permanently attached to it. Every Win32 operation runs on
  that thread through a single-slot job queue; tool callbacks on the server
  thread post one job and block for the result.
- `launch` starts the app with `STARTUPINFO.lpDesktop` set to that desktop, so
  its windows exist only there — invisible to the user. A name already owned by
  a process in another security context (elevated vs normal) cannot be opened
  (`ERROR_ACCESS_DENIED`); `--desktop=` picks another one.
- **The session and its apps live and die together.** While an app launched by
  this server is running, the session is valid; the agent thread watches the
  launched process handles while idle, and when one exits or crashes the
  desktop is cleaned up and the server stops — so an agent never drives a
  session whose app is gone. The reverse holds too: every launched child is
  assigned to a job object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, so if
  this server dies (crash, kill, EOF) the kernel kills its apps with it.
  Consequence for clients: after an app exits, the next MCP call sees the
  server gone; call `launch` again to start a new session.
- **The window set is the apps', and something is always active.**
  `list_windows` (and the window list `launch` returns) is scoped to the
  processes this server launched plus any windows they own — message boxes,
  owned dialogs, even windows another process hosts through the owner chain;
  anything else on the agent desktop is disregarded. When more than one window
  is shown they are all returned, unless a tool call names a specific `hwnd`.
  The frontmost window — the desktop's active one — is marked `[front]`.
  Activation is real, not simulated: a desktop foregrounds a window the moment
  its app shows it (the app receives `WM_ACTIVATE`/`WM_SETFOCUS` on its own),
  and wintest keeps the invariant by tracking the front and forcing activation
  only when the front genuinely changes. The desktop's foreground/focus state
  cannot be read back from the agent thread (`GetForegroundWindow` returns
  NULL there, `GetGUIThreadInfo` fails), so wintest never re-asserts
  activation blindly: `SetForegroundWindow` on a window that already *is* the
  desktop's foreground makes win32k cycle `WM_NCACTIVATE` for seconds.
- **Capture** grabs the window's DWM extended frame bounds into a 32-bpp
  top-down DIB via `PrintWindow(PW_RENDERFULLCONTENT)` (falling back to
  `BitBlt` from `GetWindowDC` when the app paints nothing), downscales with a
  box filter when `--scale` < 1, and encodes PNG in memory (libpng). Each
  image goes out as an MCP image content block
  (`{"type":"image","data":"<base64>","mimeType":"image/png"}`) together with
  a text line stating its size, the window's real size and the scale factor.
- **Input is synthesized by posting window messages** (`WM_CHAR`,
  `WM_KEYDOWN`/`WM_KEYUP`, `WM_MOUSE*`) on the agent desktop. `SendInput`
  cannot be used: win32k only injects into the window station's *input*
  desktop, so synthetic input from a thread on a private desktop is rejected
  with `ERROR_ACCESS_DENIED` (true since Windows 2000, still true on Windows
  11). Making the agent desktop the input desktop (`SwitchDesktop`) would
  hijack the user's screen, which wintest must never do. Consequence: apps
  that read raw input (DirectInput, `GetAsyncKeyState`, games) or system-wide
  hotkeys are not driven; standard controls (edits, combos, buttons, lists,
  dialogs) work.
- **Text extraction** reads the window title, child-control texts
  (`EnumChildWindows` + `WM_GETTEXT`) and a UI Automation name/value peek.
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
- For long slideshows the scale is halved automatically (floor `0.125`) once
  the accumulated payload approaches the 4 MiB cap, so `capture` stays
  deliverable; the affected frame lines say `, auto-halved`.

## Tools

`hwnd` values are JSON numbers, exactly as `list_windows` reports them.
`*` marks required properties.

| Tool | Properties |
| --- | --- |
| `launch` | `path*`, `args[]`, `cwd`, `wait_ms` (default 3000, max 20000; ends early if the process exits without a window) |
| `list_windows` | — (the apps' window set; the frontmost is marked `[front]`) |
| `screenshot` | `hwnd*` |
| `capture` | `hwnd*`, `fps` (default 5, max 10), `frames` (default 5, max 20) |
| `mouse_move` | `hwnd*`, `x*`, `y*` (image point in screenshot-pixel space) |
| `mouse_click` | `hwnd*`, `x*`, `y*` (image point), `button` (left/right/middle), `clicks` (1 or 2) |
| `mouse_drag` | `hwnd*`, `x1*`, `y1*`, `x2*`, `y2*` (image points), `button`, `duration_ms` (default 300) |
| `mouse_scroll` | `hwnd*`, `delta*` (wheel notches, positive up) |
| `type_text` | `hwnd*`, `text*` (UTF-8) |
| `press_keys` | `keys*` (array of key names, pressed in order, released in reverse) |
| `move_window` | `hwnd*`, `x*`, `y*` (window top-left, screen space, scaled) |
| `resize_window` | `hwnd*`, `width*`, `height*` (scaled pixels) |
| `minimize_window` | `hwnd*` |
| `maximize_window` | `hwnd*` |
| `restore_window` | `hwnd*` |
| `bring_to_front` | `hwnd*` (best effort: z-order to the top plus an attach-based `SetForegroundWindow`) |
| `close_window` | `hwnd*`, `timeout_ms` (default 3000) |
| `kill` | `pid*` |
| `wait_for_window` | `pid`, `title_contains`, `class` (at least one), `timeout_ms` (default 10000, max 120000) |
| `get_text` | `hwnd*` |
| `shutdown` | — |

Key names for `press_keys`: `ctrl`/`control`, `alt`/`menu`, `shift`,
`win`/`meta`/`super`, `enter`/`return`, `esc`/`escape`, `tab`, `space`,
`backspace`/`bs`, `delete`/`del`, `insert`/`ins`, `home`, `end`,
`pgup`/`pageup`, `pgdn`/`pagedown`, `up`, `down`, `left`, `right`, `f1`..`f24`,
or a single letter/digit (sent as `WM_CHAR`, immune to keyboard layout).

## Build

Requirements: GCC (developed with w64devkit), GNU Make, and libpng16 + zlib
(headers and static libs; default `~/usr`, override with `PNGROOT=`). The MCP
protocol library **mcpc** is vendored under `mcpc/` (stdio transport only,
linked statically; local patches are marked `local patch (wintest)`).

```sh
make            # build wintest.exe (dev, -O2 -g)
make test       # build and run the unit tests in tst/
make smoke      # build and run the end-to-end smoke driver
make release    # size-optimized rebuild
make clean      # remove objects and binaries
```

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

One wintest process owns one agent desktop (named `wintest` by default,
`--desktop=NAME` to change); run one server per desktop you want isolated.
A desktop name already owned by a process in another security context cannot
be opened, so two servers at different integrity levels need different names.

The server logs its lifecycle to stderr: the pid and desktop at startup, the
front window it is keeping active, the app-exit watch firing, and the loop
ending (stdin EOF, `shutdown`, or the app-exit stop hook).

## Testing

- `make test` — unit tests: the scale mapping (including the invariant that
  a scaled bitmap's dimensions equal the reported scaled dimensions), the PNG
  codec round-trip (decoded with libpng, orientation pinned), and the key
  name table.
- `make smoke` — the interactive driver (`smoke/smoke.c`) spawns
  `wintest.exe`, speaks JSON-RPC over anonymous pipes, and exercises the full
  surface against `charmap` on the agent desktop: launch → wait → list →
  screenshot (decodes the PNG and checks its dimensions) → get_text →
  type_text → mouse_click → capture slideshow → move → resize → screenshot →
  close (verifies the window is gone) → shutdown (verifies exit 0). It never
  touches the user's desktop.

## Limitations

- Message-based input (see above): no raw-input apps, no global hotkeys, no
  system dialogs.
- The agent desktop's foreground/focus state cannot be read back from the
  agent thread, so activation is enforced on front changes rather than
  continuously verified, and `bring_to_front` stays best effort.
- Launching a binary written moments ago can transiently fail with
  `CreateProcess error 2` on machines with aggressive real-time scanning (seen
  on this development machine); the error names the command line, and a retry
  usually succeeds.
- Some apps misbehave on a non-input desktop. Store stubs (the modern
  `notepad.exe`) never show a window there; `C:/Windows/System32/charmap.exe`
  is a reliable target but starts slowly — give it a generous `wait_ms`.
- Elevation: wintest runs at the user's integrity level; it cannot drive
  elevated apps or the secure desktop (and must not).
- The message-input choice is corroborated by independent 2026 projects doing
  the same thing: [offstage-windows](https://github.com/LippInc/offstage-windows)
  ("real OS input (`SendInput`, robotjs) ... do not reach the app"),
  [ghostdriver](https://github.com/steiner385/ghostdriver) (posts to the
  innermost window under the point) and the
  [Synapse hidden-desktop ADR #741](https://github.com/ChrisRoyse/Synapse/issues/741)
  (`sendinput_error=5`, station tricks rejected). Raw-input apps remain out of
  reach for all of them.

## Layout

- `src/` — the application: `main.c` (CLI + wiring), `desktop.c` (agent
  thread, desktop lifecycle, launch, enumeration), `winops.c` (window ops),
  `input.c` (message-based input synthesis), `scale.c` (coordinate scaling),
  `capture.c` (PrintWindow capture + PNG), `text.c` (text extraction),
  `tools.c` (the MCP tool layer).
- `mcpc/` — vendored MCP protocol library.
- `smoke/` — the end-to-end smoke driver.
- `tst/` — unit tests.
