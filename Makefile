# wintest — an MCP server that launches Windows applications on a private
# desktop and drives them with synthesized input and PrintWindow captures.
#
# Single application: our sources in src/ linked statically against the
# in-tree mcpc protocol library (mcpc/src/*.c, stdio transport only, so no
# ws2_32) and against the system libpng16/zlib (located via pkg-config) for
# PNG encoding.

CC ?= cc
CSTD := -std=gnu11
WARN := -Wall -Wextra
OPT := -O2 -g

EXE := $(if $(filter Windows_NT,$(OS)),.exe,)

MCPC_ROOT := mcpc

# Third-party library roots. pkg-config is the only locator: its .pc files say
# where libpng, zlib and SDL2 live. Nothing is guessed — if pkg-config cannot
# find a library, the build that needs it stops with instructions. Point it at a
# shell that knows the tree (PKG_CONFIG_PATH=<dir>/lib/pkgconfig) or hand the
# root over directly, e.g.  make PNGROOT=C:/libs/png ZLIBROOT=C:/libs/zlib
PKG_CONFIG ?= pkg-config
PNGROOT  ?= $(shell $(PKG_CONFIG) --variable=prefix libpng 2>/dev/null)
ZLIBROOT ?= $(shell $(PKG_CONFIG) --variable=prefix zlib 2>/dev/null)
SDLROOT  ?= $(shell $(PKG_CONFIG) --variable=prefix sdl2 2>/dev/null)
FFMPEG   ?= ffmpeg

#NOTE: fail loudly, never compile against an empty root (-I/include, /lib/...).
#libpng and zlib are needed by anything linking src/; SDL2 only by the SDL probes.
define need-root
	@test -n "$(strip $(2))" || { echo "$(1) not found by pkg-config — set PKG_CONFIG_PATH to its lib/pkgconfig dir, or pass $(3)=<prefix>" >&2; exit 1; }
endef

#NOTE: a prerequisite, not a parse-time $(error): clean and help must still run
#when the libs are missing. Defined before `all`, so pin the default goal.
.PHONY: libcheck
libcheck:
	$(call need-root,libpng,$(PNGROOT),PNGROOT)
	$(call need-root,zlib,$(ZLIBROOT),ZLIBROOT)

.DEFAULT_GOAL := all

#NOTE: MCPC_C23PTCH_* keep mcpc's C23-preferred headers on a C11 floor and also
#NOTE: affect the mcpc headers our TUs include; is_win/is_mingw pick platform branches.
CPPFLAGS += -Isrc -I$(MCPC_ROOT) -I$(MCPC_ROOT)/src
CPPFLAGS += -Ihook
CPPFLAGS += -DMCPC_NO_NET -DMCPC_C23PTCH_KW1 -DMCPC_C23PTCH_CKD1
CPPFLAGS += -DMCPC_C23PTCH_UCHAR1 -DMCPC_C23GIVUP_FIXENUM -Dis_win -Dis_mingw
#NOTE: png.h lives in include/ or in include/libpng16/, depending on the install.
PNG_CFLAGS := -I$(PNGROOT)/include \
    $(if $(wildcard $(PNGROOT)/include/libpng16/png.h),-I$(PNGROOT)/include/libpng16)
CPPFLAGS += $(PNG_CFLAGS)
#NOTE: the CRT's printf family instead of mingw's ANSI stdio (smaller); gcc's
#NOTE: format checker then stops accepting %z, so tools.c prints size_t as %llu.
STDIO := -D__USE_MINGW_ANSI_STDIO=0
CPPFLAGS += $(STDIO)
CFLAGS += $(CSTD) $(WARN) $(OPT)

#NOTE: the .a archives are named explicitly: plain -lpng16 -lz would take the
#NOTE: import library and leave a DLL dependency behind; a release is two files.
LDLIBS := $(PNGROOT)/lib/libpng16.a $(ZLIBROOT)/lib/libz.a
LDLIBS += -lgdi32 -luser32 -luiautomationcore -lole32 -loleaut32 -ldwmapi -lpsapi

BIN := wintest$(EXE)

VERSION := $(strip $(file < VERSION))

#NOTE: 64-bit only: a 32-bit target is skipped at launch and driven by messages.
HOOK_DIR := hook
HOOK_DLL := $(HOOK_DIR)/wintest_hook.dll
HOOK_PE_OBJ := obj/hook/hookpe.o
HOOK_DLL_OBJ := obj/hook/wintest_hook.o

HOOK_PROBE_SRC := smoke/poll/poll.c
HOOK_PROBE := smoke/poll/poll.exe

SRC := src/main.c src/desktop.c src/winops.c src/input.c src/hook.c src/scale.c \
	src/capture.c src/text.c src/audio.c src/rec.c src/output.c src/debug.c src/tools.c

MCPC_MODS := alloc log errcode anydata tool rsc prmpt server retbuf frame \
	proto ctx hmac jsonutil random ucbr complt serlz mjson

OBJ := $(patsubst src/%.c,obj/src/%.o,$(SRC))
OBJ += $(patsubst %,obj/mcpc/%.o,$(MCPC_MODS))
OBJ += obj/hook/hookpe.o
DEP := $(OBJ:.o=.d)

TESTS := $(patsubst %.c,%,$(wildcard tst/test*.c))
TEST_OBJS := $(filter-out obj/src/main.o,$(OBJ))

SMOKE_SRC := smoke/smoke.c
SMOKE_BIN := smoke/smoke$(EXE)

ANIM_SRC := smoke/anim.c
ANIM_BIN := smoke/anim$(EXE)

PAD_SRC := smoke/pad.c
PAD_BIN := smoke/pad$(EXE)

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

smoke-input: $(SMOKE_BIN) $(BIN) smoke/gfx/sdlinput.exe
	./$(SMOKE_BIN) -e ./$(BIN) -d smokein$$RANDOM \
	    -a ./smoke/gfx/sdlinput.exe -i \
	    --app-log=$(CURDIR)/smoke/gfx/sdlinput.log

$(HOOK_PROBE): $(HOOK_PROBE_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< -lgdi32 -luser32 -lshell32

poll: $(HOOK_PROBE)

smoke-hook: $(SMOKE_BIN) $(BIN) $(HOOK_DLL) $(HOOK_PROBE)
	./$(SMOKE_BIN) -e ./$(BIN) -d smokehk$$RANDOM \
	    -a ./$(HOOK_PROBE) --check-hook \
	    --app-log=$(CURDIR)/$(HOOK_PROBE:.exe=.log)

$(PAD_BIN): $(PAD_SRC) | libcheck
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -I$(SDLROOT)/include -o $@ $< \
	    -L$(SDLROOT)/lib -lSDL2 -lSDL2_ttf -lm
	cp $(SDLROOT)/bin/SDL2.dll $(SDLROOT)/bin/SDL2_ttf.dll smoke/

pad: $(PAD_BIN)

VPAD_SRC := smoke/gfx/vpad.c
VPAD_BIN := smoke/gfx/vpad.exe

vpad: $(VPAD_BIN)

$(VPAD_BIN): $(VPAD_SRC) | libcheck
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -I$(SDLROOT)/include -o $@ $< \
	    -L$(SDLROOT)/lib -lSDL2 -lole32

#NOTE: the Vulkan probe's SDK location comes from the VULKAN_SDK env var.
VKS := $(subst \,/,$(VULKAN_SDK))
GFX_SRC := smoke/gfx/d2d.c smoke/gfx/d3d11.c smoke/gfx/gl.c \
	smoke/gfx/vk.c smoke/gfx/vid.c smoke/gfx/sdlinput.c
GFX_BINS := $(GFX_SRC:.c=$(EXE))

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

smoke/gfx/vk.exe: smoke/gfx/vk.c | libcheck
	@mkdir -p smoke/gfx
ifneq ($(VKS),)
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -I$(VKS)/Include -I$(SDLROOT)/include \
	    -o $@ $< -L$(VKS)/Lib -lvulkan-1 -L$(SDLROOT)/lib -lSDL2
	cp $(SDLROOT)/bin/SDL2.dll smoke/gfx/
else
	@echo "smoke/gfx/vk: VULKAN_SDK is not set; install the Vulkan SDK" >&2
	@exit 1
endif

smoke/gfx/vid.exe: smoke/gfx/vid.c
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< \
	    -lmfplat -lmfreadwrite -lmfuuid -luuid -lole32 -lgdi32 -luser32

smoke/gfx/sdlinput.exe: smoke/gfx/sdlinput.c | libcheck
	@mkdir -p smoke/gfx
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -I$(SDLROOT)/include -o $@ $< \
	    -L$(SDLROOT)/lib -lSDL2 -lm
	cp $(SDLROOT)/bin/SDL2.dll smoke/gfx/

smoke/gfx/clip.mp4:
	@command -v $(FFMPEG) >/dev/null 2>&1 || { echo "smoke/gfx/clip.mp4: no $(FFMPEG) on PATH" >&2; exit 1; }
	"$(FFMPEG)" -hide_banner -loglevel error -y -f lavfi \
	    -i testsrc2=size=640x480:rate=30 -t 10 -c:v libx264 \
	    -pix_fmt yuv420p -movflags +faststart $@

MSGLOG_DIR := smoke/msglog
MSGLOG_BIN := $(MSGLOG_DIR)/msglog.exe

msglog:
	$(MAKE) -C $(MSGLOG_DIR)

HANGWIN_DIR := smoke/hangwin
HANGWIN_BIN := $(HANGWIN_DIR)/hangwin.exe

hangwin:
	$(MAKE) -C $(HANGWIN_DIR)

DLG_DIR := smoke/dialogs
DLG_APP := $(DLG_DIR)/dialogsmoke.exe
DLG_DRV := $(DLG_DIR)/drv.exe

dialogs:
	$(MAKE) -C $(DLG_DIR)

smoke-dialogs: dialogs $(BIN)
	./$(DLG_DRV) -e ./$(BIN) -a ./$(DLG_APP) -d dlgsmk$$RANDOM

HUEWIN_DIR := smoke/huewin
HUEWIN_BIN := $(HUEWIN_DIR)/huewin.exe

huewin:
	$(MAKE) -C $(HUEWIN_DIR)

ECHO_SRC := smoke/echo.c
ECHO_BIN := smoke/echo$(EXE)

CRASH_SRC := smoke/crash.c
CRASH_BIN := smoke/crash$(EXE)

$(ECHO_BIN): $(ECHO_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) $(OPT) $(STDIO) -o $@ $< -lgdi32

echo: $(ECHO_BIN)

crash: $(CRASH_BIN)

#NOTE: -O0 -g on purpose: every frame and local survives for the debug tool's
#NOTE: backtrace/frame/print actions to walk. Do not fold into $(OPT).
$(CRASH_BIN): $(CRASH_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) -O0 -g $(STDIO) -o $@ $< -lgdi32 -luser32

obj/src/%.o: src/%.c | libcheck
	@mkdir -p obj/src
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

obj/mcpc/%.o: $(MCPC_ROOT)/src/%.c | libcheck
	@mkdir -p obj/mcpc
	$(CC) $(CPPFLAGS) $(CSTD) $(OPT) -MMD -MP -c $< -o $@

obj/tst/%.o: tst/%.c | libcheck
	@mkdir -p obj/tst
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

#NOTE: release build: stripped, NDEBUG, no unwind tables or alignment padding,
#NOTE: unreferenced functions dropped. Overridable: REL_OPT="-Os ..." is smaller.
REL_OPT ?= -O2 -s -DNDEBUG -fno-ident -fno-asynchronous-unwind-tables \
	   -falign-functions=1 -falign-loops=1 -falign-jumps=1 \
	   -ffunction-sections -Wl,--gc-sections

release:
	$(MAKE) clean
	$(MAKE) OPT="$(REL_OPT)" $(BIN) $(HOOK_DLL)
	@echo "$(BIN) + $(HOOK_DLL): release build ($(REL_OPT))"
	@echo "objects stay release-built: 'make clean && make' for a dev build"

#NOTE: the binaries package (release build + hook DLL + docs + VERSION + mcpc's
#NOTE: license notices) and the source package (a git archive of the v$(VERSION)
#NOTE: tag). The gate keeps the tree-built binaries and the tagged source in step.
PKG_DIR := dist
PKG_TGZ := $(PKG_DIR)/wintest-$(VERSION)_win64.tgz
PKG_SRCDIR := $(PKG_DIR)/wintest-$(VERSION)_src
PKG_SRCTGZ := $(PKG_DIR)/wintest-$(VERSION)_src.tgz

#NOTE: the gate, as a prerequisite so a failed check costs no build. The
#overwrite check lives in the recipe, after release: the guard must not demand
#FORCE=1 for a plain `make clean`, and a failed build should not have packed
#anything anyway.
.PHONY: package-guard
package-guard:
	@test -z "$$(git status --porcelain --untracked-files=no)" || { \
		echo "package: working tree differs from HEAD — commit first" >&2; exit 1; }
	@test "$$(git describe --exact-match --tags 2>/dev/null)" = "v$(VERSION)" || { \
		echo "package: HEAD is not tagged v$(VERSION) — tag the release commit: git tag -a v$(VERSION)" >&2; exit 1; }

package: package-guard release
	@for f in $(PKG_TGZ) $(PKG_SRCTGZ); do test -e "$$f" || continue; \
		test "$(FORCE)" = 1 && continue; \
		echo "package: $$f already exists — remove it, or re-run with FORCE=1" >&2; exit 1; \
	done
	@rm -rf $(PKG_DIR)/wintest-$(VERSION) $(PKG_TGZ)
	@mkdir -p $(PKG_DIR)/wintest-$(VERSION)
	cp $(BIN) $(HOOK_DLL) README.md LICENSE VERSION $(PKG_DIR)/wintest-$(VERSION)/
	cp $(MCPC_ROOT)/license/LICENSE.txt $(PKG_DIR)/wintest-$(VERSION)/LICENSE.mcpc
	cp $(MCPC_ROOT)/license/LICENSE-mjson.txt $(PKG_DIR)/wintest-$(VERSION)/LICENSE.mcpc.mjson
	cd $(PKG_DIR) && tar -czf $(notdir $(PKG_TGZ)) wintest-$(VERSION)
	@rm -rf $(PKG_SRCDIR) $(PKG_SRCTGZ)
	git archive --format=tgz --prefix=$(notdir $(PKG_SRCDIR))/ -o $(PKG_SRCTGZ) v$(VERSION)
	@ls -la $(PKG_TGZ) $(PKG_SRCTGZ)

#NOTE: the build-flag benchmark; what it measures lives in bench/bench.c.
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

#NOTE: clean removes build products only — the packed .tgz files in dist/ are
#kept (the package rule refuses to overwrite them without FORCE=1); the staging
#dir and the current tgz are rebuilt by `package` itself.
clean:
	rm -rf obj $(BIN) $(HOOK_DLL) $(TESTS) $(patsubst %,%-test,$(TESTS)) $(SMOKE_BIN) $(ANIM_BIN) \
	    $(PAD_BIN) $(VPAD_BIN) $(GFX_BINS) $(MSGLOG_BIN) $(HANGWIN_BIN) $(HUEWIN_BIN) $(ECHO_BIN) \
	    $(CRASH_BIN) $(DLG_APP) $(DLG_DRV) $(BENCH_BINS) \
	    $(HOOK_PROBE) smoke/gfx/clip.mp4 smoke/gfx/sdlinput.log smoke/*.dll smoke/gfx/*.dll

help:
	@echo "wintest targets:"
	@echo "  all      build $(BIN) and $(HOOK_DLL) (dev, -O2 -g)"
	@echo "           needs libpng + zlib via pkg-config (or PNGROOT= / ZLIBROOT=)"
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
	@echo "  hangwin  build $(HANGWIN_BIN), the window that never answers"
	@echo "  huewin   build $(HUEWIN_BIN), the tiny window a launch is aimed at"
	@echo "  echo     build smoke/$(notdir $(ECHO_BIN)), the stdout/stderr capture probe"
	@echo "  crash    build smoke/$(notdir $(CRASH_BIN)), the deliberate-crash probe for backtrace testing"
	@echo "  pad      build smoke/$(notdir $(PAD_BIN)), the SDL2 gamepad game"
	@echo "  gfx      build the smoke/gfx capture probes (d2d d3d11 gl vk vid)"
	@echo "  vpad     build smoke/gfx/$(notdir $(VPAD_BIN)), the gamepad probe"
	@echo "  release  size-optimized rebuild of $(BIN) and $(HOOK_DLL)"
	@echo "  package  release binaries and the v$(VERSION)-tagged source, packed as dist/wintest-$(VERSION)_win64.tgz and _src.tgz"
	@echo "  bench    build-flag benchmark: alignment and -Os, measured on this box"
	@echo "  clean    remove objects and binaries"
	@echo "  help     this message"

#NOTE: the tests' dependency files too, or a src/wintest.h edit relinks stale objects.
-include $(DEP) $(wildcard obj/tst/*.d)

.PHONY: all test smoke smoke-input smoke-hook smoke-dialogs hook poll anim pad gfx vpad msglog \
	hangwin dialogs huewin echo crash release package package-guard libcheck bench clean help
