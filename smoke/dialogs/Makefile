# dialogsmoke — standard-dialog smoke test (two single-file tools, slim makefile)
#
# dialogsmoke.exe opens each Win32 common dialog so wintest can drive it;
# drv.exe spawns wintest, drives every dialog through the interacting tool
# surface, and checks the recorded RESULT lines. See dialogsmoke.c / drv.c.

CC		?= gcc
DEBUG		?= 0

CFLAGS		+= -std=gnu11 -Wall -Wextra
LDLIBS		+= -lcomdlg32 -lcomctl32 -luser32 -lshell32

ifeq ($(DEBUG),1)
CFLAGS		+= -g -Og
else
CFLAGS		+= -O2
endif

ifeq ($(OS),Windows_NT)
all: dialogsmoke.exe drv.exe
else
$(error this probe needs windows.h; build it on Windows with mingw)
endif

dialogsmoke.exe: dialogsmoke.c
	$(CC) $(CFLAGS) -o $@ dialogsmoke.c $(LDLIBS)

drv.exe: drv.c
	$(CC) $(CFLAGS) -o $@ drv.c -luser32

clean:
	-rm -f dialogsmoke.exe drv.exe

help:
	@echo "targets: all (build dialogsmoke.exe + drv.exe), clean, help"

.PHONY: all clean help
