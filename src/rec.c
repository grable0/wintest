// wintest capture recorder: an independent recording session with time
// and action triggers. Every capture runs on the agent thread (the idle tick
// for the time trigger, a posted job for INIT/ACTION/STOP), targets the
// frontmost window of the scoped set, and is deduplicated by a 64-bit FNV-1a
// hash of its real pixels — an identical capture becomes a duplicate frame:
// it keeps its slot, time and trigger but stores no pixels, and capture_frame
// serves it as a copy of the frame it duplicates. Frames are written only by
// the agent thread; events are written only by the server thread; one
// critical section guards the shared state, and no Win32 call happens under
// it.

#include "wintest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


struct wintest_rec {
	bool active;
	int every_ms;			// 0 = time trigger off
	bool cap_before;		// capture before each action
	bool cap_after;		// capture after each action
	int max_frames;
	ULONGLONG t0;
	ULONGLONG last_shot;		// last capture attempt, kept or duplicate, for every_ms
	ULONGLONG next_seq;		// event sequence, server thread only
	struct wintest_rec_frame* frames;
	size_t nframes;
	size_t fcap;
	struct wintest_rec_event* events;
	size_t nevents;
	size_t ecap;
	size_t total_bytes;
	double scale;			// capture scale, halves past the soft cap
	bool capped;			// the frame cap was reached
	bool hard_capped;		// the hard byte cap stopped adding frames
	size_t skipped;
	size_t duplicates;		// captures that duplicated an earlier frame
};

static struct wintest_rec rec;
static struct wintest_rec_result kept;	// the last stopped session's frames, for capture_frame
static CRITICAL_SECTION rec_cs;
static bool rec_inited;


// Free the kept frames (rec_cs held).
static void
rec_keep_free (void)
{
	for (size_t i = 0; i < kept.nframes; i++)
		free (kept.frames[i].png);
	free (kept.frames);
	memset (&kept, 0, sizeof kept);
}


//
//	grow-able arrays
//

// Grow *pp to at least need elements of esz bytes. On failure *pp keeps its
// old value and false is returned (the caller gives up on the capture).
static bool
rec_grow (void** pp, size_t* cap, size_t need, size_t esz)
{
	if (need <= *cap) return true;
	size_t nc = *cap ? *cap : 8;
	while (nc < need) nc *= 2;
	void* np = realloc (*pp, nc * esz);
	if (!np) return false;
	*pp = np;
	*cap = nc;
	return true;
}


//
//	dedup hash
//

//NOTE: hash-only comparison, no memcmp re-verify: a 64-bit collision across
//NOTE: <= 500 frames is ~1e-14, and exact-match is the honest default for
//NOTE: static windows — an animating one differs every frame anyway.
static uint64_t
rec_hash (const uint8_t* px, size_t w, size_t h)
{
	uint64_t fnv = 0xcbf29ce484222325ull;
	//NOTE: dimensions in the hash too: same pixels at different sizes are
	//NOTE: different frames.
	for (int i = 0; i < 2; i++) {
		uint64_t v = i ? (uint64_t) h : (uint64_t) w;
		for (int b = 0; b < 8; b++) {
			fnv ^= (v >> (b * 8)) & 0xff;
			fnv *= 0x100000001b3ull;
		}
	}
	//NOTE: eight bytes a round, not FNV's byte-at-a-time chain: a recorded
	//NOTE session hashes every pixel of every frame it looks at, and a 4K window
	//NOTE is tens of megabytes. The rotate keeps the order of the chunks (a sum
	//NOTE would not), and one avalanche at the end puts the whole frame in the
	//NOTE low bits. The mix is its own — the hash is compared across frames of
	//NOTE one process and never stored or sent, so all that has to hold is that
	//NOTE the same pixels give the same number.
	size_t n = w * h * 4;
	size_t i = 0;
	for (; i + 8 <= n; i += 8) {
		uint64_t v;
		memcpy (&v, px + i, sizeof v);
		fnv ^= v;
		fnv = (fnv << 27) | (fnv >> 37);
		fnv *= 0x2545F4914F6CDD1Dull;
	}
	for (; i < n; i++) {
		fnv ^= px[i];
		fnv *= 0x100000001b3ull;
	}
	fnv ^= fnv >> 33;
	fnv *= 0xff51afd7ed558ccdull;
	fnv ^= fnv >> 33;
	return fnv;
}


//
//	capture path (agent thread)
//

// The frontmost window of the scoped set, or NULL. Static buffer, agent thread
// only; copy what you need before the next call.
static struct wintest_window*
rec_front (void)
{
	static struct wintest_window wins[WINTEST_MAX_WINDOWS];
	ssize_t n = wintest_list_windows (wins, WINTEST_MAX_WINDOWS);
	if (n <= 0) return NULL;
	for (ssize_t i = 0; i < n; i++)
		if (wins[i].front)
			return &wins[i];
	return NULL;
}


// One capture attempt for a trigger: resolve the front window, grab real
// pixels, dedup-check, apply the scale policy, encode PNG, append the frame
// (or a note). Runs on the agent thread only.
static void
rec_grab (enum wintest_rec_trigger trig, ULONGLONG seq, bool before)
{
	EnterCriticalSection (&rec_cs);
	if (!rec.active) {
		LeaveCriticalSection (&rec_cs);
		return;
	}
	if (rec.nframes >= (size_t) rec.max_frames) {
		rec.capped = true;
		LeaveCriticalSection (&rec_cs);
		return;
	}
	if (rec.total_bytes >= WINTEST_REC_HARD_BYTES) {
		rec.hard_capped = true;
		LeaveCriticalSection (&rec_cs);
		return;
	}
	double scale = rec.scale;
	ULONGLONG t = GetTickCount64 ();
	rec.last_shot = t;
	LeaveCriticalSection (&rec_cs);

	struct wintest_window* front = rec_front ();
	if (!front) {
		//NOTE: no window to target (app closed between triggers): count it
		//NOTE: and move on, the session continues.
		EnterCriticalSection (&rec_cs);
		rec.skipped++;
		LeaveCriticalSection (&rec_cs);
		return;
	}
	HWND hwnd = front->hwnd;
	char title[sizeof front->title];
	snprintf (title, sizeof title, "%s", front->title);

	struct wintest_bmp bmp = { 0 };
	if (wintest_capture_window (hwnd, &bmp)) {
		EnterCriticalSection (&rec_cs);
		rec.skipped++;
		LeaveCriticalSection (&rec_cs);
		return;
	}

	//NOTE: dedup on the real pixels, before scaling: the scale is lossy and
	//NOTE: may change mid-session, so scaled frames are not comparable.
	uint64_t hash = rec_hash (bmp.px, bmp.w, bmp.h);
	int real_w = (int) bmp.w;
	int real_h = (int) bmp.h;

	EnterCriticalSection (&rec_cs);
	if (!rec.active) {
		LeaveCriticalSection (&rec_cs);
		free (bmp.px);
		return;
	}
	//NOTE: dedup is per window: identical pixels in a different window
	//NOTE: (two instances of one app, a dialog beside its parent) are a
	//NOTE: different fact and must be kept, not marked a duplicate.
	size_t dup_of = (size_t) -1;
	for (size_t i = 0; i < rec.nframes; i++) {
		const struct wintest_rec_frame* k = &rec.frames[i];
		if (k->dup || k->hash != hash || k->hwnd != hwnd) continue;
		dup_of = i;
		break;
	}
	if (dup_of != (size_t) -1) {
		//NOTE: a duplicate keeps its slot — time, trigger, window — so
		//NOTE: capture_frame can serve it as a copy of the frame it matches.
		if (rec_grow ((void**) &rec.frames, &rec.fcap, rec.nframes + 1, sizeof *rec.frames)) {
			struct wintest_rec_frame f = { NULL, 0, t, hwnd, { 0 }, real_w, real_h,
						(int) bmp.w, (int) bmp.h, scale,
						scale < 1.0, trig, seq, before,
						hash, true, dup_of };
			snprintf (f.title, sizeof f.title, "%s", title);
			rec.frames[rec.nframes++] = f;
			rec.duplicates++;
		} else {
			rec.skipped++;
		}
		LeaveCriticalSection (&rec_cs);
		free (bmp.px);
		return;
	}

	//NOTE: past the soft cap, keep halving so a long recording stays
	//NOTE: deliverable (capture's policy); the manifest reports it.
	if (rec.total_bytes >= WINTEST_REC_SOFT_BYTES && scale > WINTEST_MIN_SCALE) {
		scale /= 2.0;
		rec.scale = scale;
	}
	LeaveCriticalSection (&rec_cs);

	bool scaled_down = scale < 1.0;
	if (scaled_down && wintest_bmp_scale (&bmp, scale)) {
		//NOTE: the scale could not be done (out of memory): keep the frame at
		//NOTE its real size rather than promise one the pixels do not have.
		//NOTE The manifest and the frame text both quote the size and the
		//NOTE factor, and an agent aiming a click at "half size" coordinates
		//NOTE would land outside the window.
		scaled_down = false;
		scale = 1.0;
	}
	uint8_t* png = NULL;
	size_t len = 0;
	int rc = wintest_bmp_png (&bmp, &png, &len);
	free (bmp.px);
	if (rc) {
		EnterCriticalSection (&rec_cs);
		rec.skipped++;
		LeaveCriticalSection (&rec_cs);
		return;
	}

	EnterCriticalSection (&rec_cs);
	if (rec_grow ((void**) &rec.frames, &rec.fcap, rec.nframes + 1, sizeof *rec.frames)) {
		struct wintest_rec_frame f = { png, len, t, hwnd, { 0 }, real_w, real_h,
						(int) bmp.w, (int) bmp.h, scale, scaled_down,
						trig, seq, before, hash, false, 0 };
		snprintf (f.title, sizeof f.title, "%s", title);
		rec.frames[rec.nframes++] = f;
		rec.total_bytes += len;
	} else {
		//NOTE: OOM on the record: keep the session alive without this
		//NOTE: frame rather than lose it all.
		free (png);
		rec.skipped++;
	}
	LeaveCriticalSection (&rec_cs);
}


//
//	tick and shot jobs
//

void
wintest_rec_tick (void)
{
	if (!rec_inited) return;
	EnterCriticalSection (&rec_cs);
	if (!rec.active || !rec.every_ms) {
		LeaveCriticalSection (&rec_cs);
		return;
	}
	ULONGLONG now = GetTickCount64 ();
	if (rec.last_shot && now - rec.last_shot < (ULONGLONG) rec.every_ms) {
		LeaveCriticalSection (&rec_cs);
		return;
	}
	LeaveCriticalSection (&rec_cs);
	rec_grab (REC_TIME, 0, false);
}


struct wintest_rec_shotjob {
	enum wintest_rec_trigger trig;
	ULONGLONG seq;
	bool before;
};


static int
wintest_rec_shot_jobfn (void* a)
{
	struct wintest_rec_shotjob* j = (struct wintest_rec_shotjob*) a;
	rec_grab (j->trig, j->seq, j->before);
	return 0;
}


void
wintest_rec_shot (enum wintest_rec_trigger trig, ULONGLONG seq, bool before)
{
	if (!rec_inited) return;
	EnterCriticalSection (&rec_cs);
	if (!rec.active) {
		LeaveCriticalSection (&rec_cs);
		return;
	}
	//NOTE: the action-trigger config lives here, not in tools.c: an unwanted
	//NOTE: before/after shot never even posts its job.
	if (trig == REC_ACTION &&
	    ((before && !rec.cap_before) || (!before && !rec.cap_after))) {
		LeaveCriticalSection (&rec_cs);
		return;
	}
	LeaveCriticalSection (&rec_cs);
	struct wintest_rec_shotjob j = { trig, seq, before };
	wintest_agent_run (wintest_rec_shot_jobfn, &j, sizeof j);
}


//
//	session control
//

void
wintest_rec_init (void)
{
	if (rec_inited) return;
	InitializeCriticalSection (&rec_cs);
	memset (&rec, 0, sizeof rec);
	//NOTE: the scale is set at begin and read only while a recording is active,
	//NOTE so a zeroed one here is never seen.
	rec_inited = true;
}


void
wintest_rec_free (void)
{
	if (!rec_inited) return;
	EnterCriticalSection (&rec_cs);
	free (rec.frames);
	free (rec.events);
	rec_keep_free ();
	memset (&rec, 0, sizeof rec);
	LeaveCriticalSection (&rec_cs);
	//NOTE: the critical section is never deleted. Every entry point tests
	//NOTE rec_inited *outside* the lock and then enters it, so a thread that
	//NOTE read it a moment ago can still be on its way in — and entering a
	//NOTE deleted section is undefined. Freeing the state is enough: with
	//NOTE rec.active false nothing else touches the arrays.
	rec_inited = false;
}


bool
wintest_rec_active (void)
{
	if (!rec_inited) return false;
	EnterCriticalSection (&rec_cs);
	bool a = rec.active;
	LeaveCriticalSection (&rec_cs);
	return a;
}


int
wintest_rec_begin (int every_ms, bool cap_before, bool cap_after, int max_frames)
{
	if (!rec_inited) return -1;
	EnterCriticalSection (&rec_cs);
	if (rec.active) {
		LeaveCriticalSection (&rec_cs);
		return -1;
	}
	free (rec.frames);
	free (rec.events);
	//NOTE: a new session replaces any kept frames from a previous one.
	rec_keep_free ();
	memset (&rec, 0, sizeof rec);
	rec.scale = wintest_scale > 0.0 ? wintest_scale : 1.0;
	rec.every_ms = every_ms;
	rec.cap_before = cap_before;
	rec.cap_after = cap_after;
	rec.max_frames = max_frames;
	rec.t0 = GetTickCount64 ();
	rec.last_shot = 0;
	rec.active = true;
	LeaveCriticalSection (&rec_cs);
	return 0;
}


ULONGLONG
wintest_rec_event (const char* tool, const char* detail, HWND hwnd)
{
	if (!rec_inited) return 0;
	EnterCriticalSection (&rec_cs);
	if (!rec.active) {
		LeaveCriticalSection (&rec_cs);
		return 0;
	}
	if (!rec_grow ((void**) &rec.events, &rec.ecap, rec.nevents + 1, sizeof *rec.events)) {
		LeaveCriticalSection (&rec_cs);
		return 0;
	}
	struct wintest_rec_event e = { 0 };
	e.seq = ++rec.next_seq;
	e.t = GetTickCount64 ();
	snprintf (e.tool, sizeof e.tool, "%s", tool);
	snprintf (e.detail, sizeof e.detail, "%s", detail ? detail : "");
	e.hwnd = hwnd;
	e.rc = -1;
	rec.events[rec.nevents++] = e;
	LeaveCriticalSection (&rec_cs);
	return e.seq;
}


void
wintest_rec_set_rc (ULONGLONG seq, int rc)
{
	if (!rec_inited || !seq) return;
	EnterCriticalSection (&rec_cs);
	for (size_t i = 0; i < rec.nevents; i++)
		if (rec.events[i].seq == seq) {
			rec.events[i].rc = rc;
			break;
		}
	LeaveCriticalSection (&rec_cs);
}


int
wintest_rec_stop (struct wintest_rec_result* out)
{
	//NOTE: the only entry point with no out-parameter check of its own; a NULL
	//NOTE here would be a memset into nothing.
	if (!rec_inited || !out) return -1;
	EnterCriticalSection (&rec_cs);
	if (!rec.active) {
		LeaveCriticalSection (&rec_cs);
		return -1;
	}
	rec.active = false;
	memset (out, 0, sizeof *out);
	out->frames = rec.frames;
	out->nframes = rec.nframes;
	out->events = rec.events;
	out->nevents = rec.nevents;
	out->total_bytes = rec.total_bytes;
	out->final_scale = rec.scale;
	out->capped = rec.capped;
	out->hard_capped = rec.hard_capped;
	out->skipped = rec.skipped;
	out->duplicates = rec.duplicates;
	out->t0 = rec.t0;
	memset (&rec, 0, sizeof rec);
	LeaveCriticalSection (&rec_cs);
	return 0;
}


void
wintest_rec_result_free (struct wintest_rec_result* r)
{
	if (!r) return;
	for (size_t i = 0; i < r->nframes; i++)
		free (r->frames[i].png);
	free (r->frames);
	free (r->events);
	memset (r, 0, sizeof *r);
}


//
//	frame retention for capture_frame
//

void
wintest_rec_keep (struct wintest_rec_result* r)
{
	if (!rec_inited || !r) return;
	EnterCriticalSection (&rec_cs);
	rec_keep_free ();
	kept.frames = r->frames;
	kept.nframes = r->nframes;
	kept.t0 = r->t0;		//NOTE: capture_frame's t=+ lines are relative to it
	//NOTE: the caller's result_free must not touch the frames twice.
	r->frames = NULL;
	r->nframes = 0;
	LeaveCriticalSection (&rec_cs);
}


size_t
wintest_rec_frame_count (void)
{
	if (!rec_inited) return 0;
	EnterCriticalSection (&rec_cs);
	size_t n = rec.active ? rec.nframes : kept.nframes;
	LeaveCriticalSection (&rec_cs);
	return n;
}


int
wintest_rec_get_frame (size_t n, struct wintest_rec_frame_ref* out)
{
	if (!rec_inited || !n || !out) return -1;
	EnterCriticalSection (&rec_cs);
	//NOTE: a live session's frames are appended under this same critical
	//NOTE: section, so reading one here is safe from the server thread.
	const struct wintest_rec_frame* src = NULL;
	size_t cnt = 0;
	if (rec.active) {
		src = rec.frames;
		cnt = rec.nframes;
	} else {
		src = kept.frames;
		cnt = kept.nframes;
	}
	int rc = -1;
	if (n <= cnt) {
		const struct wintest_rec_frame* f = &src[n - 1];
		//NOTE: a duplicate stores no pixels: the image (and its sizes, which
		//NOTE: the copy carries) is the one it duplicates.
		const struct wintest_rec_frame* img = f->dup ? &src[f->dup_of] : f;
		uint8_t* png = malloc (img->len ? img->len : 1);
		if (png) {
			memcpy (png, img->png, img->len);
			out->png = png;
			out->len = img->len;
			//NOTE: relative to the session start, like the manifest's t=+ lines.
			out->t = f->t - (rec.active ? rec.t0 : kept.t0);
			out->hwnd = f->hwnd;
			snprintf (out->title, sizeof out->title, "%s", f->title);
			out->real_w = img->real_w;
			out->real_h = img->real_h;
			out->img_w = img->img_w;
			out->img_h = img->img_h;
			out->scale = img->scale;
			out->scaled_down = img->scaled_down;
			out->trigger = f->trigger;
			out->action_seq = f->action_seq;
			out->before = f->before;
			out->dup = f->dup;
			out->dup_of = f->dup_of;
			rc = 0;
		}
	}
	LeaveCriticalSection (&rec_cs);
	return rc;
}
