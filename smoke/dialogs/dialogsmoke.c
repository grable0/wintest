// dialogsmoke.c — target app for the standard-dialog smoke test.
//
// Opens each standard Win32 common dialog, lets wintest drive it from outside
// (the dialog call is modal and blocks this thread; wintest's tools act on the
// desktop, not on this thread), then records what the dialog returned. One
// "RESULT <name>: <detail>" line per dialog on stdout, which wintest captures
// for get_output.
//
// Usage: dialogsmoke.exe [save|open|color|font|message|all]   (default: all)
//
// "all" runs the five in sequence — each dialog is modal, so this thread waits
// in each call until wintest dismisses it, then opens the next. The app stays
// alive for the whole run (one launch, one session) and prints "SMOKE DONE"
// at the end.
//
//NOTE: never run this directly on a desktop — every mode opens a modal dialog
//NOTE there. Drive it through wintest's private desktop only.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#ifndef OFN_OVERWRITEPROMPT
#define OFN_OVERWRITEPROMPT 0x00000002
#endif
#ifndef CF_EFFECTS
#define CF_EFFECTS 0x00000100
#endif

static int g_ndone;

static void
record (const char* name, const wchar_t* fmt, ...)
{
	wchar_t detail[256];
	va_list ap;
	va_start (ap, fmt);
	_vsnwprintf (detail, 256, fmt, ap);
	va_end (ap);
	//NOTE: stdout is a pipe here, not a console; wprintf's wide output does not
	//NOTE: arrive as searchable text. Convert to UTF-8 and print narrow.
	char utf[768];
	int n = WideCharToMultiByte (CP_UTF8, 0, detail, -1, utf, (int) sizeof utf, NULL, NULL);
	printf ("RESULT %s: %s\n", name, n > 0 ? utf : "?");
	fflush (stdout);
	g_ndone++;
}

static void
run_save (void)
{
	OPENFILENAMEW ofn = { 0 };
	wchar_t file[260] = L"";
	ofn.lStructSize = sizeof ofn;
	ofn.lpstrFilter = L"All Files\0*.*\0";
	ofn.lpstrFile = file;
	ofn.nMaxFile = 260;
	ofn.Flags = OFN_OVERWRITEPROMPT;
	if (GetSaveFileNameW (&ofn))
		record ("save", L"OK file=%ls", file);
	else
		record ("save", L"CANCEL err=%lu", CommDlgExtendedError ());
}

static void
run_open (void)
{
	OPENFILENAMEW ofn = { 0 };
	wchar_t file[260] = L"";
	ofn.lStructSize = sizeof ofn;
	ofn.lpstrFilter = L"All Files\0*.*\0";
	ofn.lpstrFile = file;
	ofn.nMaxFile = 260;
	ofn.Flags = OFN_FILEMUSTEXIST;
	if (GetOpenFileNameW (&ofn))
		record ("open", L"OK file=%ls", file);
	else
		record ("open", L"CANCEL err=%lu", CommDlgExtendedError ());
}

static void
run_color (void)
{
	CHOOSECOLORW cc = { 0 };
	COLORREF cust[16] = { 0 };
	cc.lStructSize = sizeof cc;
	cc.lpCustColors = cust;
	cc.Flags = CC_FULLOPEN | CC_RGBINIT;
	cc.rgbResult = RGB (120, 200, 50);	// a known start, so a change is visible
	if (ChooseColorW (&cc))
		record ("color", L"OK r=%lu g=%lu b=%lu",
			(unsigned) GetRValue (cc.rgbResult),
			(unsigned) GetGValue (cc.rgbResult),
			(unsigned) GetBValue (cc.rgbResult));
	else
		record ("color", L"CANCEL err=%lu", CommDlgExtendedError ());
}

static void
run_font (void)
{
	LOGFONTW lf = { 0 };
	lf.lfHeight = 24;
	lf.lfWeight = FW_NORMAL;
	lf.lfCharSet = DEFAULT_CHARSET;
	lf.lfFaceName[0] = 0;
	wcscpy (lf.lfFaceName, L"Arial");	// a real face, so the list has a start
	CHOOSEFONTW cf = { 0 };
	cf.lStructSize = sizeof cf;
	cf.lpLogFont = &lf;
	cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_EFFECTS;
	if (ChooseFontW (&cf))
		record ("font", L"OK face=%ls h=%d w=%d",
			lf.lfFaceName, (int) lf.lfHeight, (int) lf.lfWeight);
	else
		record ("font", L"CANCEL err=%lu", CommDlgExtendedError ());
}

static void
run_message (void)
{
	int r = MessageBoxW (NULL, L"Smoke test message.\nPress OK or Cancel.",
			     L"Dialog Smoke", MB_OKCANCEL | MB_ICONINFORMATION);
	record ("message", L"%ls", r == IDOK ? L"OK" : r == IDCANCEL ? L"CANCEL" : L"OTHER");
}

int
main (int argc, char** argv)
{
	const char* mode = (argc > 1) ? argv[1] : "all";

	if (strcmp (mode, "save") == 0)		run_save ();
	else if (strcmp (mode, "open") == 0)	run_open ();
	else if (strcmp (mode, "color") == 0)	run_color ();
	else if (strcmp (mode, "font") == 0)	run_font ();
	else if (strcmp (mode, "message") == 0)	run_message ();
	else if (strcmp (mode, "all") == 0) {
		run_save (); run_open (); run_color (); run_font (); run_message ();
	} else {
		printf ("unknown mode '%s' (want save|open|color|font|message|all)\n", mode);
		return 2;
	}

	printf ("SMOKE DONE: %d\n", g_ndone);
	fflush (stdout);
	return 0;
}
