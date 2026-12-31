//
//	echo — the output-capture probe: known lines on stdout/stderr, then hold,
//	flood or crash on purpose. Launched through wintest it has no window, so
//	launch times out and the app keeps running — the state get_output polls.
//
//usage: echo [--hold] [--flood N] [--crash]
//
//	(default)  a few lines on each stream, then exit 0
//	--hold     the same lines, then stay alive until killed
//	--flood N  N numbered lines on stdout (ring-overflow / grep tests), then exit
//	--crash    one line on each stream, then an access violation (the crash case)
//

#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
echo_lines (void)
{
	printf ("echo: stdout line 1\n");
	printf ("echo: stdout line 2\n");
	fflush (stdout);
	fprintf (stderr, "echo: stderr line 1\n");
	fprintf (stderr, "echo: stderr line 2\n");
	fflush (stderr);
}

int
main (int argc, char** argv)
{
	//NOTE: binary mode so the bytes that reach wintest's pipe are exactly the
	//NOTE bytes written here — no CRLF mapping between probe and capture.
	_setmode (_fileno (stdout), _O_BINARY);
	_setmode (_fileno (stderr), _O_BINARY);

	bool hold = false, crash = false;
	long flood = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp (argv[i], "--hold")) hold = true;
		else if (!strcmp (argv[i], "--crash")) crash = true;
		else if (!strcmp (argv[i], "--flood") && i + 1 < argc) flood = strtol (argv[++i], NULL, 10);
		else { fprintf (stderr, "echo: unknown argument '%s'\n", argv[i]); return 2; }
	}

	if (flood) {
		for (long n = 1; n <= flood; n++)
			printf ("echo: stdout line %ld\n", n);
		fflush (stdout);
		return 0;
	}

	echo_lines ();

	if (crash) {
		//NOTE: the crash case the retention exists for: a null write is an
		//NOTE access violation, and wintest's watch reports the exit code.
		*(volatile int*) 0 = 1;
		return 1;
	}

	if (hold) {
		//NOTE: stay alive until killed: get_output polls a running app, and
		//NOTE the kill ends the capture through the pipe's EOF.
		for (;;) Sleep (1000);
	}
	return 0;
}
