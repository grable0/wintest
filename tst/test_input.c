// Unit tests for the key name table (input.c): every name wintest advertises
// must resolve, letters/digits must come back as unicode, unknown names zero.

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
	CHECK (wintest_key_lookup ("A", &uni) == 'a');	//NOTE: case-folded.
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

int
main (void)
{
	test_named ();
	test_unicode ();
	test_unknown ();
	if (fails) {
		fprintf (stderr, "test_input: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_input: OK\n");
	return 0;
}
