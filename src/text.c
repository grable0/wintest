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
	HRESULT hr = CoInitializeEx (NULL, COINIT_APARTMENTTHREADED);
	if (FAILED (hr) && hr != RPC_E_CHANGED_MODE) {
		//NOTE: the apartment is not up: UIA cannot be created, but the flag
		//NOTE is left alone so a later call can try again. Setting it here
		//NOTE (as it used to be) turned one failed init into "UIA is off for
		//NOTE: the rest of the session", including when the failure was a
		//NOTE transient the next call would not have met.
		return;
	}
	hr = CoCreateInstance (&CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER, &IID_IUIAutomation,
			       (void**) &wintest_uia);
	if (FAILED (hr)) wintest_uia = NULL;
	//NOTE: the apartment is initialized whether or not the instance came up, and
	//NOTE CoUninitialize is never called: the flag says "this thread did its
	//NOTE apartment init", not "UIA works".
	wintest_com_ready = true;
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
	if (ctx->count >= WINTEST_TEXT_CHILD_CAP) return FALSE;
	ctx->count++;

	char cls[WINTEST_CLASS_CAP] = { 0 };
	GetClassNameA (hwnd, cls, (int) sizeof cls);

	//NOTE: WM_GETTEXT to another process can hang on a wedged app; bound it.
	//NOTE: WM_GETTEXT copies ANSI text (the system marshals the window's
	//NOTE: UTF-16 text down for us), so read it into a char buffer; reading the
	//NOTE: bytes back as UTF-16 garbled every control label into CJK mojibake.
	//NOTE: Non-ANSI characters come through as '?'; the UIA peek below carries
	//NOTE: the Unicode names.
	char text[1024] = { 0 };
	DWORD_PTR result = 0;
	bool sent = SendMessageTimeout (hwnd, WM_GETTEXT, (WPARAM) (sizeof text - 1), (LPARAM) text,
					SMTO_ABORTIFHUNG, 300, &result) != FALSE;

	//NOTE: a control whose thread did not answer is not an empty control. Its
	//NOTE text="" sent the agent hunting for a missing label when the label was
	//NOTE only unreadable in that moment, so an unanswered control says so.
	//NOTE: result is only the message's own return value when the send worked,
	//NOTE: and for WM_GETTEXT 0 is a real answer (a control with no text): the
	//NOTE: timeout is knowable from the return value alone.
	if (sent)
		ctx->n = wintest_append (ctx->out, ctx->cap, ctx->n,
					 "  control hwnd=%llu class=%s text=\"%s\"\n",
					 (unsigned long long) (intptr_t) hwnd, cls, text);
	else
		ctx->n = wintest_append (ctx->out, ctx->cap, ctx->n,
					 "  control hwnd=%llu class=%s text=<no answer in 300 ms>\n",
					 (unsigned long long) (intptr_t) hwnd, cls);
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
		//NOTE: capped, and the cap said: a window with more children than this
		//NOTE: would otherwise report as if it had only this many.
		if (nk > WINTEST_PEEK_CHILD_CAP) {
			*n = wintest_append (out, cap, *n, "  uia ... %d more children not listed"
					     " (the peek lists %d)\n",
					     nk - WINTEST_PEEK_CHILD_CAP, WINTEST_PEEK_CHILD_CAP);
			nk = WINTEST_PEEK_CHILD_CAP;
		}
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


//
//	UIA tree and actions
//

#define countof(a) (sizeof(a) / sizeof *(a))

struct wintest_idname {
	long id;
	const char* name;
};

// Control type ids to readable names (the UIA names, lowercased).
static const struct wintest_idname wintest_ctypes[] = {
	{ UIA_ButtonControlTypeId,	"button" },
	{ UIA_CalendarControlTypeId,	"calendar" },
	{ UIA_CheckBoxControlTypeId,	"check_box" },
	{ UIA_ComboBoxControlTypeId,	"combo_box" },
	{ UIA_EditControlTypeId,	"edit" },
	{ UIA_HyperlinkControlTypeId,	"hyperlink" },
	{ UIA_ImageControlTypeId,	"image" },
	{ UIA_ListItemControlTypeId,	"list_item" },
	{ UIA_ListControlTypeId,	"list" },
	{ UIA_MenuControlTypeId,	"menu" },
	{ UIA_MenuBarControlTypeId,	"menu_bar" },
	{ UIA_MenuItemControlTypeId,	"menu_item" },
	{ UIA_ProgressBarControlTypeId,	"progress_bar" },
	{ UIA_RadioButtonControlTypeId,	"radio_button" },
	{ UIA_ScrollBarControlTypeId,	"scroll_bar" },
	{ UIA_SliderControlTypeId,	"slider" },
	{ UIA_SpinnerControlTypeId,	"spinner" },
	{ UIA_StatusBarControlTypeId,	"status_bar" },
	{ UIA_TabControlTypeId,		"tab" },
	{ UIA_TabItemControlTypeId,	"tab_item" },
	{ UIA_TextControlTypeId,	"text" },
	{ UIA_ToolBarControlTypeId,	"tool_bar" },
	{ UIA_ToolTipControlTypeId,	"tool_tip" },
	{ UIA_TreeControlTypeId,	"tree" },
	{ UIA_TreeItemControlTypeId,	"tree_item" },
	{ UIA_CustomControlTypeId,	"custom" },
	{ UIA_GroupControlTypeId,	"group" },
	{ UIA_ThumbControlTypeId,	"thumb" },
	{ UIA_DataGridControlTypeId,	"data_grid" },
	{ UIA_DataItemControlTypeId,	"data_item" },
	{ UIA_DocumentControlTypeId,	"document" },
	{ UIA_SplitButtonControlTypeId,	"split_button" },
	{ UIA_WindowControlTypeId,	"window" },
	{ UIA_PaneControlTypeId,	"pane" },
	{ UIA_HeaderControlTypeId,	"header" },
	{ UIA_HeaderItemControlTypeId,	"header_item" },
	{ UIA_TableControlTypeId,	"table" },
	{ UIA_TitleBarControlTypeId,	"title_bar" },
	{ UIA_SeparatorControlTypeId,	"separator" },
	{ UIA_SemanticZoomControlTypeId, "semantic_zoom" },
};

static const char*
wintest_ctype_name (long id)
{
	for (size_t i = 0; i < countof (wintest_ctypes); i++)
		if (wintest_ctypes[i].id == id) return wintest_ctypes[i].name;
	return NULL;
}

// The patterns uia_tree reports: the ones uia_action can drive, plus a few
// neighbours worth seeing. Probed by asking the element for each pattern
// interface; a failure means the element does not support it.
static const struct wintest_idname wintest_patterns[] = {
	{ UIA_InvokePatternId,		 "invoke" },
	{ UIA_TogglePatternId,		 "toggle" },
	{ UIA_ValuePatternId,		 "value" },
	{ UIA_RangeValuePatternId,	 "range_value" },
	{ UIA_SelectionItemPatternId,	 "select" },
	{ UIA_ExpandCollapsePatternId,	 "expand_collapse" },
	{ UIA_SelectionPatternId,	 "selection" },
	{ UIA_ScrollPatternId,		 "scroll" },
	{ UIA_ScrollItemPatternId,	 "scroll_item" },
	{ UIA_TextPatternId,		 "text" },
	{ UIA_WindowPatternId,		 "window" },
	{ UIA_LegacyIAccessiblePatternId, "legacy_accessible" },
};


struct wintest_tree_ctx {
	IUIAutomation* uia;
	char* out;
	size_t cap;
	size_t n;
	size_t max_elems;
	size_t walked;
	int max_depth;
	bool bounds;			// append each element's screen rect
	bool depth_cut;			// children skipped at the depth limit
	bool elem_cut;			// the element cap stopped the walk
};

static void
wintest_tree_walk (IUIAutomationElement* el, int depth, struct wintest_tree_ctx* c)
{
	if (c->walked >= c->max_elems) {
		c->elem_cut = true;
		return;
	}
	c->walked++;

	for (int i = 0; i < depth; i++)
		c->n = wintest_append (c->out, c->cap, c->n, "  ");

	int ctype = 0;
	IUIAutomationElement_get_CurrentControlType (el, &ctype);
	const char* tname = wintest_ctype_name (ctype);
	char tbuf[32];
	if (!tname) {
		snprintf (tbuf, sizeof tbuf, "type#%d", ctype);
		tname = tbuf;
	}

	char* name = wintest_uia_string (el, UIA_NamePropertyId);
	char* value = wintest_uia_string (el, UIA_ValueValuePropertyId);
	c->n = wintest_append (c->out, c->cap, c->n, "%s name=\"%s\"", tname, name ? name : "");
	free (name);
	if (value) {
		c->n = wintest_append (c->out, c->cap, c->n, " value=\"%s\"", value);
		free (value);
	}
	if (c->bounds) {
		//NOTE: the element's live screen rect (real pixels): a slider
		//NOTE: thumb or a combo arrow becomes an aimable target.
		RECT rc;
		if (SUCCEEDED (IUIAutomationElement_get_CurrentBoundingRectangle (el, &rc)))
			c->n = wintest_append (c->out, c->cap, c->n, " rect=%ld,%ld %ldx%ld",
					       (long) rc.left, (long) rc.top,
					       (long) (rc.right - rc.left),
					       (long) (rc.bottom - rc.top));
	}

	char pats[512] = { 0 };
	size_t off = 0;
	for (size_t i = 0; i < countof (wintest_patterns); i++) {
		IUnknown* unk = NULL;
		HRESULT hr = IUIAutomationElement_GetCurrentPattern (el, wintest_patterns[i].id,
								     (IUnknown**) &unk);
		if (SUCCEEDED (hr) && unk) {
			int k = snprintf (pats + off, sizeof pats - off, "%s%s",
					  off ? "," : "", wintest_patterns[i].name);
			if (k < 0 || (size_t) k >= sizeof pats - off) break;
			off += (size_t) k;
			unk->lpVtbl->Release (unk);
		}
	}
	if (pats[0])
		c->n = wintest_append (c->out, c->cap, c->n, " patterns=[%s]", pats);
	c->n = wintest_append (c->out, c->cap, c->n, "\n");

	// Children, capped by depth and by the element budget.
	IUIAutomationCondition* cond = NULL;
	IUIAutomationElementArray* kids = NULL;
	if (SUCCEEDED (IUIAutomation_CreateTrueCondition (c->uia, &cond)) && cond &&
	    SUCCEEDED (IUIAutomationElement_FindAll (el, TreeScope_Children, cond, &kids))) {
		int nk = 0;
		IUIAutomationElementArray_get_Length (kids, &nk);
		if (depth + 1 > c->max_depth) {
			if (nk > 0) c->depth_cut = true;
		} else {
			for (int i = 0; i < nk; i++) {
				IUIAutomationElement* k = NULL;
				if (FAILED (IUIAutomationElementArray_GetElement (kids, i, &k)) || !k)
					continue;
				wintest_tree_walk (k, depth + 1, c);
				IUIAutomationElement_Release (k);
			}
		}
		IUIAutomationElementArray_Release (kids);
	}
	if (cond) IUIAutomationCondition_Release (cond);
}


int
wintest_uia_tree (HWND hwnd, int max_depth, size_t max_elems, bool bounds, char* out,
		  size_t cap, size_t* len_out)
{
	if (!out || cap < 2) return -1;
	if (max_depth < 1) max_depth = 1;
	if (max_depth > 12) max_depth = 12;
	if (!max_elems || max_elems > 4096) max_elems = 256;

	//NOTE: refuse rather than block on an app that has stopped pumping: the
	//NOTE: tree walk asks the app for every element, one COM round trip each.
	if (!wintest_thread_answers (hwnd)) return WT_EH_UIA_REFUSED;

	size_t n = 0;
	wintest_com_init ();
	if (!wintest_uia) {
		n = wintest_append (out, cap, n, "(UIA unavailable)\n");
		if (len_out) *len_out = n;
		return -1;
	}
	IUIAutomationElement* el = NULL;
	if (FAILED (IUIAutomation_ElementFromHandle (wintest_uia, hwnd, &el)) || !el) {
		n = wintest_append (out, cap, n, "(UIA: no element for this window)\n");
		if (len_out) *len_out = n;
		return -1;
	}

	struct wintest_tree_ctx c = { wintest_uia, out, cap, n, max_elems, 0, max_depth,
				      bounds, false, false };
	wintest_tree_walk (el, 0, &c);
	n = c.n;
	if (c.elem_cut)
		n = wintest_append (out, cap, n, "... stopped at the %zu element cap\n",
				    c.max_elems);
	else if (c.depth_cut)
		n = wintest_append (out, cap, n, "... stopped at depth %d\n", max_depth);
	IUIAutomationElement_Release (el);

	if (len_out) *len_out = n;
	return 0;
}


// UTF-8 to a BSTR, or NULL.
static BSTR
wintest_bstr (const char* s)
{
	if (!s) return NULL;
	int wn = MultiByteToWideChar (CP_UTF8, 0, s, -1, NULL, 0);
	if (wn <= 0) return NULL;
	wchar_t* w = malloc ((size_t) wn * sizeof (wchar_t));
	if (!w) return NULL;
	if (MultiByteToWideChar (CP_UTF8, 0, s, -1, w, wn) <= 0) {
		free (w);
		return NULL;
	}
	BSTR b = SysAllocStringLen (w, (UINT) wn - 1);
	free (w);
	return b;
}


//NOTE: does this element answer GetCurrentPattern for the named action? Apps
//NOTE: pair a label with its control under one UIA Name (charmap: a text and
//NOTE: an edit both named "Search for :"), so a name-based action picks the
//NOTE: first same-named hit the pattern can actually act on.
//NOTE: an unknown name answers false — see wintest_uia_action, which refuses a
//NOTE: name outside the vocabulary before it ever gets here. Returning true for
//NOTE: anything unrecognised used to send a typo to the element, where the
//NOTE: dispatch chain found no branch for it and reported a failure with an
//NOTE: HRESULT that said success.
static bool
wintest_elem_has_pattern (IUIAutomationElement* el, const char* pattern)
{
	int ids[2];
	size_t n = 0;
	if (!strcmp (pattern, "invoke"))		ids[n++] = UIA_InvokePatternId;
	else if (!strcmp (pattern, "toggle"))	ids[n++] = UIA_TogglePatternId;
	else if (!strcmp (pattern, "select"))	ids[n++] = UIA_SelectionItemPatternId;
	else if (!strcmp (pattern, "expand") || !strcmp (pattern, "collapse"))
					ids[n++] = UIA_ExpandCollapsePatternId;
	else if (!strcmp (pattern, "set_value")) {
		ids[n++] = UIA_ValuePatternId;
		ids[n++] = UIA_RangeValuePatternId;
	} else if (!strcmp (pattern, "focus")) {
		return true;	//NOTE: focus needs no pattern.
	} else {
		return false;
	}
	bool ok = false;
	for (size_t i = 0; i < n && !ok; i++) {
		IUnknown* unk = NULL;
		HRESULT hr = IUIAutomationElement_GetCurrentPattern (el, ids[i],
								     (IUnknown**) &unk);
		if (SUCCEEDED (hr) && unk) ok = true;
		if (unk) unk->lpVtbl->Release (unk);
	}
	return ok;
}


// The patterns uia_action can act with, and all of them: a name outside this list
// is a mistake in the call, not something to try on the element.
static const char* const wintest_patterns_ok[] = {
	"invoke", "toggle", "select", "expand", "collapse", "set_value", "focus"
};


int
wintest_uia_action (HWND hwnd, const char* pattern, const char* name, const char* value,
		    char* out, size_t cap, size_t* len_out)
{
	if (!out || cap < 2 || !pattern || !*pattern) return -1;
	size_t n = 0;
	//NOTE: a name outside the vocabulary is refused here, before any COM round
	//NOTE trip: a typo would otherwise be reported as an element that could not
	//NOTE be acted on, which is a different problem from a mistyped pattern.
	bool known = false;
	for (size_t i = 0; i < countof (wintest_patterns_ok); i++)
		if (!strcmp (pattern, wintest_patterns_ok[i])) { known = true; break; }
	if (!known) {
		n = wintest_append (out, cap, n, "unknown pattern \"%s\" (use invoke, toggle, "
						 "select, expand, collapse, set_value or focus)\n",
				 pattern);
		if (len_out) *len_out = n;
		return -1;
	}
	//NOTE: as for the tree: an action is a COM round trip into the app, and an
	//NOTE: app that has stopped pumping never answers it.
	if (!wintest_thread_answers (hwnd)) return WT_EH_UIA_REFUSED;
	wintest_com_init ();
	if (!wintest_uia) {
		n = wintest_append (out, cap, n, "(UIA unavailable)\n");
		if (len_out) *len_out = n;
		return -1;
	}
	IUIAutomationElement* el = NULL;
	if (FAILED (IUIAutomation_ElementFromHandle (wintest_uia, hwnd, &el)) || !el) {
		n = wintest_append (out, cap, n, "(UIA: no element for this window)\n");
		if (len_out) *len_out = n;
		return -1;
	}

	// A name targets a descendant carrying that UIA Name (tree order);
	// among same-named hits, the first one supporting the pattern wins.
	if (name && *name) {
		IUIAutomationCondition* cond = NULL;
		IUIAutomationElementArray* hits = NULL;
		VARIANT cv;
		VariantInit (&cv);
		cv.vt = VT_BSTR;
		cv.bstrVal = wintest_bstr (name);
		if (cv.bstrVal
		    && SUCCEEDED (IUIAutomation_CreatePropertyCondition (wintest_uia,
		    					UIA_NamePropertyId, cv, &cond))
		    && cond
		    && SUCCEEDED (IUIAutomationElement_FindAll (el, TreeScope_Subtree, cond,
								&hits))) {
			int nh = 0;
			IUIAutomationElementArray_get_Length (hits, &nh);
			if (nh == 0) {
				n = wintest_append (out, cap, n,
						    "no element named \"%s\" under this window\n",
						    name);
				IUIAutomationElementArray_Release (hits);
				IUIAutomationCondition_Release (cond);
				VariantClear (&cv);
				IUIAutomationElement_Release (el);
				if (len_out) *len_out = n;
				return -1;
			}
			IUIAutomationElement* pick = NULL;
			for (int i = 0; i < nh && !pick; i++) {
				IUIAutomationElement* hit = NULL;
				if (FAILED (IUIAutomationElementArray_GetElement (hits, i, &hit))
				    || !hit) continue;
				if (wintest_elem_has_pattern (hit, pattern)) pick = hit;
				else IUIAutomationElement_Release (hit);
			}
			if (!pick) {	//NOTE: nothing supports it; act on the first
				if (SUCCEEDED (IUIAutomationElementArray_GetElement (hits, 0, &pick))
				    && pick) { /* keep */ }
				else pick = NULL;
			}
			if (pick) {
				IUIAutomationElement_Release (el);
				el = pick;
			}
			IUIAutomationElementArray_Release (hits);
		}
		if (cond) IUIAutomationCondition_Release (cond);
		VariantClear (&cv);
	}

	int ctype = 0;
	IUIAutomationElement_get_CurrentControlType (el, &ctype);
	const char* tname = wintest_ctype_name (ctype);
	char tbuf[32];
	if (!tname) {
		snprintf (tbuf, sizeof tbuf, "type#%d", ctype);
		tname = tbuf;
	}
	char* ename = wintest_uia_string (el, UIA_NamePropertyId);

	HRESULT hr = E_NOTIMPL;
	const char* how = "pattern not supported";
	//NOTE: whether the action was actually performed. An HRESULT alone cannot
	//NOTE answer that: a pattern query on an element without the pattern can come
	//NOTE back S_OK with a NULL interface (seen on a trackbar thumb), and a call
	//NOTE that never ran then reported success. Only having acted is proof.
	bool acted = false;

	if (!strcmp (pattern, "invoke")) {
		IUIAutomationInvokePattern* p = NULL;
		hr = IUIAutomationElement_GetCurrentPattern (el, UIA_InvokePatternId, (IUnknown**) &p);
		if (SUCCEEDED (hr) && p) {
			hr = IUIAutomationInvokePattern_Invoke (p);
			how = "invoke";
			acted = true;
		}
		if (p) IUIAutomationInvokePattern_Release (p);
	} else if (!strcmp (pattern, "toggle")) {
		IUIAutomationTogglePattern* p = NULL;
		hr = IUIAutomationElement_GetCurrentPattern (el, UIA_TogglePatternId, (IUnknown**) &p);
		if (SUCCEEDED (hr) && p) {
			hr = IUIAutomationTogglePattern_Toggle (p);
			how = "toggle";
			acted = true;
		}
		if (p) IUIAutomationTogglePattern_Release (p);
	} else if (!strcmp (pattern, "select")) {
		IUIAutomationSelectionItemPattern* p = NULL;
		hr = IUIAutomationElement_GetCurrentPattern (el, UIA_SelectionItemPatternId,
							     (IUnknown**) &p);
		if (SUCCEEDED (hr) && p) {
			hr = IUIAutomationSelectionItemPattern_Select (p);
			how = "select";
			acted = true;
		}
		if (p) IUIAutomationSelectionItemPattern_Release (p);
	} else if (!strcmp (pattern, "expand") || !strcmp (pattern, "collapse")) {
		IUIAutomationExpandCollapsePattern* p = NULL;
		hr = IUIAutomationElement_GetCurrentPattern (el, UIA_ExpandCollapsePatternId,
							     (IUnknown**) &p);
		if (SUCCEEDED (hr) && p) {
			hr = !strcmp (pattern, "expand") ? IUIAutomationExpandCollapsePattern_Expand (p)
			     : IUIAutomationExpandCollapsePattern_Collapse (p);
			how = pattern;
			acted = true;
		}
		if (p) IUIAutomationExpandCollapsePattern_Release (p);
	} else if (!strcmp (pattern, "set_value")) {
		IUIAutomationValuePattern* vp = NULL;
		hr = IUIAutomationElement_GetCurrentPattern (el, UIA_ValuePatternId, (IUnknown**) &vp);
		if (SUCCEEDED (hr) && vp) {
			BSTR sv = wintest_bstr (value && *value ? value : "");
			if (!sv) {
				//NOTE: SetValue (vp, NULL) would be a call that sets
				//NOTE nothing, and "value" in the report would be a
				//NOTE lie; out of memory says what happened instead.
				hr = E_OUTOFMEMORY;
				how = "out of memory";
			} else {
				hr = IUIAutomationValuePattern_SetValue (vp, sv);
				how = "value";
				acted = true;
			}
			SysFreeString (sv);
			IUIAutomationValuePattern_Release (vp);
		}
		//NOTE: sliders and spinners take numbers, not strings: fall back to
		//NOTE RangeValuePattern both when there is no string ValuePattern to
		//NOTE ask for and when the string set itself was refused — a control
		//NOTE that answers the string pattern but not the write still has the
		//NOTE number one, and trying it is the only way to find out.
		//NOTE: The HRESULT from the first attempt is kept when the second has
		//NOTE nothing to offer, so the report names the attempt that failed
		//NOTE rather than a query that found nothing.
		if (!acted) {
			IUIAutomationRangeValuePattern* rp = NULL;
			HRESULT qhr = IUIAutomationElement_GetCurrentPattern (el, UIA_RangeValuePatternId,
										(IUnknown**) &rp);
			if (SUCCEEDED (qhr) && rp) {
				//NOTE: w64devkit's prototype takes the double directly.
				//NOTE: the value must be a complete number, so a stray
				//NOTE: string cannot silently set the control to zero.
				const char* vs = value ? value : "";
				char* end = NULL;
				double d = strtod (vs, &end);
				if (!end || end == vs || *end) {
					hr = E_INVALIDARG;
					how = "value is not a number";
				} else {
					hr = IUIAutomationRangeValuePattern_SetValue (rp, d);
					how = "range_value";
					acted = SUCCEEDED (hr);
				}
				IUIAutomationRangeValuePattern_Release (rp);
			}
		}
	} else if (!strcmp (pattern, "focus")) {
		hr = IUIAutomationElement_SetFocus (el);
		how = "set_focus";
		acted = true;
	}

	//NOTE: nothing was performed on the element (no such pattern on it, or a
	//NOTE query that came back S_OK with no interface): the HRESULT is not a
	//NOTE verdict, so make it one rather than report success for a call that
	//NOTE did nothing.
	if (!acted && SUCCEEDED (hr)) hr = E_NOTIMPL;

	n = wintest_append (out, cap, n, "uia_action %s on \"%s\" (%s): %s, hr=0x%08lx\n",
			    pattern, ename ? ename : "", tname, how, (unsigned long) hr);
	free (ename);
	IUIAutomationElement_Release (el);
	if (len_out) *len_out = n;
	return SUCCEEDED (hr) ? 0 : -1;
}


int
wintest_get_text (HWND hwnd, char* out, size_t cap, size_t* len_out)
{
	if (!out || cap < 2) return -1;
	size_t n = 0;

	char title[WINTEST_TITLE_CAP] = { 0 };
	GetWindowTextA (hwnd, title, (int) sizeof title);
	char cls[WINTEST_CLASS_CAP] = { 0 };
	GetClassNameA (hwnd, cls, (int) sizeof cls);
	n = wintest_append (out, cap, n, "window title=\"%s\" class=%s\n", title, cls);

	struct wintest_child_ctx ctx = { out, cap, n, 0 };
	EnumChildWindows (hwnd, wintest_child_cb, (LPARAM) &ctx);
	n = ctx.n;
	//NOTE: the cap said out loud, like the tree walk's: a window with more
	//NOTE: children than this would otherwise look like one with exactly this many.
	if (ctx.count >= WINTEST_TEXT_CHILD_CAP)
		n = wintest_append (out, cap, n, "... stopped at the %d child cap\n",
				   WINTEST_TEXT_CHILD_CAP);

	//NOTE: UI Automation waits for an answer the app may never give; see
	//NOTE: wintest_thread_answers. A hung app gets the skip, not the block.
	if (wintest_thread_answers (hwnd))
		wintest_uia_peek (hwnd, out, cap, &n);
	else
		n = wintest_append (out, cap, n,
				     "  (UIA skipped: the app's UI thread is not answering;"
				     " UI Automation would block)\n");

	if (len_out) *len_out = n;
	return 0;
}
