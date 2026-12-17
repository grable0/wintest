// Unit tests for the PNG codec (capture.c): encode a known bitmap, decode it
// back with libpng, and compare. The pattern is deliberately asymmetric so an
// orientation flip fails the test (an earlier revision shipped every capture
// upside down).

#include "wintest.h"

#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

#define CHECK(cond)								\
	do {									\
		if (!(cond)) {							\
			fprintf (stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);	\
			fails++;							\
		}								\
	} while (0)

struct wintest_memrd {
	const uint8_t* p;
	size_t len;
	size_t pos;
};

static void
mem_read_cb (png_structp png, png_bytep out, size_t want)
{
	struct wintest_memrd* m = (struct wintest_memrd*) png_get_io_ptr (png);
	size_t n = want;
	if (m->pos + n > m->len) n = m->len - m->pos;
	memcpy (out, m->p + m->pos, n);
	m->pos += n;
}

// Decode a PNG memory buffer into a top-down BGRA bmp; false on any error.
static bool
png_decode (const uint8_t* data, size_t len, struct wintest_bmp* out)
{
	out->px = NULL;
	out->w = out->h = 0;

	struct wintest_memrd m;
	m.p = data;
	m.len = len;
	m.pos = 0;
	png_structp png = png_create_read_struct (PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	if (!png) return false;
	png_infop info = png_create_info_struct (png);
	if (!info) {
		png_destroy_read_struct (&png, NULL, NULL);
		return false;
	}
	if (setjmp (png_jmpbuf (png))) {
		png_destroy_read_struct (&png, &info, NULL);
		return false;
	}
	png_set_read_fn (png, &m, mem_read_cb);
	png_read_info (png, info);
	if (png_get_color_type (png, info) != PNG_COLOR_TYPE_RGBA
	    || png_get_bit_depth (png, info) != 8) {
		png_destroy_read_struct (&png, &info, NULL);
		return false;
	}
	png_uint_32 w = 0;
	png_uint_32 h = 0;
	png_get_IHDR (png, info, &w, &h, NULL, NULL, NULL, NULL, NULL);
	uint8_t* px = malloc ((size_t) w * h * 4);
	uint8_t* row = malloc ((size_t) w * 4);
	if (!px || !row) {
		free (px);
		free (row);
		png_destroy_read_struct (&png, &info, NULL);
		return false;
	}
	//NOTE: png_read_row hands rows top-first, the same order as our bmp.
	for (png_uint_32 y = 0; y < h; y++) {
		png_read_row (png, row, NULL);
		for (png_uint_32 x = 0; x < w; x++) {
			uint8_t* d = px + (y * w + x) * 4;
			d[0] = row[x * 4 + 2];		//NOTE: RGBA back to BGRA.
			d[1] = row[x * 4 + 1];
			d[2] = row[x * 4 + 0];
			d[3] = row[x * 4 + 3];
		}
	}
	free (row);
	png_destroy_read_struct (&png, &info, NULL);
	out->w = w;
	out->h = h;
	out->px = px;
	return true;
}

// A bmp whose top row is red, bottom row is blue, and the middle rows black.
static struct wintest_bmp
asymmetric_bmp (size_t w, size_t h)
{
	struct wintest_bmp b;
	b.w = w;
	b.h = h;
	b.px = calloc (w * h, 4);
	if (!b.px) return b;
	for (size_t x = 0; x < w; x++) {
		uint8_t* top = b.px + x * 4;
		top[2] = 255;		//NOTE: R.
		top[3] = 255;
		uint8_t* bot = b.px + ((h - 1) * w + x) * 4;
		bot[0] = 255;		//NOTE: B.
		bot[3] = 255;
	}
	return b;
}

static void
test_round_trip (void)
{
	struct wintest_bmp src = asymmetric_bmp (16, 9);
	CHECK (src.px);
	uint8_t* png = NULL;
	size_t len = 0;
	CHECK (wintest_bmp_png (&src, &png, &len) == 0);
	CHECK (png && len > 8);
	if (png && len > 8) {
		static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
		CHECK (memcmp (png, sig, 8) == 0);

		struct wintest_bmp dec;
		CHECK (png_decode (png, len, &dec));
		CHECK (dec.w == src.w && dec.h == src.h);
		if (dec.px && dec.w == src.w && dec.h == src.h) {
			CHECK (memcmp (dec.px, src.px, src.w * src.h * 4) == 0);
			//NOTE: orientation pinned explicitly as well.
			CHECK (dec.px[2] == 255);
			CHECK (dec.px[((dec.h - 1) * dec.w) * 4] == 255);
		}
		free (dec.px);
		free (png);
	}
	free (src.px);
}

static void
test_tiny (void)
{
	//NOTE: 1x1 encodes and decodes.
	struct wintest_bmp src;
	src.w = 1;
	src.h = 1;
	src.px = malloc (4);
	CHECK (src.px);
	if (src.px) {
		src.px[0] = 1;
		src.px[1] = 2;
		src.px[2] = 3;
		src.px[3] = 255;
		uint8_t* png = NULL;
		size_t len = 0;
		CHECK (wintest_bmp_png (&src, &png, &len) == 0);
		struct wintest_bmp dec;
		CHECK (png_decode (png, len, &dec));
		CHECK (dec.w == 1 && dec.h == 1);
		CHECK (dec.px && dec.px[0] == 1 && dec.px[1] == 2
		      && dec.px[2] == 3 && dec.px[3] == 255);
		free (dec.px);
		free (png);
	}
	free (src.px);
}

static void
test_null (void)
{
	uint8_t* png = NULL;
	size_t len = 0;
	CHECK (wintest_bmp_png (NULL, &png, &len) == -1);
	struct wintest_bmp empty;
	empty.w = 0;
	empty.h = 0;
	empty.px = NULL;
	CHECK (wintest_bmp_png (&empty, &png, &len) == -1);
}

int
main (void)
{
	test_round_trip ();
	test_tiny ();
	test_null ();
	if (fails) {
		fprintf (stderr, "test_capture: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_capture: OK\n");
	return 0;
}
