// wintest text extraction: window title, child-control texts via WM_GETTEXT,
// and a UI Automation peek (name/value of the window and its direct children).
// Runs as a job on the agent thread; COM is initialized once, there.

//NOTE: instantiate the UIA CLSID/IID data in this TU (the only user of them).
#define INITGUID
#include "wintest.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <objbase.h>
#include <oleauto.h>
//NOTE: w64devkit's uiautomationclient.h only emits its lpVtbl helper macros
//NOTE: when COBJMACROS is defined (its static-inline wrappers are nested
//NOTE: inside that #ifdef), so the client-side C API needs this.
#define COBJMACROS
#include <uiautomation.h>


//NOTE: one apartment init per process is enough; the agent thread is the only
//NOTE: COM user. RPC_E_CHANGED_MODE means something already initialized COM
//NOTE: with another model — UIA works with either, so carry on.
static bool wintest_com_ready;

static IUIAutomation* wintest_uia;


static void
wintest_com_init (void)
{
	if (wintest_com_ready) return;
	wintest_com_ready = true;
	HRESULT hr = CoInitializeEx (NULL, COINIT_APARTMENTTHREADED);
	if (FAILED (hr) && hr != RPC_E_CHANGED_MODE) return;
	hr = CoCreateInstance (&CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER, &IID_IUIAutomation,
			       (void**) &wintest_uia);
	if (FAILED (hr)) wintest_uia = NULL;
}


// Append one control/text line, bounded. Returns bytes written so far.
static size_t
wintest_append (char* out, size_t cap, size_t n, const char* fmt, ...)
{
	if (n >= cap - 1) return n;
	va_list ap;
	va_start (ap, fmt);
	int k = vsnprintf (out + n, cap - n, fmt, ap);
	va_end (ap);
	if (k < 0) return n;
	return n + (size_t) k < cap - 1 ? n + (size_t) k : cap - 1;
}


struct wintest_child_ctx {
	char* out;
	size_t cap;
	size_t n;
	size_t count;
};


static BOOL CALLBACK
wintest_child_cb (HWND hwnd, LPARAM lp)
{
	struct wintest_child_ctx* ctx = (struct wintest_child_ctx*) lp;
	if (ctx->count >= 200) return FALSE;
	ctx->count++;

	char cls[256] = { 0 };
	GetClassNameA (hwnd, cls, (int) sizeof cls);

	//NOTE: WM_GETTEXT to another process can hang on a wedged app; bound it.
	//NOTE: WM_GETTEXT copies ANSI text (the system marshals the window's
	//NOTE: UTF-16 text down for us), so read it into a char buffer; reading the
	//NOTE: bytes back as UTF-16 garbled every control label into CJK mojibake.
	//NOTE: Non-ANSI characters come through as '?'; the UIA peek below carries
	//NOTE: the Unicode names.
	char text[1024] = { 0 };
	DWORD_PTR result = 0;
	SendMessageTimeout (hwnd, WM_GETTEXT, (WPARAM) (sizeof text - 1), (LPARAM) text,
			    SMTO_ABORTIFHUNG, 300, &result);

	ctx->n = wintest_append (ctx->out, ctx->cap, ctx->n, "  control hwnd=%llu class=%s text=\"%s\"\n",
				 (unsigned long long) (intptr_t) hwnd, cls, text);
	return TRUE;
}


// UIA property of an element as a malloc'd UTF-8 string, or NULL.
static char*
wintest_uia_string (IUIAutomationElement* el, int property_id)
{
	VARIANT v;
	VariantInit (&v);
	HRESULT hr = IUIAutomationElement_GetCurrentPropertyValue (el, property_id, &v);
	if (FAILED (hr)) return NULL;
	char* s = NULL;
	if (v.vt == VT_BSTR && V_BSTR (&v)) {
		int n = WideCharToMultiByte (CP_UTF8, 0, V_BSTR (&v), -1, NULL, 0, NULL, NULL);
		if (n > 0) {
			s = malloc ((size_t) n);
			if (s) WideCharToMultiByte (CP_UTF8, 0, V_BSTR (&v), -1, s, n, NULL, NULL);
		}
	}
	VariantClear (&v);
	return s;
}


static void
wintest_uia_peek (HWND hwnd, char* out, size_t cap, size_t* n)
{
	wintest_com_init ();
	if (!wintest_uia) {
		*n = wintest_append (out, cap, *n, "  (UIA unavailable)\n");
		return;
	}
	IUIAutomationElement* el = NULL;
	if (FAILED (IUIAutomation_ElementFromHandle (wintest_uia, hwnd, &el)) || !el) {
		*n = wintest_append (out, cap, *n, "  (UIA: no element)\n");
		return;
	}

	char* name = wintest_uia_string (el, UIA_NamePropertyId);
	char* value = wintest_uia_string (el, UIA_ValueValuePropertyId);
	*n = wintest_append (out, cap, *n, "  uia name=\"%s\" value=\"%s\"\n",
			     name ? name : "", value ? value : "");
	free (name);
	free (value);

	// One level of children, capped.
	IUIAutomationCondition* cond = NULL;
	IUIAutomationElementArray* kids = NULL;
	if (SUCCEEDED (IUIAutomation_CreateTrueCondition (wintest_uia, &cond)) && cond &&
	    SUCCEEDED (IUIAutomationElement_FindAll (el, TreeScope_Children, cond, &kids))) {
		int nk = 0;
		IUIAutomationElementArray_get_Length (kids, &nk);
		if (nk > 30) nk = 30;
		for (int i = 0; i < nk; i++) {
			IUIAutomationElement* k = NULL;
			if (FAILED (IUIAutomationElementArray_GetElement (kids, i, &k)) || !k)
				continue;
			char* kn = wintest_uia_string (k, UIA_NamePropertyId);
			char* kv = wintest_uia_string (k, UIA_ValueValuePropertyId);
			if (kn || kv)
				*n = wintest_append (out, cap, *n, "  uia child name=\"%s\" value=\"%s\"\n",
						     kn ? kn : "", kv ? kv : "");
			free (kn);
			free (kv);
			IUIAutomationElement_Release (k);
		}
		IUIAutomationElementArray_Release (kids);
	}
	if (cond) IUIAutomationCondition_Release (cond);
	IUIAutomationElement_Release (el);
}


int
wintest_get_text (HWND hwnd, char* out, size_t cap, size_t* len_out)
{
	if (!out || cap < 2) return -1;
	size_t n = 0;

	char title[512] = { 0 };
	GetWindowTextA (hwnd, title, (int) sizeof title);
	char cls[256] = { 0 };
	GetClassNameA (hwnd, cls, (int) sizeof cls);
	n = wintest_append (out, cap, n, "window title=\"%s\" class=%s\n", title, cls);

	struct wintest_child_ctx ctx = { out, cap, n, 0 };
	EnumChildWindows (hwnd, wintest_child_cb, (LPARAM) &ctx);
	n = ctx.n;

	wintest_uia_peek (hwnd, out, cap, &n);

	if (len_out) *len_out = n;
	return 0;
}
