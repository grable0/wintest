// Unit tests for the launch path's pure builders (desktop.c): the CreateProcess
// command line (the UTF-16 string must be null-terminated, path slashes
// normalized, args quoted without touching slashes inside them), the si.lpDesktop
// string (station-qualified, bare-name fallback, truncation). Tree membership is
// attributed by job object (see desktop.c), which needs no pure builder to test.

#include "wintest.h"

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

static int fails;

#define CHECK(cond)								\
	do {									\
		if (!(cond)) {							\
			fprintf (stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);	\
			fails++;							\
		}								\
	} while (0)

static void
test_termination_and_path (void)
{
	wchar_t* cmd = wintest_launch_cmdline ("smoke/huewin.exe", NULL, 0);
	CHECK (cmd != NULL);
	if (cmd) {
		CHECK (wcscmp (cmd, L"smoke\\huewin.exe") == 0);
		free (cmd);
	}
	wchar_t* cmd2 = wintest_launch_cmdline ("C:\\tools\\app.exe", NULL, 0);
	CHECK (cmd2 != NULL);
	if (cmd2) {
		CHECK (wcscmp (cmd2, L"C:\\tools\\app.exe") == 0);
		free (cmd2);
	}
}

static void
test_quoting (void)
{
	const char* args[] = { "x/y", "a b" };
	wchar_t* cmd = wintest_launch_cmdline ("C:/Program Files/App/app.exe", args, 2);
	CHECK (cmd != NULL);
	if (cmd)
		CHECK (wcscmp (cmd, L"\"C:\\Program Files\\App\\app.exe\" x/y \"a b\"") == 0);
	free (cmd);

	const char* qargs[] = { "q\"r", "" };
	wchar_t* cmd2 = wintest_launch_cmdline ("smoke/app.exe", qargs, 2);
	CHECK (cmd2 != NULL);
	if (cmd2)
		CHECK (wcscmp (cmd2, L"smoke\\app.exe \"q\\\"r\" \"\"") == 0);
	free (cmd2);
}

//NOTE: si.lpDesktop is station-qualified ("<station>\<desktop>") so the child
//NOTE: cannot resolve the name against another station; the bare name is the
//NOTE: fallback when the station name is unavailable.
static void
test_lpdesktop (void)
{
	wchar_t buf[160];
	CHECK (wintest_make_lpdesktop (buf, 160, L"WinSta0", L"wintest-1234") == 0);
	CHECK (wcscmp (buf, L"WinSta0\\wintest-1234") == 0);
	//NOTE: no station name: the bare desktop name.
	CHECK (wintest_make_lpdesktop (buf, 160, NULL, L"wintest-1234") == 0);
	CHECK (wcscmp (buf, L"wintest-1234") == 0);
	CHECK (wintest_make_lpdesktop (buf, 160, L"", L"wintest-1234") == 0);
	CHECK (wcscmp (buf, L"wintest-1234") == 0);
	//NOTE: does not fit: refused, dst untouched.
	wchar_t small[8];
	small[0] = L'X';
	CHECK (wintest_make_lpdesktop (small, 8, L"WinSta0", L"wintest-1234") == -1);
	CHECK (small[0] == L'X');
	//NOTE: the boundary is need == cap: 7 station + 1 separator + 12 name + 1
	//NOTE: NUL, so cap 21 writes all of it and cap 20 refuses.
	wchar_t exact[21];
	CHECK (wintest_make_lpdesktop (exact, 21, L"WinSta0", L"wintest-1234") == 0);
	CHECK (wcscmp (exact, L"WinSta0\\wintest-1234") == 0);
	wchar_t just_over[20];
	just_over[0] = L'X';
	CHECK (wintest_make_lpdesktop (just_over, 20, L"WinSta0", L"wintest-1234") == -1);
	CHECK (just_over[0] == L'X');
}

int
main (void)
{
	test_termination_and_path ();
	test_quoting ();
	test_lpdesktop ();
	if (fails) {
		fprintf (stderr, "test_launch: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_launch: OK\n");
	return 0;
}
