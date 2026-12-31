// wintest audio muting: every app wintest launches is muted at the OS audio
// subsystem, so a game or media app on the private desktop cannot make sound on
// the user's speakers. This is neither a hook surface nor an MCP tool: a
// background watcher thread enumerates the render endpoints' audio sessions,
// matches each session's process against the pids of the launched apps, and
// mutes the matches. It re-sweeps on an interval, so audio that begins later is
// muted too — sessions are created lazily, when an app first plays.
//
//NOTE: the mechanism is Core Audio's per-session volume. An audio session object
//NOTE QIs to ISimpleAudioVolume, whose SetMute mutes that one session; the same
//NOTE object QIs to IAudioSessionControl2 for GetProcessId, the match key. The
//NOTE user's own sessions — pids wintest did not launch — are never touched, and
//NOTE the whole device is left alone: muting is per-session, never per-endpoint.

//NOTE: instantiate the MMDevice and audio-policy CLSIDs/IIDs in this TU (the
//NOTE only user of them); DECLSPEC_SELECTANY keeps a library's copy from
//NOTE colliding. There is no libaudiopolicy to link against, so defining the
//NOTE GUIDs here is the route — ole32's CoCreateInstance resolves the CLSID
//NOTE through the registry at run time, no import library needed.
#define INITGUID
#include "wintest.h"

#include <stdio.h>

#include <objbase.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <audioclient.h>


//NOTE: the audio headers ship both COBJMACROS helper macros and same-named
//NOTE static-inline twins for every method; going through lpVtbl directly is the
//NOTE one stable surface and sidesteps the ambiguity, so COBJMACROS is not set.

//NOTE: how long between sweeps. Short enough that an app which starts playing
//NOTE right after launch is muted within about this long; while no app runs the
//NOTE sweep is skipped entirely, so an idle server pays only the sleep.
#ifndef WINTEST_AUDIO_INTERVAL_MS
	#define WINTEST_AUDIO_INTERVAL_MS	500
#endif

//NOTE: the watcher sleeps in slices this long, so wintest_audio_stop returns
//NOTE quickly instead of waiting out a whole interval.
#ifndef WINTEST_AUDIO_SLICE_MS
	#define WINTEST_AUDIO_SLICE_MS		25
#endif

// A generous ceiling on the launched-app pid set a sweep matches against: one
// entry per process in every live launch tree.
#ifndef WINTEST_AUDIO_PID_MAX
	#define WINTEST_AUDIO_PID_MAX		256
#endif


static HANDLE wintest_audio_thread;
static volatile bool wintest_audio_run;


// True when pid is one of the npids launched-app pids.
static bool
wintest_audio_is_app (const DWORD* pids, size_t npids, DWORD pid)
{
	for (size_t i = 0; i < npids; i++)
		if (pids[i] == pid)
			return true;
	return false;
}


// One pass over the active render endpoints, muting every session whose process
// is in pids[0..npids). A session that plays on several devices is muted on each.
static void
wintest_audio_mute_sweep (const DWORD* pids, size_t npids)
{
	IMMDeviceEnumerator* en = NULL;
	if (FAILED (CoCreateInstance (&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
				      &IID_IMMDeviceEnumerator, (void**) &en)) || !en)
		return;

	IMMDeviceCollection* coll = NULL;
	if (SUCCEEDED (en->lpVtbl->EnumAudioEndpoints (en, eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
		UINT ndev = 0;
		if (SUCCEEDED (coll->lpVtbl->GetCount (coll, &ndev))) {
			for (UINT d = 0; d < ndev; d++) {
				IMMDevice* dev = NULL;
				if (FAILED (coll->lpVtbl->Item (coll, d, &dev)) || !dev)
					continue;
				IAudioSessionManager2* sm = NULL;
				if (SUCCEEDED (dev->lpVtbl->Activate (dev, &IID_IAudioSessionManager2,
								      CLSCTX_ALL, NULL, (void**) &sm)) && sm) {
					IAudioSessionEnumerator* se = NULL;
					if (SUCCEEDED (sm->lpVtbl->GetSessionEnumerator (sm, &se)) && se) {
						int nsess = 0;
						if (SUCCEEDED (se->lpVtbl->GetCount (se, &nsess))) {
							for (int s = 0; s < nsess; s++) {
								IAudioSessionControl* ctrl = NULL;
								if (FAILED (se->lpVtbl->GetSession (se, s, &ctrl)) || !ctrl)
									continue;
								IAudioSessionControl2* ctrl2 = NULL;
								if (SUCCEEDED (ctrl->lpVtbl->QueryInterface (ctrl,
									    &IID_IAudioSessionControl2, (void**) &ctrl2)) && ctrl2) {
									DWORD pid = 0;
									if (SUCCEEDED (ctrl2->lpVtbl->GetProcessId (ctrl2, &pid))
									    && pid && wintest_audio_is_app (pids, npids, pid)) {
										ISimpleAudioVolume* sav = NULL;
										if (SUCCEEDED (ctrl->lpVtbl->QueryInterface (ctrl,
											    &IID_ISimpleAudioVolume, (void**) &sav)) && sav) {
											sav->lpVtbl->SetMute (sav, TRUE, NULL);
											sav->lpVtbl->Release (sav);
										}
									}
									ctrl2->lpVtbl->Release (ctrl2);
								}
								ctrl->lpVtbl->Release (ctrl);
							}
						}
						se->lpVtbl->Release (se);
					}
					sm->lpVtbl->Release (sm);
				}
				dev->lpVtbl->Release (dev);
			}
		}
		coll->lpVtbl->Release (coll);
	}
	en->lpVtbl->Release (en);
}


static DWORD WINAPI
wintest_audio_thread_fn (void* arg)
{
	(void) arg;
	//NOTE: a background worker with its own apartment; every COM call here is
	//NOTE synchronous and returns on this thread, so no message pump is ever
	//NOTE needed. STA matches the agent thread's apartment (text.c) and the
	//NOTE proven per-process-mute pattern; the watcher never registers an event
	//NOTE sink, so nothing would ask it to pump.
	if (FAILED (CoInitializeEx (NULL, COINIT_APARTMENTTHREADED)))
		return 0;

	DWORD pids[WINTEST_AUDIO_PID_MAX];
	while (wintest_audio_run) {
		size_t n = wintest_app_pids (pids, WINTEST_AUDIO_PID_MAX);
		if (n > 0)
			wintest_audio_mute_sweep (pids, n);
		//NOTE: sleep in slices so a stop is noticed within a slice or two.
		for (int elapsed = 0; elapsed < WINTEST_AUDIO_INTERVAL_MS && wintest_audio_run;
		     elapsed += WINTEST_AUDIO_SLICE_MS)
			Sleep (WINTEST_AUDIO_SLICE_MS);
	}

	CoUninitialize ();
	return 0;
}


void
wintest_audio_start (void)
{
	if (wintest_audio_thread)
		return;		//NOTE: already running; a second start is a no-op.
	wintest_audio_run = true;
	wintest_audio_thread = CreateThread (NULL, 0, wintest_audio_thread_fn, NULL, 0, NULL);
	if (!wintest_audio_thread) {
		wintest_audio_run = false;
		fprintf (stderr, "wintest: cannot start the audio-mute watcher (err %lu); "
			 "launched apps will not be muted\n", (unsigned long) GetLastError ());
	}
}


void
wintest_audio_stop (void)
{
	if (!wintest_audio_thread)
		return;
	wintest_audio_run = false;
	//NOTE: the watcher checks its flag every slice, so it lands here within a
	//NOTE slice or two; the bound only guards against a COM call that never
	//NOTE returns, which must not hold the whole shutdown. If it does expire the
	//NOTE handle is closed and the thread dies with the process a moment later.
	WaitForSingleObject (wintest_audio_thread, 2000);
	CloseHandle (wintest_audio_thread);
	wintest_audio_thread = NULL;
}
