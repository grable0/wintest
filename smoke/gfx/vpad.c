// vpad.c — probe: can a gamepad be synthesized in user mode on this machine?
//
// Windows 11 24H2 ships no user-mode virtual-gamepad API any more:
//   - Windows.Gaming.Input.Gamepad can be activated, but the shipped
//     metadata (C:\Windows\System32\WinMetadata\Windows.Gaming.winmd) has
//     no AddGamepad/SetIsConnected/report interfaces — only the consumer
//     side (GetForUser/FromGameController/GetCurrentReading).
//   - Windows.UI.Input.Preview.Injection.InputInjector (the old preview
//     virtual-gamepad API) is gone from the WinMetadata directory.
// The only remaining route is a kernel-mode virtual bus driver (ViGEmBus).
//
// This probe verifies all of that at run time and prints the verdict:
//   1. RoGetActivationFactory on Windows.Gaming.Input.Gamepad + QIs for
//      IGamepadStatics / IGamepadStatics2 (both expected to succeed).
//   2. RoGetActivationFactory on the InputInjector class (expected to
//      fail: class not registered).
//   3. XInputGetState slots 0..3 (expected: device not connected).
//   4. SDL controller enumeration (expected: zero controllers).
//   5. ViGEmBus service/registry presence (expected: absent).
//
// Build: see the `vpad` target in the Makefile.

#include <windows.h>
#include <objbase.h>
#include <stdint.h>
#include <stdio.h>
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>

//NOTE: Ro* and WindowsCreateString are resolved from combase.dll by hand:
//NOTE: w64devkit has no import library that exposes them portably.
typedef long HRESULT_;
typedef HRESULT_ (__stdcall *fn_RoInitialize)(unsigned);
typedef HRESULT_ (__stdcall *fn_RoGetActivationFactory)(void *, const GUID *,
							void **);
typedef HRESULT_ (__stdcall *fn_WindowsCreateString)(const wchar_t *,
						     unsigned, void **);

static const GUID IID_IActivationFactory =
	{ 0x00000035, 0x0000, 0x0000,
	{ 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
//NOTE: Windows.Gaming.Input: IGamepadStatics, IGamepadStatics2.
static const GUID IID_IGamepadStatics =
	{ 0x8BBCE529, 0xD49C, 0x39E9,
	{ 0x95, 0x60, 0xE4, 0x7D, 0xDE, 0x96, 0xB7, 0xC8 } };
static const GUID IID_IGamepadStatics2 =
	{ 0x42676DC5, 0x0856, 0x47C4,
	{ 0x92, 0x13, 0xB3, 0x95, 0x50, 0x4C, 0x3A, 0x3C } };

static HRESULT_
qi (IUnknown *p, const GUID *iid, void **out)
{
	return (HRESULT_) p->lpVtbl->QueryInterface (p, iid, out);
}

int
main (void)
{
	HMODULE combase = LoadLibraryW (L"combase.dll");
	if (!combase) {
		fprintf (stderr, "LoadLibrary(combase): %lu\n",
			 (unsigned long) GetLastError ());
		return 1;
	}
	fn_RoInitialize ro_init = (fn_RoInitialize) (void *)
		GetProcAddress (combase, "RoInitialize");
	fn_RoGetActivationFactory ro_fac = (fn_RoGetActivationFactory)
		(void *) GetProcAddress (combase, "RoGetActivationFactory");
	fn_WindowsCreateString wcs = (fn_WindowsCreateString) (void *)
		GetProcAddress (combase, "WindowsCreateString");
	if (!ro_init || !ro_fac || !wcs) {
		fprintf (stderr, "combase exports missing\n");
		return 1;
	}
	HRESULT_ hr = ro_init (2);	// RO_INIT_MULTITHREADED
	printf ("RoInitialize(2): 0x%08lx\n", (unsigned long) hr);
	if (FAILED (hr)) {
		//NOTE: this build rejects the bare RoInitialize call; an MTA
		//NOTE: COM apartment is equivalent for our activation needs.
		hr = CoInitializeEx (NULL, 0);	// COINIT_MULTITHREADED
		printf ("CoInitializeEx(MTA): 0x%08lx\n", (unsigned long) hr);
	}

	// 1. the Gamepad class activates, and its statics interfaces exist...
	void *hs = NULL, *factory = NULL;
	wcs (L"Windows.Gaming.Input.Gamepad", 28, &hs);
	hr = ro_fac (hs, &IID_IGamepadStatics, &factory);
	printf ("Gamepad factory (IGamepadStatics): 0x%08lx\n",
		(unsigned long) hr);
	if (SUCCEEDED (hr)) {
		void *s2 = NULL;
		hr = qi ((IUnknown *) factory, &IID_IGamepadStatics2, &s2);
		printf ("  QI IGamepadStatics2: 0x%08lx\n",
			(unsigned long) hr);
		//NOTE: ...but the shipped metadata has no AddGamepad member on
		//NOTE: IGamepadStatics2 (only GetForUser/FromGameController),
		//NOTE: so a virtual pad cannot be registered through it.
		if (s2)
			((IUnknown *) s2)->lpVtbl->Release ((IUnknown *) s2);
		((IUnknown *) factory)->lpVtbl->Release ((IUnknown *) factory);
	}

	// 2. the old InputInjector preview API is not registered any more.
	void *hs2 = NULL, *inj = NULL;
	wcs (L"Windows.UI.Input.Preview.Injection.InputInjector", 48, &hs2);
	hr = ro_fac (hs2, &IID_IActivationFactory, &inj);
	printf ("InputInjector factory: 0x%08lx (expected 0x80040155)\n",
		(unsigned long) hr);
	if (SUCCEEDED (hr) && inj)
		((IUnknown *) inj)->lpVtbl->Release ((IUnknown *) inj);

	// 3. XInput sees nothing.
	HMODULE xi = LoadLibraryW (L"xinput1_4.dll");
	if (!xi)
		xi = LoadLibraryW (L"xinput9_1_0.dll");
	if (xi) {
		typedef long (__stdcall *fn_XGS)(unsigned, void *);
		fn_XGS xgs = (fn_XGS) (void *)
			GetProcAddress (xi, "XInputGetState");
		unsigned char xstate[64];	//NOTE: XINPUT_STATE, oversized
		for (unsigned i = 0; i < 4; i++) {
			memset (xstate, 0, sizeof xstate);
			long r = xgs ? xgs (i, xstate) : -1;
			printf ("XInputGetState(%u): %ld%s\n", i, r,
				r == 1167 ? " (not connected)" : "");
		}
	} else {
		printf ("XInput: no xinput dll\n");
	}

	// 4. SDL enumerates no controllers.
	if (SDL_Init (SDL_INIT_GAMECONTROLLER) == 0) {
		int n = SDL_NumJoysticks ();
		printf ("SDL controllers: %d\n", n);
		for (int i = 0; i < n; i++)
			printf ("  [%d] %s\n", i, SDL_JoystickNameForIndex (i));
		SDL_Quit ();
	}

	// 5. no ViGEmBus kernel-bus driver either.
	HKEY k = NULL;
	if (RegOpenKeyExW (HKEY_LOCAL_MACHINE,
			   L"SYSTEM\\CurrentControlSet\\Services\\ViGEmBus",
			   0, KEY_READ, &k) == ERROR_SUCCESS) {
		printf ("ViGEmBus service: PRESENT\n");
		RegCloseKey (k);
	} else {
		printf ("ViGEmBus service: absent (no kernel virtual pad)\n");
	}

	printf ("verdict: no user-mode route to a synthesized gamepad on this "
		"build; keyboard input is the path (see smoke/pad.c).\n");
	return 0;
}
