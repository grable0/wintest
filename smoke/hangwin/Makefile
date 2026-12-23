# hangwin — the window that never answers (single-file probe, slim makefile)

CC		?= gcc
DEBUG		?= 0

CFLAGS		+= -std=gnu11 -Wall -Wextra
LDLIBS		+= -lgdi32 -luser32

ifeq ($(DEBUG),1)
CFLAGS		+= -g -Og
else
CFLAGS		+= -Ofast
endif

ifeq ($(OS),Windows_NT)
TARGET		= hangwin.exe
CFLAGS		+= -mwindows
else
$(error this probe needs windows.h; build it on Windows with mingw)
endif

all: $(TARGET)

$(TARGET): hangwin.c
	$(CC) $(CFLAGS) -o $@ hangwin.c $(LDLIBS)

clean:
	-rm -f $(TARGET)

help:
	@printf 'targets:\n'
	@printf '  all    build %s\n' "$(TARGET)"
	@printf '  clean  remove build output\n'
	@printf '  help   this table\n'
