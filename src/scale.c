// wintest coordinate scaling: the agent lives in screenshot-pixel space. The
// session scale factor (wintest_scale, (0, 1]) converts between that space and
// real pixels, and downscales captured bitmaps with an area (box) filter.

#include "wintest.h"

#include <math.h>
#include <stdlib.h>


int
wintest_real_coord (double scaled)
{
	if (wintest_scale <= 0.0) return (int) scaled;
	return (int) llround (scaled / wintest_scale);
}


int
wintest_scaled_coord (int real)
{
	if (wintest_scale <= 0.0 || wintest_scale >= 1.0) return real;
	return (int) llround ((double) real * wintest_scale);
}


// Box-average one channel row segment.
static uint8_t
wintest_box_avg (const uint8_t* px, size_t stride, size_t x0, size_t x1, size_t y0, size_t y1,
		  size_t ch)
{
	//NOTE: 64-bit sum. A box over a whole WINTEST_CAPTURE_MAX_DIM (8192)
	//NOTE frame is 67 million pixels, and 255 each of them does not fit 32
	//NOTE bits: the sum wrapped and the averaged channel came out wrong. The
	//NOTE wider division costs nothing measurable (measured at factors 0.5,
	//NOTE 0.25 and 0.125 over a 4K frame).
	uint64_t sum = 0;
	size_t n = 0;
	for (size_t y = y0; y < y1; y++) {
		const uint8_t* row = px + y * stride;
		for (size_t x = x0; x < x1; x++) {
			sum += row[x * WINTEST_BMP_BPP + ch];
			n++;
		}
	}
	return n ? (uint8_t) (sum / n) : 0;
}


int
wintest_bmp_scale (struct wintest_bmp* bmp, double factor)
{
	if (!bmp || !bmp->px) return -1;
	if (factor >= 1.0) return 0;
	if (factor <= 0.0) return -1;

	//NOTE: round, never truncate: wintest_scaled_coord() (which the reports
	//NOTE: and the frame text use) rounds too, and the PNG the agent is told
	//NOTE: is WxH must actually be WxH or its coordinates drift by a pixel.
	size_t nw = (size_t) llround ((double) bmp->w * factor);
	size_t nh = (size_t) llround ((double) bmp->h * factor);
	if (nw < 1) nw = 1;
	if (nh < 1) nh = 1;
	if (nw == bmp->w && nh == bmp->h) return 0;

	uint8_t* px = malloc (nw * nh * WINTEST_BMP_BPP);
	if (!px) return -1;

	size_t sw = bmp->w;
	size_t sh = bmp->h;
	//NOTE: every box below holds at least one source pixel: a capture is never
	//NOTE zero-sized (wintest_grab refuses one) and factor < 1, so sw >= nw and
	//NOTE sh >= nh and each step covers at least a whole row or column.
	for (size_t y = 0; y < nh; y++) {
		// Source rows covered by this destination row.
		size_t y0 = y * sh / nh;
		size_t y1 = (y + 1) * sh / nh;
		for (size_t x = 0; x < nw; x++) {
			size_t x0 = x * sw / nw;
			size_t x1 = (x + 1) * sw / nw;
			for (size_t ch = 0; ch < WINTEST_BMP_BPP; ch++)
				px[(y * nw + x) * WINTEST_BMP_BPP + ch] =
				    wintest_box_avg (bmp->px, sw * WINTEST_BMP_BPP, x0, x1, y0, y1, ch);
		}
	}

	free (bmp->px);
	bmp->px = px;
	bmp->w = nw;
	bmp->h = nh;
	return 0;
}
