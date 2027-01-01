// bench.c — the build-flag benchmark. `make bench` compiles this one source
// three ways (natural alignment at -O2, the release alignment flags at -O2, and
// -Os) and runs the same fixed workloads in each, so the two open questions get
// numbers from this toolchain instead of folklore: does 1-byte function/loop/
// jump alignment cost front-end speed, and what does -Os cost beyond size?
//
//NOTE: what the numbers are and are not. The workloads are code shapes wintest
//NOTE is full of — small functions behind a table and a switch, wide-string
//NOTE scans, a pointer chase, coordinate packing — but they are not wintest's
//NOTE own code: the probe never runs wintest. Read a table as "what these flags
//NOTE do to code shaped like this", which is the question the release build has
//NOTE to answer. All three builds carry -DNDEBUG, so the comparison is about
//NOTE layout and optimisation level, not about assert overhead.

#include <windows.h>
#include <stdint.h>
#include <stdio.h>

#ifndef BENCH_VARIANT
	#define BENCH_VARIANT "unknown flags"
#endif

// Every workload's result lands in g_sink and the checksum prints at the end,
// so no build can delete the work as dead code.
static volatile uint64_t g_sink;

// QueryPerformanceCounter's ticks per millisecond, set once in main.
static double g_freq;

// One round of work per workload, tuned so a round is tens of milliseconds:
// long enough to outweigh timer noise, short enough that three builds run in
// seconds. The chase and the string scan do more work per iteration than one
// arithmetic op, so they carry smaller counts.
#define BENCH_OPS_DISPATCH	(1ull << 23)
#define BENCH_OPS_SWITCH	(1ull << 23)
#define BENCH_OPS_PACK		(1ull << 23)
#define BENCH_OPS_WSTR		(1ull << 20)
#define BENCH_OPS_CHASE		(1ull << 22)

// Best-of timing: the fastest round is the least-interfered one, which is the
// number that means something when comparing builds; the slow rounds are the
// system's, not the code's.
#define BENCH_ROUNDS		5

//
//	dispatch: small functions behind a table
//

// Eight small functions, each a couple of instructions: the shape of a tool
// router or a message handler, where every call lands in a fresh stretch of
// code and the front end has to fetch it. Function alignment is exactly what
// decides how those stretches pack — the workload the align-1 question turns on.
static uint64_t
bench_fn0 (uint64_t x)
{
	return x * 3u + 7u;
}

static uint64_t
bench_fn1 (uint64_t x)
{
	return x ^ (x >> 7);
}

static uint64_t
bench_fn2 (uint64_t x)
{
	return x + (x << 3);
}

static uint64_t
bench_fn3 (uint64_t x)
{
	return (x * 0x9E3779B97F4A7C15ull) >> 32;
}

static uint64_t
bench_fn4 (uint64_t x)
{
	return x ^ 0x5A5A5A5A5A5A5A5Full;
}

static uint64_t
bench_fn5 (uint64_t x)
{
	return (x >> 3) + (x << 2);
}

static uint64_t
bench_fn6 (uint64_t x)
{
	return x * 5u - 11u;
}

static uint64_t
bench_fn7 (uint64_t x)
{
	return ((x ^ (x >> 13)) * 0x517CC1B727220A95ull) >> 33;
}

typedef uint64_t (*bench_fn)( uint64_t );

static const bench_fn g_fns[8] = {
	bench_fn0, bench_fn1, bench_fn2, bench_fn3,
	bench_fn4, bench_fn5, bench_fn6, bench_fn7
};

static double
bench_dispatch (void)
{
	uint64_t acc = 0;
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter (&t0);
	for (uint64_t i = 0; i < BENCH_OPS_DISPATCH; i++)
		acc = g_fns[i & 7] (acc);
	QueryPerformanceCounter (&t1);
	g_sink = acc;
	return (double) (t1.QuadPart - t0.QuadPart) / g_freq;
}

//
//	switch: one function, eight case bodies
//

// The jump-table shape of a message handler: the cases are small and the
// dispatch is a computed jump into the middle of code — loops and jumps
// alignment pack those targets differently.
static double
bench_switch (void)
{
	uint64_t acc = 0;
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter (&t0);
	for (uint64_t i = 0; i < BENCH_OPS_SWITCH; i++) {
		switch (i & 7) {
		case 0:	acc += i * 3u + 7u; break;
		case 1:	acc ^= i >> 3; break;
		case 2:	acc += i << 2; break;
		case 3:	acc ^= i * 0x9E3779B9ull; break;
		case 4:	acc += i ^ (i >> 5); break;
		case 5:	acc -= i >> 2; break;
		case 6:	acc += i * 5u - 11u; break;
		case 7:	acc ^= i << 1; break;
		}
	}
	QueryPerformanceCounter (&t1);
	g_sink = acc;
	return (double) (t1.QuadPart - t0.QuadPart) / g_freq;
}

//
//	wstr: scan wide strings like class names and titles
//

// Sixteen short wide strings — the pool wintest compares class names and
// titles against — scanned to their NUL and folded, the djb2 way. A short
// inner loop entered thousands of times: layout-sensitive like the dispatch.
static const wchar_t* const g_strs[16] = {
	L"Static", L"Button", L"Edit", L"#32770",
	L"wts-test", L"ComboBox", L"msctls_statusbar32", L"Tooltip",
	L"SysListView32", L"DirectUIHWND", L"MSTaskListWorker", L"ProgressBar",
	L"Slider", L"ReBarWindow32", L"ToolbarWindow32", L"SysTabControl32"
};

static double
bench_wstr (void)
{
	uint64_t acc = 0;
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter (&t0);
	for (uint64_t i = 0; i < BENCH_OPS_WSTR; i++) {
		const wchar_t* s = g_strs[i & 15];
		uint64_t h = 5381;
		while (*s)
			h = h * 33u + (uint64_t) *s++;
		acc += h;
	}
	QueryPerformanceCounter (&t1);
	g_sink = acc;
	return (double) (t1.QuadPart - t0.QuadPart) / g_freq;
}

//
//	chase: pointer-chasing through shuffled memory
//

// A 512 KiB array visited in random order: every step is a cache miss, so the
// workload is memory-bound on purpose — the control that shows the table is
// not all one phenomenon, and that an alignment win is not a cache artefact.
#define BENCH_CHASE_N	(1 << 16)

static uint64_t g_chase[BENCH_CHASE_N];

static void
bench_chase_init (void)
{
	for (size_t i = 0; i < BENCH_CHASE_N; i++)
		g_chase[i] = i;
	//Fisher-Yates with an LCG: the permutation is fixed for every build, so
	//the three builds chase exactly the same path through memory.
	uint64_t s = 0x2545F4914F6CDD1Dull;
	for (size_t i = BENCH_CHASE_N - 1; i > 0; i--) {
		s = s * 6364136223846793005ull + 1442695040888963407ull;
		size_t j = (size_t) (s >> 33) % (i + 1);
		uint64_t t = g_chase[i];
		g_chase[i] = g_chase[j];
		g_chase[j] = t;
	}
}

static double
bench_chase (void)
{
	size_t idx = 0;
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter (&t0);
	for (uint64_t i = 0; i < BENCH_OPS_CHASE; i++)
		idx = (size_t) g_chase[idx];
	QueryPerformanceCounter (&t1);
	g_sink = idx;
	return (double) (t1.QuadPart - t0.QuadPart) / g_freq;
}

//
//	pack: coordinate-space arithmetic with small helpers
//

// The per-point arithmetic wintest does when it converts image points, scaled
// and offset: two small helpers a build may or may not inline, and whatever
// survives goes back into the layout alignment decides.
static inline uint64_t
bench_pack_a (uint64_t v)
{
	return (v * 3u) >> 2u;
}

static inline uint64_t
bench_pack_b (uint64_t v)
{
	return (v ^ 0x5BF03635ull) + 0x9E3779B9ull;
}

static double
bench_pack (void)
{
	uint64_t acc = 0;
	LARGE_INTEGER t0, t1;
	QueryPerformanceCounter (&t0);
	for (uint64_t i = 0; i < BENCH_OPS_PACK; i++)
		acc += bench_pack_b (bench_pack_a (i)) + (i >> 3);
	QueryPerformanceCounter (&t1);
	g_sink = acc;
	return (double) (t1.QuadPart - t0.QuadPart) / g_freq;
}


// Run one workload BENCH_ROUNDS times, keep the fastest round, and report it
// as nanoseconds per unit of work and in millions of units per second.
static void
bench_report (const char* name, double (*fn)( void ), uint64_t ops)
{
	double best = 1e300;
	for (int r = 0; r < BENCH_ROUNDS; r++) {
		double ms = fn ();
		if (ms < best)
			best = ms;
	}
	double ns = best * 1e6 / (double) ops;
	printf ("  %-9s %9.3f ns/op  %8.1f Mops/s\n", name, ns, 1e3 / ns);
}

int
main (void)
{
	LARGE_INTEGER f;
	QueryPerformanceFrequency (&f);
	g_freq = (double) f.QuadPart / 1e3;	// ticks per millisecond
	bench_chase_init ();
	printf ("bench: %s\n", BENCH_VARIANT);
	bench_report ("dispatch", bench_dispatch, BENCH_OPS_DISPATCH);
	bench_report ("switch", bench_switch, BENCH_OPS_SWITCH);
	bench_report ("pack", bench_pack, BENCH_OPS_PACK);
	bench_report ("wstr", bench_wstr, BENCH_OPS_WSTR);
	bench_report ("chase", bench_chase, BENCH_OPS_CHASE);
	printf ("  checksum %llu\n", (unsigned long long) g_sink);
	return 0;
}
