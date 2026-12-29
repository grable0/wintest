// Unit tests for the key name table (input.c): every name wintest advertises
// must resolve, letters/digits must come back as unicode, unknown names zero —
// and for the typed-character path: what wintest_input_type_text posts has to
// arrive whole, including the characters above U+00FF.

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
	int rc = wintest_input_type_text (hwnd, "a\u4e2d z", WINTEST_INPUT_MODE_MESSAGES);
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

int
main (void)
{
	test_named ();
	test_unicode ();
	test_unknown ();
	test_typed_chars ();
	if (fails) {
		fprintf (stderr, "test_input: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_input: OK\n");
	return 0;
}
