// Unit tests for coordinate scaling (scale.c). The agent lives in
// screenshot-pixel space; these pin the mapping and the invariant the smoke
// driver depends on: a scaled bitmap's dimensions equal wintest_scaled_coord()
// of the real ones.

#include "wintest.h"

#include <stdio.h>
#include <stdlib.h>

static int fails;

#define CHECK(cond)								\
	do {									\
		if (!(cond)) {							\
			fprintf (stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);	\
			fails++;							\
		}								\
	} while (0)

static struct wintest_bmp
make_bmp (size_t w, size_t h)
{
	struct wintest_bmp b;
	b.w = w;
	b.h = h;
	b.px = calloc (w * h, 4);
	return b;
}

static void
test_identity (void)
{
	wintest_scale = 1.0;
	CHECK (wintest_real_coord (100.0) == 100);
	CHECK (wintest_scaled_coord (100) == 100);
}

static void
test_half (void)
{
	wintest_scale = 0.5;
	CHECK (wintest_real_coord (246.0) == 492);
	CHECK (wintest_scaled_coord (492) == 246);
	//NOTE: 0 is the boundary of the multiply path, not of the identity one.
	CHECK (wintest_scaled_coord (0) == 0);
	//NOTE: 491 * 0.5 = 245.5: llround rounds away from zero. The reports and
	//NOTE: the capture scaler must agree (the smoke test caught them diverging).
	CHECK (wintest_scaled_coord (491) == 246);
	CHECK (wintest_scaled_coord (437) == 219);
	for (int v = 0; v <= 2000; v += 2)
		CHECK (wintest_scaled_coord (wintest_real_coord ((double) v)) == v);
}

static void
test_bmp_scale_dims (void)
{
	//NOTE: the invariant the smoke driver checks: the PNG's dimensions equal
	//NOTE: the reported scaled dimensions.
	wintest_scale = 0.5;
	struct wintest_bmp b = make_bmp (491, 437);
	CHECK (b.px);
	CHECK (wintest_bmp_scale (&b, wintest_scale) == 0);
	CHECK (b.w == (size_t) wintest_scaled_coord (491));
	CHECK (b.h == (size_t) wintest_scaled_coord (437));
	free (b.px);
}

static void
test_box_avg (void)
{
	wintest_scale = 1.0;
	// 4x4, each 2x2 quadrant one distinct value; halving must average them.
	struct wintest_bmp b = make_bmp (4, 4);
	CHECK (b.px);
	static const uint8_t vals[4] = { 10, 20, 30, 40 };
	for (size_t q = 0; q < 4; q++) {
		size_t qx = (q % 2) * 2;
		size_t qy = (q / 2) * 2;
		for (size_t y = qy; y < qy + 2; y++)
			for (size_t x = qx; x < qx + 2; x++) {
				uint8_t* p = b.px + (y * 4 + x) * 4;
				p[0] = p[1] = p[2] = vals[q];
				p[3] = 255;
			}
	}
	CHECK (wintest_bmp_scale (&b, 0.5) == 0);
	CHECK (b.w == 2 && b.h == 2);
	for (size_t q = 0; q < 4; q++) {
		uint8_t* p = b.px + ((q / 2) * 2 + (q % 2)) * 4;
		CHECK (p[0] == vals[q] && p[1] == vals[q] && p[2] == vals[q] && p[3] == 255);
	}
	free (b.px);
}

static void
test_noop (void)
{
	struct wintest_bmp b = make_bmp (10, 10);
	CHECK (b.px);
	CHECK (wintest_bmp_scale (&b, 1.0) == 0);
	CHECK (b.w == 10 && b.h == 10);
	CHECK (wintest_bmp_scale (&b, 0.0) == -1);
	CHECK (wintest_bmp_scale (NULL, 0.5) == -1);
	free (b.px);
}

int
main (void)
{
	test_identity ();
	test_half ();
	test_bmp_scale_dims ();
	test_box_avg ();
	test_noop ();
	if (fails) {
		fprintf (stderr, "test_scale: %d failure(s)\n", fails);
		return 1;
	}
	printf ("test_scale: OK\n");
	return 0;
}
