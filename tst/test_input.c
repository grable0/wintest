// Unit tests for the key name table (input.c): every name wintest advertises
// must resolve, letters/digits must come back as unicode, unknown names zero —
// for the typed-character path: what wintest_input_type_text posts has to
// arrive whole, including the characters above U+00FF — and for the focus walk
// wintest_key_target does: it must reach a grandchild of the named window and
// must never leave the named window's subtree.

#include "wintest.h"

#include <stdio.h>

static int fails;

#define CHECK(cond)								\
	do {									\
		if (!(cond)) {							\
			fprintf (stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);	\
			fails++;							\
		}								\
	} while (0)

static void
test_named (void)
{
	static const struct { const char* name; WORD vk; } table[] = {
		{ "ctrl", VK_CONTROL },		{ "control", VK_CONTROL },
		{ "alt", VK_MENU },		{ "menu", VK_MENU },
		{ "shift", VK_SHIFT },
		{ "win", VK_LWIN },		{ "meta", VK_LWIN },	{ "super", VK_LWIN },
		{ "enter", VK_RETURN },		{ "return", VK_RETURN },
		{ "esc", VK_ESCAPE },		{ "escape", VK_ESCAPE },
		{ "tab", VK_TAB },		{ "space", VK_SPACE },
		{ "backspace", VK_BACK },	{ "bs", VK_BACK },
		{ "delete", VK_DELETE },		{ "del", VK_DELETE },
		{ "insert", VK_INSERT },		{ "ins", VK_INSERT },
		{ "home", VK_HOME },		{ "end", VK_END },
		{ "pgup", VK_PRIOR },		{ "pageup", VK_PRIOR },
		{ "pgdn", VK_NEXT },		{ "pagedown", VK_NEXT },
		{ "left", VK_LEFT },		{ "right", VK_RIGHT },
		{ "up", VK_UP },		{ "down", VK_DOWN },
		{ "f1", VK_F1 },		{ "f12", VK_F12 },	{ "f24", VK_F24 },
	};
	for (size_t i = 0; i < sizeof table / sizeof *table; i++) {
		bool uni = true;
		WORD vk = wintest_key_lookup (table[i].name, &uni);
		CHECK (vk == table[i].vk);
		CHECK (!uni);
	}
}

static void
test_unicode (void)
{
	bool uni = false;
	CHECK (wintest_key_lookup ("a", &uni) == 'a');
	CHECK (uni);
	//NOTE: the case is kept, not folded: "A" must type "A", or an agent cannot
	//NOTE ask for a capital letter at all. What is folded is the *test* — an
	//NOTE upper-case letter is still a letter, and still goes as WM_CHAR.
	CHECK (wintest_key_lookup ("A", &uni) == 'A');
	CHECK (uni);
	CHECK (wintest_key_lookup ("0", &uni) == '0');
	CHECK (uni);
	CHECK (wintest_key_lookup ("9", &uni) == '9');
	CHECK (uni);
}

static void
test_unknown (void)
{
	bool uni = true;
	CHECK (wintest_key_lookup ("bogus", &uni) == 0);
	CHECK (wintest_key_lookup ("", &uni) == 0);
	CHECK (wintest_key_lookup (NULL, &uni) == 0);
	CHECK (wintest_key_lookup ("F13x", &uni) == 0);
	CHECK (wintest_key_lookup ("!", &uni) == 0);
}

//NOTE: a regression test for the typed-character path. WM_CHAR carries a UTF-16
//NOTE code unit, and the *ANSI* PostMessage entry point narrows a character
//NOTE message's wParam to a single byte, so every character above U+00FF used to
//NOTE arrive as its low byte: 中 (U+4E2D) came through as '-' and an emoji's two
//NOTE halves as their low bytes. The window below only records what it is handed;
//NOTE it is created without WS_VISIBLE, so nothing appears on anyone's desktop.
static WPARAM typed_got[8];
static unsigned typed_n;

static LRESULT CALLBACK
typed_proc (HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_CHAR && typed_n < 8)
		typed_got[typed_n++] = wp;
	return DefWindowProcW (hwnd, msg, wp, lp);
}

static void
test_typed_chars (void)
{
	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = typed_proc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.lpszClassName = L"wintest-tst-typed";
	if (!RegisterClassW (&wc)) return;	//NOTE: no desktop to register on: skip.
	HWND hwnd = CreateWindowExW (0, L"wintest-tst-typed", L"x", 0,
				     0, 0, 120, 40, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd) return;

	//NOTE: written as escapes so this file stays ASCII: a is U+0061, then
	//NOTE U+4E2D (one wchar_t, three UTF-8 bytes), a space and z.
	int rc = wintest_input_type_text (hwnd, "a\u4e2d z", WINTEST_INPUT_MODE_MESSAGES, false);
	CHECK (rc == 0);

	for (int i = 0; i < 60 && typed_n < 4; i++) {
		MSG m;
		while (PeekMessageW (&m, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage (&m);
			DispatchMessageW (&m);
		}
		Sleep (5);
	}
	CHECK (typed_n == 4);
	if (typed_n == 4) {
		CHECK (typed_got[0] == L'a');
		CHECK (typed_got[1] == 0x4E2D);
		CHECK (typed_got[2] == L' ');
		CHECK (typed_got[3] == L'z');
	}
	DestroyWindow (hwnd);
	UnregisterClassW (L"wintest-tst-typed", wc.hInstance);
}

//NOTE: regression test for the descendant walk wintest_key_target does before
//NOTE: it trusts a focused child. The focus may sit on a grandchild of the
//NOTE: named window — a file dialog's filename field is nested below containers
//NOTE: — and the walk used to re-ask GetParent of the same window forever: the
//NOTE: agent thread wedged until the job deadline and every typed call timed
//NOTE: out. T > C > G is that nesting; U > UL sits outside the named window and
//NOTE: must never receive its characters.
#define WALK_SLOTS 5
static struct { HWND hwnd; WPARAM wp[4]; unsigned n; } walk_recs[WALK_SLOTS];
static int walk_nrec;

static LRESULT CALLBACK
walk_proc (HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
	for (int i = 0; i < walk_nrec; i++)
		if (walk_recs[i].hwnd == h && msg == WM_CHAR && walk_recs[i].n < 4)
			walk_recs[i].wp[walk_recs[i].n++] = wp;
	return DefWindowProcW (h, msg, wp, lp);
}

static HWND
walk_make (int slot, HWND parent, HINSTANCE h)
{
	//NOTE: WS_CHILD matters: a parent handle without it makes an owned popup,
	//NOTE: and GetParent of a popup is NULL — the walk would never be exercised.
	HWND w = CreateWindowExW (0, L"wintest-tst-walk", L"x",
				  parent ? WS_CHILD : 0,
				  0, 0, 120, 40, parent, NULL, h, NULL);
	walk_recs[slot].hwnd = w;
	return w;
}

static bool
walk_focus (HWND w)
{
	SetFocus (w);
	GUITHREADINFO gi = { 0 };
	gi.cbSize = sizeof gi;
	return GetGUIThreadInfo (GetCurrentThreadId (), &gi) && gi.hwndFocus == w;
}

static void
test_descendant_walk (void)
{
	WNDCLASSW wc = { 0 };
	wc.lpfnWndProc = walk_proc;
	wc.hInstance = GetModuleHandleW (NULL);
	wc.lpszClassName = L"wintest-tst-walk";
	if (!RegisterClassW (&wc)) return;	//NOTE: no desktop to register on: skip.
	walk_nrec = WALK_SLOTS;
	HWND t = walk_make (0, NULL, wc.hInstance);
	HWND c = walk_make (1, t, wc.hInstance);
	HWND g = walk_make (2, c, wc.hInstance);
	HWND u = walk_make (3, NULL, wc.hInstance);
	HWND ul = walk_make (4, u, wc.hInstance);
	if (!t || !c || !g || !u || !ul) { DestroyWindow (t); DestroyWindow (u);
					  UnregisterClassW (L"wintest-tst-walk", wc.hInstance);
					  return; }

	//NOTE: focus on the grandchild: the characters must travel down the walk to
	//NOTE: it, and neither the named window nor anything outside may see them.
	CHECK (walk_focus (g));
	CHECK (wintest_input_type_text (t, "ab", WINTEST_INPUT_MODE_MESSAGES, false) == 0);
	for (int i = 0; i < 60 && walk_recs[2].n < 2; i++) {
		MSG m;
		while (PeekMessageW (&m, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage (&m);
			DispatchMessageW (&m);
		}
		Sleep (5);
	}
	CHECK (walk_recs[2].n == 2);
	if (walk_recs[2].n == 2) {
		CHECK (walk_recs[2].wp[0] == L'a');
		CHECK (walk_recs[2].wp[1] == L'b');
	}
	CHECK (walk_recs[0].n == 0);
	CHECK (walk_recs[4].n == 0);

	//NOTE: focus outside the named window: the walk must come back false and
	//NOTE: the characters must not leak to the outside window (they fall back
	//NOTE: to the named window itself, which has no editable-looking child).
	CHECK (walk_focus (ul));
	CHECK (wintest_input_type_text (t, "cd", WINTEST_INPUT_MODE_MESSAGES, false) == 0);
	for (int i = 0; i < 60 && walk_recs[0].n < 2; i++) {
		MSG m;
		while (PeekMessageW (&m, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage (&m);
			DispatchMessageW (&m);
		}
		Sleep (5);
	}
	CHECK (walk_recs[4].n == 0);
	CHECK (walk_recs[0].n == 2);
	if (walk_recs[0].n == 2) {
		CHECK (walk_recs[0].wp[0] == L'c');
		CHECK (walk_recs[0].wp[1] == L'd');
	}

	SetFocus (NULL);
	DestroyWindow (t);
	DestroyWindow (u);
	UnregisterClassW (L"wintest-tst-walk", wc.hInstance);
}

//NOTE: regression test for type_text's replace mode. An edit validates what it
//NOTE: ends up holding, so text typed at the caret after existing content is
//NOTE: appended and often refused — a dialog's numeric field turns "120" plus a
//NOTE: typed "199" into "120199", which does not parse, and restores the old
//NOTE: value. replace selects the whole content first (EM_SETSEL 0,-1), so the
//NOTE: typed text stands on its own and the field ends up holding exactly it.
static void
test_replace (void)
{
	HWND e = CreateWindowExW (0, L"EDIT", L"120", WS_OVERLAPPED | ES_AUTOHSCROLL,
				  0, 0, 120, 40, NULL, NULL, GetModuleHandleW (NULL), NULL);
	if (!e) return;		//NOTE: no desktop to create on: skip.
	CHECK (wintest_input_type_text (e, "999", WINTEST_INPUT_MODE_MESSAGES, true) == 0);
	wchar_t buf[16] = { 0 };
	for (int i = 0; i < 60; i++) {
		MSG m;
		while (PeekMessageW (&m, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage (&m);
			DispatchMessageW (&m);
		}
		GetWindowTextW (e, buf, (int) WINTEST_COUNTOF (buf));
		if (wcscmp (buf, L"999") == 0) break;
		Sleep (5);
	}
	CHECK (wcscmp (buf, L"999") == 0);
	DestroyWindow (e);
}

int
main (void)
{
	test_named ();
	test_unicode ();
	test_unknown ();
	test_typed_chars ();
	test_descendant_walk ();
	test_replace ();
	if (fails) {
		fprintf (stderr, "test_input: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_input: OK\n");
	return 0;
}
