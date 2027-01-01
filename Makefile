# wintest — an MCP server that launches Windows applications on a private
# desktop and drives them with synthesized input and PrintWindow captures.
#
# Single application: our sources in src/ linked statically against the
# in-tree mcpc protocol library (mcpc/src/*.c, stdio transport only, so no
# ws2_32) and against the system libpng16/zlib from ~/usr for PNG encoding.

CC ?= cc
CSTD := -std=gnu11
WARN := -Wall -Wextra
OPT := -O2 -g

MCPC_ROOT := mcpc
#NOTE: USERPROFILE over HOME, and backslashes normalized: mingw gcc chokes on
#NOTE: "C:\Users\name\/usr" and on mixed-separator include paths.
PNGROOT ?= $(subst \,/,$(or $(USERPROFILE),$(HOME)))/usr

#NOTE: the MCPC_C23PTCH_* flags keep mcpc's C23-preferred headers on a C11
#NOTE: floor and also affect the mcpc headers our TUs include; is_win/is_mingw
#NOTE: select mcpc's platform branches (e.g. <malloc.h> instead of <alloca.h>).
CPPFLAGS += -Isrc -I$(MCPC_ROOT) -I$(MCPC_ROOT)/src
#NOTE: the input hook's ABI and its PE import walker live in hook/ and are shared
#NOTE by wintest.exe and hook/wintest_hook.dll: one definition of the block, one
#NOTE definition of the walk.
CPPFLAGS += -Ihook
CPPFLAGS += -DMCPC_NO_NET -DMCPC_C23PTCH_KW1 -DMCPC_C23PTCH_CKD1
CPPFLAGS += -DMCPC_C23PTCH_UCHAR1 -DMCPC_C23GIVUP_FIXENUM -Dis_win -Dis_mingw
CPPFLAGS += -I$(PNGROOT)/include
#NOTE: hand the printf family to the CRT instead of mingw's own ANSI stdio
#NOTE implementation: 11.8 KiB off the release build (1,156,096 -> 1,144,320),
#NOTE 10.4 KiB off the dev one. A compile-time switch, not a link one — it
#NOTE changes which symbols the objects reference (mingw's own snprintf versus
#NOTE the CRT's __ms_vsnprintf) — so it lives in CPPFLAGS, which every object
#NOTE rule carries, and the probe recipes below append it themselves.
#NOTE: the CRT prints %llu and %z correctly here; gcc's format checker stops
#NOTE accepting %z once the headers declare the CRT's functions, so the direct
#NOTE snprintf sites in tools.c print size_t as %llu (note at the top of it).
STDIO := -D__USE_MINGW_ANSI_STDIO=0
CPPFLAGS += $(STDIO)
CFLAGS += $(CSTD) $(WARN) $(OPT)

#NOTE: the .a archives are named explicitly: plain -lpng16 -lz would pull the
#NOTE: libpng16-16.dll import library and leave a DLL dependency behind.
LDLIBS := $(PNGROOT)/lib/libpng16.a $(PNGROOT)/lib/libz.a
LDLIBS += -lgdi32 -luser32 -luiautomationcore -lole32 -loleaut32 -ldwmapi -lpsapi

ifeq ($(OS),Windows_NT)
BIN := wintest.exe
else
BIN := wintest
endif

#NOTE: the version the package carries. The VERSION file at the root is the one
#NOTE source of truth: bump it there and the package name follows.
VERSION := $(strip $(file < VERSION))

#NOTE: the input hook (hook/wintest_hook.h): the DLL wintest injects into the apps
#NOTE it launches, plus the PE import walker both it and wintest use — one
#NOTE definition of the block's ABI, one of the walk. 64-bit only: a 32-bit target
#NOTE is skipped at launch, with a line on stderr and the app driven by messages.
HOOK_DIR := hook
HOOK_DLL := $(HOOK_DIR)/wintest_hook.dll
HOOK_PE_OBJ := obj/hook/hookpe.o
HOOK_DLL_OBJ := obj/hook/wintest_hook.o

#NOTE: the probe the hook leg drives: a window that polls GetAsyncKeyState and
#NOTE reads raw mouse deltas, and handles no posted key or mouse message at all —
#NOTE a negative control built in, so a change in its pixels can only have come
#NOTE through the hook.
HOOK_PROBE_SRC := smoke/poll/poll.c
HOOK_PROBE := smoke/poll/poll.exe

SRC := src/main.c src/desktop.c src/winops.c src/input.c src/hook.c src/scale.c \
	src/capture.c src/text.c src/audio.c src/rec.c src/output.c src/debug.c src/tools.c

#NOTE: the mcpc translation units we link statically — the full set minus the
#NOTE: networking ones (net/http/httpd), excluded by MCPC_NO_NET anyway.
MCPC_MODS := alloc log errcode anydata tool rsc prmpt server retbuf frame \
	proto ctx hmac jsonutil random ucbr complt serlz mjson

OBJ := $(patsubst src/%.c,obj/src/%.o,$(SRC))
OBJ += $(patsubst %,obj/mcpc/%.o,$(MCPC_MODS))
#NOTE: the PE walker is shared: src/hook.c's detector and the DLL's installer both
#NOTE walk import tables, through one definition. The DLL's own TU is NOT in OBJ —
#NOTE it carries a DllMain and belongs to the DLL alone.
OBJ += obj/hook/hookpe.o
DEP := $(OBJ:.o=.d)

#NOTE: tests auto-discover; each test binary links every object except
#NOTE: main.o; the session state itself lives in desktop.c.
TESTS := $(patsubst %.c,%,$(wildcard tst/test*.c))
TEST_OBJS := $(filter-out obj/src/main.o,$(OBJ))

#NOTE: the interactive smoke driver is standalone Win32+libc: it spawns
#NOTE: $(BIN) and speaks JSON-RPC over pipes, so it needs neither mcpc nor libpng.
SMOKE_SRC := smoke/smoke.c
ifeq ($(OS),Windows_NT)
SMOKE_BIN := smoke/smoke.exe
else
SMOKE_BIN := smoke/smoke
endif

#NOTE: the animating manual-verification target: a tiny Win32 window bouncing
#NOTE: a rectangle at 20 fps, so `capture` slideshows show real motion.
ANIM_SRC := smoke/anim.c
ifeq ($(OS),Windows_NT)
ANIM_BIN := smoke/anim.exe
else
ANIM_BIN := smoke/anim
endif

#NOTE: the SDL2 gamepad/keyboard verification game; SDL2 and SDL2_ttf come
#NOTE: from $(PNGROOT) (~/usr), and the two runtime DLLs must sit next to
#NOTE: the exe for it to start when launched from elsewhere.
PAD_SRC := smoke/pad.c
ifeq ($(OS),Windows_NT)
PAD_BIN := smoke/pad.exe
else
PAD_BIN := smoke/pad
endif

all: $(BIN) $(HOOK_DLL)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) $(OBJ) -o $@ $(LDFLAGS) $(LDLIBS)

obj/hook/%.o: $(HOOK_DIR)/%.c
	@mkdir -p obj/hook
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(HOOK_DLL): $(HOOK_DLL_OBJ) $(HOOK_PE_OBJ)
	$(CC) $(CFLAGS) $(HOOK_DLL_OBJ) $(HOOK_PE_OBJ) -o $@ -shared -luser32 -lkernel32 -lpsapi

hook: $(HOOK_DLL)

test: $(patsubst %,%-test,$(TESTS))

tst/%-test: obj/tst/%.o $(TEST_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS)
	./$@

#NOTE: its own desktop name: an MCP client's live server may hold 'wintest'.
smoke: $(SMOKE_BIN) $(BIN)
	./$(SMOKE_BIN) -e ./$(BIN) -d smoke$$RANDOM

$(SMOKE_BIN): $(SMOKE_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $<

anim: $(ANIM_BIN)

$(ANIM_BIN): $(ANIM_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< -lgdi32 -luser32

pad: $(PAD_BIN)

#NOTE: the input leg of the graphics tests: the SDL probe is launched with
#NOTE --log=, driven through every input primitive, and the run fails if the
#NOTE pixels do not change or a sent message is missing from the probe's log.
smoke-input: $(SMOKE_BIN) $(BIN) smoke/gfx/sdlinput.exe
	./$(SMOKE_BIN) -e ./$(BIN) -d smokein$$RANDOM \
	    -a ./smoke/gfx/sdlinput.exe -i \
	    --app-log=$(CURDIR)/smoke/gfx/sdlinput.log

#NOTE: the hook leg of the input tests: the poll probe reads raw mouse deltas and
#NOTE polled key state, handles no posted message at all, and so can only move its
#NOTE pixels if the input arrived through the hook. It is also the negative
#NOTE control for mode 1 and for a launch with hook: 0.
$(HOOK_PROBE): $(HOOK_PROBE_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< -lgdi32 -luser32 -lshell32

poll: $(HOOK_PROBE)

#NOTE: the input hook leg: wintest injects into the probe it launches, drives it
#NOTE with keys and mouse moves, and checks both directions — that hooked input
#NOTE moves the probe's pixels, and that mode 1 / hook: 0 leave it alone.
smoke-hook: $(SMOKE_BIN) $(BIN) $(HOOK_DLL) $(HOOK_PROBE)
	./$(SMOKE_BIN) -e ./$(BIN) -d smokehk$$RANDOM \
	    -a ./$(HOOK_PROBE) --check-hook \
	    --app-log=$(CURDIR)/$(HOOK_PROBE:.exe=.log)

$(PAD_BIN): $(PAD_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -I$(PNGROOT)/include -o $@ $< \
	    -L$(PNGROOT)/lib -lSDL2 -lSDL2_ttf -lm
	cp $(PNGROOT)/bin/SDL2.dll $(PNGROOT)/bin/SDL2_ttf.dll smoke/

#NOTE: the gamepad-synthesis probe (Part 3): WinRT + XInput + SDL checks.
VPAD_SRC := smoke/gfx/vpad.c
VPAD_BIN := smoke/gfx/vpad.exe

vpad: $(VPAD_BIN)

$(VPAD_BIN): $(VPAD_SRC)
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -I$(PNGROOT)/include -o $@ $< \
	    -L$(PNGROOT)/lib -lSDL2 -lole32

#NOTE: the graphics-capture probes (Part 4): one animated window each,
#NOTE: rendering with Direct2D, Direct3D 11, OpenGL, Vulkan and a Media
#NOTE: Foundation video decoder, so wintest's capture can prove it sees
#NOTE: live frames from every renderer.
#NOTE: the Vulkan probe needs the SDK's headers + vulkan-1.lib; the SDK
#NOTE: installer pins its location in the VULKAN_SDK environment variable.
VKS := $(subst \,/,$(VULKAN_SDK))
FFMPEG := $(PNGROOT)/bin/ffmpeg.exe
GFX_SRC := smoke/gfx/d2d.c smoke/gfx/d3d11.c smoke/gfx/gl.c \
	smoke/gfx/vk.c smoke/gfx/vid.c smoke/gfx/sdlinput.c
ifeq ($(OS),Windows_NT)
GFX_BINS := $(GFX_SRC:.c=.exe)
else
GFX_BINS := $(GFX_SRC:.c=)
endif

gfx: $(GFX_BINS) smoke/gfx/clip.mp4

smoke/gfx/d2d.exe: smoke/gfx/d2d.c
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< -ld2d1 -ldxgi -lgdi32 -luser32 -lm

smoke/gfx/d3d11.exe: smoke/gfx/d3d11.c
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< -ld3d11 -ldxgi -lgdi32 -luser32 -lm

smoke/gfx/gl.exe: smoke/gfx/gl.c
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< -lopengl32 -lgdi32 -luser32

smoke/gfx/vk.exe: smoke/gfx/vk.c
	@mkdir -p smoke/gfx
ifneq ($(VKS),)
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -I$(VKS)/Include -I$(PNGROOT)/include \
	    -o $@ $< -L$(VKS)/Lib -lvulkan-1 -L$(PNGROOT)/lib -lSDL2
	cp $(PNGROOT)/bin/SDL2.dll smoke/gfx/
else
	@echo "smoke/gfx/vk: VULKAN_SDK is not set; install the Vulkan SDK" >&2
	@exit 1
endif

smoke/gfx/vid.exe: smoke/gfx/vid.c
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< \
	    -lmfplat -lmfreadwrite -lmfuuid -luuid -lole32 -lgdi32 -luser32

#NOTE: the SDL input probe: an SDL2 window whose drawing is driven by keyboard
#NOTE and mouse input, logging every message it receives. It is the input half
#NOTE of the graphics tests — the other probes render and ignore input.
smoke/gfx/sdlinput.exe: smoke/gfx/sdlinput.c
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -I$(PNGROOT)/include -o $@ $< \
	    -L$(PNGROOT)/lib -lSDL2 -lm
	cp $(PNGROOT)/bin/SDL2.dll smoke/gfx/

#NOTE: the test clip for the video probe: 10 s of ffmpeg's testsrc2 pattern
#NOTE: at the probe's native size, H.264 so the reader exercises a real
#NOTE: decoder. Generated on demand; never committed (see .gitignore).
smoke/gfx/clip.mp4:
	@test -x "$(FFMPEG)" || { echo "smoke/gfx/clip.mp4: no ffmpeg at $(FFMPEG)" >&2; exit 1; }
	"$(FFMPEG)" -hide_banner -loglevel error -y -f lavfi \
	    -i testsrc2=size=640x480:rate=30 -t 10 -c:v libx264 \
	    -pix_fmt yuv420p -movflags +faststart $@

#NOTE: the message-conformance probe: a window of one control per kind, logging
#NOTE: every message it and its children receive, decoded and checked against
#NOTE: the coordinate space and intent a synthesized message must have. It has
#NOTE: its own makefile (it needs -mwindows and comctl32), so recurse.
MSGLOG_DIR := smoke/msglog
MSGLOG_BIN := $(MSGLOG_DIR)/msglog.exe

msglog:
	$(MAKE) -C $(MSGLOG_DIR)

#NOTE: the window that never answers: a target whose thread stops pumping, so
#NOTE the bounded capture, the UIA refusal, the job deadline and the idle reaper
#NOTE can all be checked against something that will not cooperate.
HANGWIN_DIR := smoke/hangwin
HANGWIN_BIN := $(HANGWIN_DIR)/hangwin.exe

hangwin:
	$(MAKE) -C $(HANGWIN_DIR)

#NOTE: the standard-dialog probe pair: dialogsmoke.exe opens the Win32 common
#NOTE dialogs (save/open/color/font/message) one modal at a time and records what
#NOTE each returned; drv.exe spawns wintest, drives every dialog through the
#NOTE full interacting tool surface and checks the recorded result matches.
DLG_DIR := smoke/dialogs
DLG_APP := $(DLG_DIR)/dialogsmoke.exe
DLG_DRV := $(DLG_DIR)/drv.exe

dialogs:
	$(MAKE) -C $(DLG_DIR)

smoke-dialogs: dialogs $(BIN)
	./$(DLG_DRV) -e ./$(BIN) -a ./$(DLG_APP) -d dlgsmk$$RANDOM

#NOTE: the tiny window a launch is aimed at when the point is the window itself:
#NOTE one top-level window, no children, a title and a class to find. tst/
#NOTE test_launch.c names smoke/huewin.exe, and the idle-reaper and tree checks
#NOTE are hand-run against it.
HUEWIN_DIR := smoke/huewin
HUEWIN_BIN := $(HUEWIN_DIR)/huewin.exe

#NOTE: the output-capture probe: writes known lines to stdout/stderr and can
# hold, flood or crash on purpose (get_output/grep_output verification).
ECHO_SRC := smoke/echo.c
ifeq ($(OS),Windows_NT)
ECHO_BIN := smoke/echo.exe
else
ECHO_BIN := smoke/echo
endif

#NOTE: the backtrace probe: a window that crashes on purpose, deep inside a
#NOTE call chain, so the debug tool's backtrace/frame/print actions have real
#NOTE frames and locals to walk. The only smoke target NOT built with $(OPT) —
#NOTE its rule pins -O0 -g so every frame and local survives for gdb.
CRASH_SRC := smoke/crash.c
ifeq ($(OS),Windows_NT)
CRASH_BIN := smoke/crash.exe
else
CRASH_BIN := smoke/crash
endif

huewin:
	$(MAKE) -C $(HUEWIN_DIR)

#NOTE: the output-capture probe (standalone Win32+libc like anim: no mcpc, no
# libpng). Launched through wintest it has no window, so launch times out and
# the app keeps running — exactly the state get_output polls.
$(ECHO_BIN): $(ECHO_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< -lgdi32

echo: $(ECHO_BIN)

crash: $(CRASH_BIN)

#NOTE: -O0 -g on purpose: every call in the crash chain keeps its frame and
#NOTE every local stays on the stack and printable — that is what the debug
#NOTE tool's backtrace/frame/print actions walk. Do not fold into $(OPT).
$(CRASH_BIN): $(CRASH_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) -O0 -g $(STDIO) -o $@ $< -lgdi32 -luser32

obj/src/%.o: src/%.c
	@mkdir -p obj/src
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

obj/mcpc/%.o: $(MCPC_ROOT)/src/%.c
	@mkdir -p obj/mcpc
	$(CC) $(CPPFLAGS) $(CSTD) $(OPT) -MMD -MP -c $< -o $@

obj/tst/%.o: tst/%.c
	@mkdir -p obj/tst
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

#NOTE: the release build: no debug info, no symbols, and nothing in the binary
#NOTE that is not code or data — the asserts in mcpc's anydata.c and server.c
#NOTE compiled out with NDEBUG, no .ident, no async unwind tables, no alignment
#NOTE padding, and the unreferenced functions dropped by --gc-sections. Numbers
#NOTE measured on this toolchain: exe dev (-O2 -g) 3.66 MiB, -O2 -s alone 1.55,
#NOTE this 1.48; hook DLL dev 136 KiB, this 28.5. --gc-sections once bloated
#NOTE this link 2x — every function in a PE section of its own, up to 511 bytes
#NOTE of file padding each, far more than the code it dropped — but on the
#NOTE current tree it drops ~45 KiB, so it stays. LTO is not an option: this
#NOTE gcc is configured without it. -Os instead of -O2 is 4.3% smaller still
#NOTE (1.42): pass REL_OPT="-Os ..." for that.
REL_OPT ?= -O2 -s -DNDEBUG -fno-ident -fno-asynchronous-unwind-tables \
	   -falign-functions=1 -falign-loops=1 -falign-jumps=1 \
	   -ffunction-sections -Wl,--gc-sections

release:
	$(MAKE) clean
	$(MAKE) OPT="$(REL_OPT)" $(BIN) $(HOOK_DLL)
	@echo "$(BIN) + $(HOOK_DLL): release build ($(REL_OPT))"
	@echo "objects stay release-built: 'make clean && make' for a dev build"

#NOTE: the distribution packages. The binaries one: the release build plus the
#NOTE hook DLL — next to the exe, the first place wintest looks for it — the
#NOTE two documents, the VERSION file, and the linked-in libraries' license
#NOTE notices for full attribution: mcpc's as LICENSE.mcpc and the mjson
#NOTE module's Cesanta notice as LICENSE.mcpc.mjson (they live in mcpc/license/,
#NOTE not at mcpc/LICENSE; mcpc is linked statically, so its MIT terms ship with
#NOTE it). The source one is a git archive of the v$(VERSION) tag. Packaging is
#NOTE a release act, so package-guard runs first and refuses unless the tree
#NOTE matches HEAD and HEAD carries that tag: the binaries are built from the
#NOTE tree and the source ships from the tag, and without the gate the two
#NOTE could disagree. Both are plain .tgz tagged _win64 because the binaries
#NOTE are Windows x64 and _src for the tree; git gzips the source one itself,
#NOTE the binaries one with the recipe shell's own tar — BusyBox's gzips fine.
#NOTE Staging is rebuilt every time, so neither package carries a stale file.
PKG_DIR := dist
PKG_TGZ := $(PKG_DIR)/wintest-$(VERSION)_win64.tgz
PKG_SRCDIR := $(PKG_DIR)/wintest-$(VERSION)_src
PKG_SRCTGZ := $(PKG_DIR)/wintest-$(VERSION)_src.tgz

#NOTE: the gate, as a prerequisite so a failed check costs no build: uncommitted
#NOTE changes to tracked files (untracked files are none of the packages'
#NOTE business), then HEAD not tagged exactly v$(VERSION).
.PHONY: package-guard
package-guard:
	@test -z "$$(git status --porcelain --untracked-files=no)" || { \
		echo "package: working tree differs from HEAD — commit first" >&2; exit 1; }
	@test "$$(git describe --exact-match --tags 2>/dev/null)" = "v$(VERSION)" || { \
		echo "package: HEAD is not tagged v$(VERSION) — tag the release commit: git tag -a v$(VERSION)" >&2; exit 1; }

package: package-guard release
	@rm -rf $(PKG_DIR)/wintest-$(VERSION) $(PKG_TGZ)
	@mkdir -p $(PKG_DIR)/wintest-$(VERSION)
	cp $(BIN) $(HOOK_DLL) README.md LICENSE VERSION $(PKG_DIR)/wintest-$(VERSION)/
	cp $(MCPC_ROOT)/license/LICENSE.txt $(PKG_DIR)/wintest-$(VERSION)/LICENSE.mcpc
	cp $(MCPC_ROOT)/license/LICENSE-mjson.txt $(PKG_DIR)/wintest-$(VERSION)/LICENSE.mcpc.mjson
	cd $(PKG_DIR) && tar -czf $(notdir $(PKG_TGZ)) wintest-$(VERSION)
	@rm -rf $(PKG_SRCDIR) $(PKG_SRCTGZ)
	git archive --format=tgz --prefix=$(notdir $(PKG_SRCDIR))/ -o $(PKG_SRCTGZ) v$(VERSION)
	@ls -la $(PKG_TGZ) $(PKG_SRCTGZ)

#NOTE: the build-flag benchmark: this one probe, compiled three ways — natural
#NOTE alignment at -O2, the release alignment flags (-falign-functions/loops/
#NOTE jumps=1) at -O2, and -Os — each running the same fixed workloads, so the
#NOTE two open questions get numbers from this toolchain: does 1-byte alignment
#NOTE cost front-end speed, and what does -Os cost beyond size? The workloads
#NOTE are code shapes wintest is full of (small functions behind a table and a
#NOTE switch, wide-string scans, a pointer chase, coordinate packing); they are
#NOTE not wintest's own code, so read the table as the flags' effect on those
#NOTE shapes. All three builds carry -DNDEBUG: the benchmark compares flags,
#NOTE not assert overhead.
BENCH_SRC := bench/bench.c
BENCH_BINS := bench/bench-align.exe bench/bench-align1.exe bench/bench-os.exe

bench/bench-align.exe: $(BENCH_SRC)
	@mkdir -p bench
	$(CC) $(CSTD) $(WARN) -O2 -DNDEBUG -DBENCH_VARIANT='"-O2, natural alignment"' -o $@ $<

bench/bench-align1.exe: $(BENCH_SRC)
	@mkdir -p bench
	$(CC) $(CSTD) $(WARN) -O2 -DNDEBUG -falign-functions=1 -falign-loops=1 -falign-jumps=1 \
	    -DBENCH_VARIANT='"-O2, alignment 1 (the release flags)"' -o $@ $<

bench/bench-os.exe: $(BENCH_SRC)
	@mkdir -p bench
	$(CC) $(CSTD) $(WARN) -Os -DNDEBUG -DBENCH_VARIANT='"-Os, natural alignment"' -o $@ $<

bench: $(BENCH_BINS)
	./bench/bench-align.exe
	./bench/bench-align1.exe
	./bench/bench-os.exe

#NOTE: everything a build leaves behind, including the probes built by their own
#NOTE makefiles and the SDL2 runtime DLLs the pad and vk recipes copy next to
#NOTE their exes (those two are the only things that keep a probe runnable from
#NOTE another directory, and they are regenerable). The package tarball and its
#NOTE staging directory go by name, so a package kept under another name — the
#NOTE user's copy — survives clean.
clean:
	rm -rf obj $(BIN) $(HOOK_DLL) $(TESTS) $(patsubst %,%-test,$(TESTS)) $(SMOKE_BIN) $(ANIM_BIN) \
	    $(PAD_BIN) $(VPAD_BIN) $(GFX_BINS) $(MSGLOG_BIN) $(HANGWIN_BIN) $(HUEWIN_BIN) $(ECHO_BIN) \
	    $(CRASH_BIN) $(DLG_APP) $(DLG_DRV) $(BENCH_BINS) \
	    $(PKG_DIR)/wintest-$(VERSION) $(PKG_TGZ) \
	    $(PKG_SRCDIR) $(PKG_SRCTGZ) \
	    $(HOOK_PROBE) smoke/gfx/clip.mp4 smoke/gfx/sdlinput.log smoke/*.dll smoke/gfx/*.dll

help:
	@echo "wintest targets:"
	@echo "  all      build $(BIN) and $(HOOK_DLL) (dev, -O2 -g)"
	@echo "  test     build and run every tst/test*.c unit test"
	@echo "  smoke    build and run the interactive end-to-end smoke driver"
	@echo "  smoke-input  the same, plus the input leg against the SDL probe (smoke/gfx/sdlinput.exe)"
	@echo "  smoke-hook   the same, plus the hook leg against the poll probe ($(HOOK_PROBE))"
	@echo "  smoke-dialogs  drive every standard Win32 dialog through the full tool surface"
	@echo "  dialogs      build $(DLG_APP) + $(DLG_DRV), the dialog smoke probe pair"
	@echo "  hook     build $(HOOK_DLL) alone"
	@echo "  poll     build $(HOOK_PROBE), the raw-input/polling probe the hook leg drives"
	@echo "  anim     build smoke/$(notdir $(ANIM_BIN)), an animating test target"
	@echo "  msglog   build $(MSGLOG_BIN), the message-conformance probe"
	@echo "  hangwin   build $(HANGWIN_BIN), the window that never answers"
	@echo "  huewin    build $(HUEWIN_BIN), the tiny window a launch is aimed at"
	@echo "  echo      build smoke/$(notdir $(ECHO_BIN)), the stdout/stderr capture probe"
	@echo "  crash     build smoke/$(notdir $(CRASH_BIN)), the deliberate-crash probe for backtrace testing"
	@echo "  pad      build smoke/$(notdir $(PAD_BIN)), the SDL2 gamepad game"
	@echo "  gfx      build the smoke/gfx capture probes (d2d d3d11 gl vk vid)"
	@echo "  vpad     build smoke/gfx/$(notdir $(VPAD_BIN)), the gamepad probe"
	@echo "  release  size-optimized rebuild of $(BIN) and $(HOOK_DLL)"
	@echo "  package  release binaries and the v$(VERSION)-tagged source, packed as dist/wintest-$(VERSION)_win64.tgz and _src.tgz"
	@echo "  bench    build-flag benchmark: alignment and -Os, measured on this box"
	@echo "  clean    remove objects and binaries"
	@echo "  help     this message"

#NOTE: every generated dependency file, the tests' included: obj/tst/%.o is
#NOTE compiled with -MMD like the rest, and without obj/tst/*.d a src/wintest.h
#NOTE edit relinked the test binaries against stale objects — make test could
#NOTE pass on a build that did not contain the change. A wildcard, because the
#NOTE list is not known until the first build has run.
-include $(DEP) $(wildcard obj/tst/*.d)

.PHONY: all test smoke smoke-input smoke-hook smoke-dialogs hook poll anim pad gfx vpad msglog \
	hangwin dialogs huewin echo crash release package package-guard bench clean help
