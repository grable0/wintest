// Unit tests for the CreateProcess command-line builder (desktop.c): the
// UTF-16 string must be null-terminated, path slashes normalized, args
// quoted without touching slashes inside them.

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

int
main (void)
{
	test_termination_and_path ();
	test_quoting ();
	if (fails) {
		fprintf (stderr, "test_launch: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_launch: OK\n");
	return 0;
}
