# msglog — message-conformance probe (single-file tool, slim makefile)

CC		?= gcc
DEBUG		?= 0

CFLAGS		+= -std=gnu11 -Wall -Wextra
LDLIBS		+= -lgdi32 -luser32 -lcomctl32

ifeq ($(DEBUG),1)
CFLAGS		+= -g -Og
else
CFLAGS		+= -Ofast
endif

ifeq ($(OS),Windows_NT)
TARGET		= msglog.exe
CFLAGS		+= -mwindows
else
$(error this probe needs windows.h; build it on Windows with mingw)
endif

all: $(TARGET)

$(TARGET): msglog.c
	$(CC) $(CFLAGS) -o $@ msglog.c $(LDLIBS)

clean:
	-rm -f $(TARGET)

help:
	@printf 'targets:\n'
	@printf '  all    build %s\n' "$(TARGET)"
	@printf '  clean  remove build output\n'
	@printf '  help   this table\n'
