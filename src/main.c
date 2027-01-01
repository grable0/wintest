// wintest process entry: CLI, DPI awareness, binary stdio, the agent desktop
// and the mcpc server wiring. All the machinery lives in the other modules;
// this file only starts it, serves, and cleans up on the way out.

#include "wintest.h"

#include <mcpc/mcpc.h>

#include <fcntl.h>
#include <getopt.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static void
usage (FILE* f)
{
	fputs ("usage: wintest [--scale=FACTOR] [--desktop=NAME] [--gdb=PATH] [--hook=PATH]\n"
	       "\n"
	       "MCP server (stdio) that launches Windows applications on a private\n"
	       "desktop and drives them with synthesized input and PrintWindow\n"
	       "captures.\n"
	       "\n"
	       "  --scale=FACTOR  downscale captures and the coordinate space to\n"
	       "                  FACTOR of real pixels, e.g. 0.5 turns a 2560x1440\n"
	       "                  window into a 1280x720 image; input coordinates\n"
	       "                  are in that same space. Default 1.0.\n"
	       "  --desktop=NAME  the private desktop to run on. Default 'wintest-<pid>',\n"
	       "                  unique per server process: two servers must never share\n"
	       "                  a desktop — they would fight over its foreground and\n"
	       "                  tear down each other's windows on cleanup.\n"
	       "  --gdb=PATH      the gdb a `launch debug:1` attaches (the debug tool's\n"
	       "                  debugger). Default: the WINTEST_GDB_PATH env var, then\n"
	       "                  gdb.exe from PATH — every candidate existence-checked,\n"
	       "                  first hit wins, and --gdb= beats the env var. A path\n"
	       "                  that names no file falls through and the reply says\n"
	       "                  which gdb was used; with no gdb anywhere the app still\n"
	       "                  launches and the reply says debug mode failed.\n"
	       "  --hook=PATH     the hook DLL a launch injects. Default: the\n"
	       "                  WINTEST_HOOK_DLL env var, then wintest_hook.dll beside\n"
	       "                  this exe, then its hook\\ subdirectory — every candidate\n"
	       "                  existence-checked, first hit wins, and --hook= beats the\n"
	       "                  env var. A path that names no file falls through and the\n"
	       "                  reply says which DLL was used; with no DLL anywhere the\n"
	       "                  app still launches, unhooked, and the reply says so.\n"
	       "  -h, --help      this message\n",
	       f);
}


int
main (int argc, char** argv)
{
	//NOTE: argv[0] hygiene: getopt errors then read "wintest: ...".
	{
		const char* slash = strrchr (argv[0], '/');
		const char* back = strrchr (argv[0], '\\');
		if (back && (!slash || back > slash)) argv[0] = (char*) (back + 1);
	}

	static struct option longopts[] = {
		{ "scale",   required_argument, NULL, 's' },
		{ "desktop", required_argument, NULL, 'd' },
		{ "gdb",     required_argument, NULL, 'g' },
		{ "hook",    required_argument, NULL, 'H' },
		{ "help",    no_argument,       NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	int c;
	bool desktop_given = false;
	while ((c = getopt_long (argc, argv, "s:d:g:h", longopts, NULL)) != -1) {
		switch (c) {
			case 'g':
				//NOTE: argv lives as long as the process, so the
				//NOTE pointer is stored as-is (debug.c keeps it).
				wintest_debug_set_gdb (optarg);
				break;
			case 'H':
				//NOTE: argv lives as long as the process, so the
				//NOTE pointer is stored as-is (hook.c keeps it).
				wintest_hook_set_dll (optarg);
				break;
			case 'd': {
				//NOTE: converted first and checked: the limit is on the
				//NOTE *characters* of the name (63, the desktop name's own
				//NOTE limit), while the guard this replaced counted the UTF-8
				//NOTE bytes — so a 30-character CJK name, legal for Windows,
				//NOTE was refused, and a name whose conversion failed would
				//NOTE have gone on as an empty desktop name.
				static wchar_t desktop_buf[64];
				//NOTE: strict: the name identifies the desktop, and quietly
				//NOTE turning a stray byte into U+FFFD could give two different
				//NOTE names the one desktop.
				int need = MultiByteToWideChar (CP_UTF8, MB_ERR_INVALID_CHARS,
							    optarg, -1, NULL, 0);
				if (need <= 0) {
					fprintf (stderr, "wintest: --desktop is not valid UTF-8: '%s'\n",
						 optarg);
					return 2;
				}
				//NOTE: the sizing call counts the terminator, so 64 units is
				//NOTE the whole buffer, 1 is an empty name and 63 is the longest.
				if (need <= 1 || need > (int) (sizeof desktop_buf / sizeof *desktop_buf)) {
					fprintf (stderr, "wintest: --desktop wants a name of 1..63 characters\n");
					return 2;
				}
				if (MultiByteToWideChar (CP_UTF8, MB_ERR_INVALID_CHARS, optarg, -1,
							 desktop_buf,
							 (int) (sizeof desktop_buf / sizeof *desktop_buf)) <= 0) {
					fprintf (stderr, "wintest: --desktop could not be converted: '%s'\n",
						 optarg);
					return 2;
				}
				wintest_desktop_name = desktop_buf;
				desktop_given = true;
				break;
			}
			case 's': {
				char* end = NULL;
				double v = strtod (optarg, &end);
				if (*end || !(v > 0.0 && v <= 1.0)) {
					fprintf (stderr, "wintest: --scale wants a number in (0, 1]: '%s'\n",
						 optarg);
					return 2;
				}
				wintest_scale = v;
				break;
			}
			case 'h':
				usage (stdout);
				return 0;
			default:
				usage (stderr);
				return 2;
		}
	}

	//NOTE: the default desktop is unique per server process: two servers on one
	//NOTE: desktop would fight over its foreground and tear down each other's
	//NOTE: windows on cleanup, so concurrent sessions must never share one.
	//NOTE: An explicit --desktop=NAME still reuses that name on purpose (test
	//NOTE: drivers rely on it); only the implicit default is made unique.
	if (!desktop_given) {
		static wchar_t default_desktop[32];
		_snwprintf (default_desktop, sizeof default_desktop / sizeof *default_desktop - 1,
			   L"wintest-%lu", (unsigned long) GetCurrentProcessId ());
		default_desktop[sizeof default_desktop / sizeof *default_desktop - 1] = 0;
		wintest_desktop_name = default_desktop;
	}

	//NOTE: MCP stdio is byte-exact JSON; no CRLF mapping, no 0x1a truncation.
	_setmode (_fileno (stdin), _O_BINARY);
	_setmode (_fileno (stdout), _O_BINARY);

	//NOTE: physical-pixel coordinates and captures; --scale is orthogonal.
	SetProcessDpiAwarenessContext (DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	if (wintest_desktop_init ()) {
		fprintf (stderr, "wintest: cannot start the agent desktop session\n");
		return 1;
	}
	wintest_rec_init ();
	//NOTE: lifecycle log: own pid and desktop, so logs and crash reports can
	//NOTE: be tied to the session they belong to.
	fprintf (stderr, "wintest: server pid=%lu on desktop '%ls'\n",
		 (unsigned long) GetCurrentProcessId (), wintest_desktop_name);

	mcpc_server_t* sv = mcpc_server_new_iostrm (stdin, stdout);
	if (!sv) {
		fprintf (stderr, "wintest: failed to create the server\n");
		wintest_desktop_cleanup ();
		return 1;
	}
	mcpc_server_set_name (sv, "wintest", 7);
	mcpc_server_set_version (sv, "0.1.0");
	mcpc_server_set_title (sv, "wintest — Windows apps on a private desktop");
	mcpc_server_capa_enable_tool (sv);
	if (wintest_tools_register (sv)) {
		fprintf (stderr, "wintest: failed to register the tools\n");
		mcpc_server_close (sv);
		wintest_desktop_cleanup ();
		return 1;
	}

	mcpc_errcode_t rc = mcpc_server_start (sv);
	//NOTE: lifecycle log: the loop ends on stdin EOF or on the shutdown tool —
	//NOTE: not when the launched apps exit, which only ends the session state;
	//NOTE: knowing which happened matters in prod.
	fprintf (stderr, "wintest: server loop ended (rc %d)\n", (int) rc);
	mcpc_server_close (sv);
	fprintf (stderr, "wintest: server closed; cleaning the desktop\n");
	wintest_desktop_cleanup ();
	//NOTE: a running recording dies with the session; its frames are lost
	//NOTE: (no one can receive them) — the README says to stop it first.
	wintest_rec_free ();
	fprintf (stderr, "wintest: desktop cleaned; exiting\n");
	if (rc != MCPC_EC_0)
		fprintf (stderr, "wintest: server error %d\n", (int) rc);
	//NOTE: leave without the CRT exit handlers.  A DLL detach on that path
	//NOTE: once deadlocked on a critical section the input reader held, so
	//NOTE: the server logged its last line and then never died.  Nothing is
	//NOTE: lost: mcpc flushes every reply as it is sent, and stderr is
	//NOTE: unbuffered; the job object closes with the process either way.
	fflush (stdout);
	fflush (stderr);
	_exit (rc == MCPC_EC_0 ? 0 : 1);
}
