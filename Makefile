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
CPPFLAGS += -DMCPC_NO_NET -DMCPC_C23PTCH_KW1 -DMCPC_C23PTCH_CKD1
CPPFLAGS += -DMCPC_C23PTCH_UCHAR1 -DMCPC_C23GIVUP_FIXENUM -Dis_win -Dis_mingw
CPPFLAGS += -I$(PNGROOT)/include
CFLAGS += $(CSTD) $(WARN) $(OPT)

#NOTE: the .a archives are named explicitly: plain -lpng16 -lz would pull the
#NOTE: libpng16-16.dll import library and leave a DLL dependency behind.
LDLIBS := $(PNGROOT)/lib/libpng16.a $(PNGROOT)/lib/libz.a
LDLIBS += -lgdi32 -luser32 -luiautomationcore -lole32 -loleaut32 -ldwmapi

ifeq ($(OS),Windows_NT)
BIN := wintest.exe
else
BIN := wintest
endif

SRC := src/main.c src/desktop.c src/winops.c src/input.c src/scale.c \
	src/capture.c src/text.c src/rec.c src/tools.c

#NOTE: the mcpc translation units we link statically — the full set minus the
#NOTE: networking ones (net/http/httpd), excluded by MCPC_NO_NET anyway.
MCPC_MODS := alloc log errcode anydata tool rsc prmpt server retbuf frame \
	proto ctx hmac jsonutil random ucbr complt serlz mjson

OBJ := $(patsubst src/%.c,obj/src/%.o,$(SRC))
OBJ += $(patsubst %,obj/mcpc/%.o,$(MCPC_MODS))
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

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(CFLAGS) $(OBJ) -o $@ $(LDFLAGS) $(LDLIBS)

test: $(patsubst %,%-test,$(TESTS))

tst/%-test: obj/tst/%.o $(TEST_OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS)
	./$@

#NOTE: its own desktop name: an MCP client's live server may hold 'wintest'.
smoke: $(SMOKE_BIN) $(BIN)
	./$(SMOKE_BIN) -e ./$(BIN) -d smoke$$RANDOM

$(SMOKE_BIN): $(SMOKE_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) $(OPT) -o $@ $<

anim: $(ANIM_BIN)

$(ANIM_BIN): $(ANIM_SRC)
	@mkdir -p smoke
	$(CC) $(CSTD) $(WARN) $(OPT) -o $@ $< -lgdi32 -luser32

obj/src/%.o: src/%.c
	@mkdir -p obj/src
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

obj/mcpc/%.o: $(MCPC_ROOT)/src/%.c
	@mkdir -p obj/mcpc
	$(CC) $(CPPFLAGS) $(CSTD) $(OPT) -MMD -MP -c $< -o $@

obj/tst/%.o: tst/%.c
	@mkdir -p obj/tst
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

release:
	$(MAKE) clean
	$(MAKE) OPT="-O2 -s" $(BIN)

clean:
	rm -rf obj $(BIN) $(TESTS) $(patsubst %,%-test,$(TESTS)) $(SMOKE_BIN) $(ANIM_BIN)

help:
	@echo "wintest targets:"
	@echo "  all      build $(BIN) (dev, -O2 -g)"
	@echo "  test     build and run every tst/test*.c unit test"
	@echo "  smoke    build and run the interactive end-to-end smoke driver"
	@echo "  anim     build smoke/$(notdir $(ANIM_BIN)), an animating test target"
	@echo "  release  size-optimized rebuild of $(BIN)"
	@echo "  clean    remove objects and binaries"
	@echo "  help     this message"

-include $(DEP)

.PHONY: all test smoke anim release clean help
