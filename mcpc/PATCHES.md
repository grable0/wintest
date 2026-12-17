# PATCHES.md — local patches applied to this mcpc tree

This working tree is a clone of [matu6968/mcpc](https://github.com/matu6968/mcpc)
at commit `a7c249e` ("implement lots of MCP spec changes …", 2026-10-31),
carrying **six uncommitted local patches** applied by the
[`ast-grep-mcp-c`](../ast-grep-mcp-c/) project on 2026-12-06/07 — a C
replication of the ThinkDonk/ast-grep-mcp MCP server that compiles mcpc's
sources in-tree (no vendored copy, `MCPC_SHARED` undefined).

Every hunk is marked in-source and greppable:

```
grep -rn "local fix (ast-grep-mcp-c)\|local patch (ast-grep-mcp-c)" src/
```

Full review material: `git diff` (this tree). Rationale, the deviation ledger
of the applying project, and upstream-report-ready patch sketches:
[`../ast-grep-mcp-c/DEVIATIONS.md`](../ast-grep-mcp-c/DEVIATIONS.md) §1 and
[`../ast-grep-mcp-c/MCPC_STANDARDS_AUDIT.md`](../ast-grep-mcp-c/MCPC_STANDARDS_AUDIT.md)
§3. All six are candidates for an upstream report; #1, #3 and #4 are genuine
bugs, #2 and #6 are API/build-configuration feature requests, #5 is a
message-consistency improvement.

| # | Patch | File(s) | Kind | Default behavior |
|---|---|---|---|---|
| 1 | `meta2_len` truncation fixed (`u8_t` → `u16_t`) | `src/anydata.c` | bug fix | changed (fix) |
| 2 | Built-in `mcpc-info` tool injection removed | `src/server.c` | API gap | changed (opt-out was impossible) |
| 3 | Stdio framer delivers non-object lines | `src/frame.c`, `src/frame.h` | conformance fix (JSON-RPC 2.0) | changed (fix) |
| 4 | `jsonrpc` member validated | `src/server.c` | conformance fix (JSON-RPC 2.0) | changed (fix) |
| 5 | Batch arrays get the batch-specific message | `src/server.c` | consistency | changed (message) |
| 6 | Compile-time transport guards `MCPC_NO_NET` / `MCPC_NO_STDIO` | `src/server.c`, `src/ctx.c` | build configuration | **inert** — both macros default off |

---

## 1. `src/anydata.c` — `meta2_len` silently truncated to 8 bits

**Bug.** `mcpc_anydata_new_meta1_meta2` stores the `meta2` length in a
`u16_t` field (bounded by its own `assert` at `UINT16_MAX`), but the
assignment cast the length to `(u8_t)`. Any metadata longer than 255 bytes
was silently truncated — in practice, tool `description` strings in
`tools/list` were cut mid-word (the applying project's ~1.1 KB search-tool
description arrived as ~165 bytes). The full text was always copied; only
the stored length was wrong.

```diff
@@ -68,7 +68,10 @@ mcpc_anydata_new_meta1_meta2 (const char8_t *meta1, const size_t meta1_len, cons
       void *hp_meta2 = mcpc_alloc (meta2_len);
       memcpy (hp_meta2, meta2, meta2_len);
       hp_data->meta2 = hp_meta2;
-      hp_data->meta2_len = (u8_t) meta2_len;
+      // local fix (ast-grep-mcp-c): the field is u16_t and the assert above
+      // allows UINT16_MAX; upstream's (u8_t) cast silently truncated metadata
+      // longer than 255 bytes (e.g. tool descriptions in tools/list).
+      hp_data->meta2_len = (u16_t) meta2_len;
     }
```

---

## 2. `src/server.c` — built-in `mcpc-info` tool injection removed

**API gap.** All three public constructors (`mcpc_server_new_iostrm`,
`mcpc_server_new_tcp`, `mcpc_server_new_http`) inject a built-in
`mcpc-info` tool into a fresh toolpool:

```c
mcpc_tool_t *head = mcpc_tool_new2 (_FIRST_TOOL_NAME, _FIRST_TOOL_DESC);
mcpc_toolpool_addfre (toolpool, head);
```

Applications that require `tools/list` to expose exactly the tools they
register have no way to remove or filter the injected one — the toolpool API
offers no remove/filter function. The injection was removed from all three
constructors (the cleaner upstream resolution would be a toolpool
remove/filter API, or making the injection opt-in):

```diff
   mcpc_toolpool_t *toolpool = mcpc_toolpool_new ();
-  mcpc_tool_t *head = mcpc_tool_new2 (_FIRST_TOOL_NAME, _FIRST_TOOL_DESC);
-  mcpc_toolpool_addfre (toolpool, head);
+  // local patch (ast-grep-mcp-c): the built-in "mcpc-info" tool injection is
+  // removed so tools/list exposes exactly the tools the host application
+  // registers (parity with the TypeScript ast-grep-mcp original).
```

(shown once; the identical two-line removal appears in each constructor)

---

## 3. `src/frame.c` + `src/frame.h` — stdio framer delivers non-object lines

**Conformance bug (audit G-1).** JSON-RPC 2.0 requires a `-32700` (parse
error) or `-32600` (invalid request) answer for every message it receives.
The stdio line-mode framer, however, silently discarded every depth-0 byte
that was not `{` — a non-object JSON line (`"text"`, `42`, a batch array
`[...]`, `hello world`) never reached the handler and was never answered.

**Patch.** In line mode, once a line is known not to start an object, its
bytes are buffered (new `junk` flag) and handed to the server as a READY
frame at the newline, where the existing paths answer them. Design points:

- Once a line is junk it **stays junk** to its end: a batch array or a
  `garbage{...}` line is one bad message, not an object hiding inside one
  (the TS reference parses the whole line and rejects it).
- Blank and whitespace-only lines stay silently skipped (parity with the
  previous behavior; `\r` is skipped too, so CRLF clients are unaffected).
- Junk bytes never touch the structural state (otherwise a `}` inside junk
  would "close" a frame that was never opened).
- Oversized junk lines report `MCPC_FRAME_TOOBIG` ("message too large"), as
  objects already did.
- Object mode (HTTP bodies) is byte-for-byte unchanged: it still drops
  everything but `{`.

```diff
--- a/src/frame.h
+++ b/src/frame.h
@@ -41,6 +41,8 @@ typedef struct mcpc_framer
   bool esc;
   bool overflow;		// current object exceeded max, bytes are dropped until it ends
   bool line_mode;		// a newline inside an unfinished object ends it (stdio: messages never contain one)
+  bool junk;			// local patch (ast-grep-mcp-c): line mode -- the current line is not an object;
+					// its bytes are buffered so the server can answer -32700/-32600 (JSON-RPC 2.0)
 } mcpc_framer_t;
```

```diff
--- a/src/frame.c
+++ b/src/frame.c
@@ -56,6 +56,7 @@ mcpc_framer_next (mcpc_framer_t *f)
   f->in_str = false;
   f->esc = false;
   f->overflow = false;
+  f->junk = false;		// local patch (ast-grep-mcp-c)
 }
@@ -80,8 +81,51 @@ mcpc_framer_push (mcpc_framer_t *f, unsigned char c)
 {
   if (f->depth == 0 && !f->overflow)
     {
-      if (c != '{')
-	return MCPC_FRAME_MORE;	// between objects
+      // local patch (ast-grep-mcp-c): in line mode a line that is not an object is
+      // still a message -- JSON-RPC 2.0 requires -32700/-32600 for it, so buffer the
+      // junk and hand it over at the newline instead of dropping it silently. Object
+      // mode (HTTP bodies) keeps dropping everything but '{', as before. Once a line
+      // is junk it stays junk to its end: a batch array or a 'garbage{...}' line is
+      // one bad message, not an object hiding inside one (the TS reference parses the
+      // whole line and rejects it).
+      if (c == '{' && !f->junk)
+	{
+	  // nothing precedes the '{' on this line: fall through and frame the object
+	}
+      else if (f->line_mode && c == '\n')
+	{
+	  if (f->junk && f->len > 0)
+	    {
+	      f->buf[f->len] = '\0';
+	      return MCPC_FRAME_READY;	// the server answers: -32700 (unparsable) or -32600 (not an object)
+	    }
+	  mcpc_framer_next (f);		// blank or whitespace-only line: silently skipped
+	  return MCPC_FRAME_MORE;
+	}
+      else if (!f->line_mode)
+	return MCPC_FRAME_MORE;		// between objects: only '{' matters
+      else if (c == '\r')
+	return MCPC_FRAME_MORE;		// CR never starts or extends junk (CRLF-safe)
+      else
+	{
+	  // JSON whitespace never starts a message; everything else is junk worth answering
+	  const bool ws = (c == ' ' || c == '\t');
+	  if (!ws || f->len > 0)
+	    {
+	      if (f->len >= f->max)
+		{
+		  f->overflow = true;	// the newline reports MCPC_FRAME_TOOBIG ("message too large")
+		  f->len = 0;
+		}
+	      else if (!_framer_append (f, (char) c))
+		{
+		  mcpc_framer_next (f);
+		  return MCPC_FRAME_NOMEM;
+		}
+	      f->junk = true;
+	    }
+	  return MCPC_FRAME_MORE;
+	}
     }
@@ -91,26 +135,31 @@ mcpc_framer_push (mcpc_framer_t *f, unsigned char c)
       return had_overflow ? MCPC_FRAME_TOOBIG : MCPC_FRAME_BROKEN;
     }
 
-  // track structure first so an oversized object is still skipped to its end
+  // track structure first so an oversized object is still skipped to its end;
+  // junk lines are not objects, so their bytes never change the structural state
+  // (otherwise a '}' inside junk would close a frame that was never opened)
   bool closes = false;
-  if (f->in_str)
+  if (!f->junk)
     {
-      if (f->esc)
-	f->esc = false;
-      else if (c == '\\')
-	f->esc = true;
+      if (f->in_str)
+	{
+	  if (f->esc)
+	    f->esc = false;
+	  else if (c == '\\')
+	    f->esc = true;
+	  else if (c == '"')
+	    f->in_str = false;
+	}
       else if (c == '"')
-	f->in_str = false;
-    }
-  else if (c == '"')
-    f->in_str = true;
-  else if (c == '{')
-    f->depth++;
-  else if (c == '}')
-    {
-      if (f->depth > 0)
-	f->depth--;
-      closes = (f->depth == 0);
+	f->in_str = true;
+      else if (c == '{')
+	f->depth++;
+      else if (c == '}')
+	{
+	  if (f->depth > 0)
+	    f->depth--;
+	  closes = (f->depth == 0);
+	}
     }
 
   if (!f->overflow)
```

(The final line is context; the hunk ends there — the rest of
`mcpc_framer_push` is unchanged.)

---

## 4. `src/server.c` `handle_inone` — validate the `jsonrpc` member

**Conformance bug (audit G-2).** JSON-RPC 2.0 requires `"jsonrpc":"2.0"` in
every request *and* notification; upstream never inspected the member. The
check is placed after the method lookup (so response-shaped frames still
exit silently via `noreply`, and a malformed *answer* from the client is
never answered) and after the id extraction (so a request with a usable id
carries it in the error; a notification-shaped frame gets id `null`):

```diff
@@ -3220,6 +3267,22 @@ handle_inone (mcpc_server_t *sv, const char *const rbuf, size_t nread, mcpc_sock
       goto output_res;
     }
 
+  // local patch (ast-grep-mcp-c): JSON-RPC 2.0 requires "jsonrpc":"2.0" in every request and
+  // notification. Response-shaped frames already left via noreply above, so a malformed answer
+  // from the client is never answered. The id check above has run, so a request with a usable
+  // id carries it in the error; a notification-shaped frame gets id null, as the TS reference does.
+  {
+    const char *jv = nullptr;
+    int jvl = 0;
+    if (mjson_find (rbuf, (int) nread, "$.jsonrpc", &jv, &jvl) != MJSON_TOK_STRING || jvl != 5 ||
+	memcmp (jv, "\"2.0\"", 5) != 0)
+      {
+	jsonrpc_return_error (&r, JSONRPC_ERROR_INVALID_REQUEST,
+			      "invalid request: missing or wrong jsonrpc version", NULL);
+	goto output_res;
+      }
+  }
+
   if (id_bad)
     {
       jsonrpc_return_error (&r, JSONRPC_ERROR_INVALID_REQUEST, "invalid request id", NULL);
```

The message text is the TypeScript ast-grep-mcp original's, lowercased per
mcpc's convention.

---

## 5. `src/server.c` `handle_inone` — batch-specific rejection message

**Consistency.** The non-object rejection used the generic
`"invalid request"` for every non-object top level. JSON-RPC 2.0 batching
was removed from MCP in 2025-06-18, and mcpc's own HTTP transport already
answers arrays with `"batch requests are not supported"` (`httpd.c`
validate). Stdio now distinguishes `MJSON_TOK_ARRAY` and uses that same
message:

```diff
   if (top_tok != MJSON_TOK_OBJECT)
     {
-      jsonrpc_return_error (&r, JSONRPC_ERROR_INVALID_REQUEST, "invalid request", NULL);
+      // local patch (ast-grep-mcp-c): a batch is a JSON-RPC 2.0 construct that MCP removed in
+      // 2025-06-18; answer it the way the HTTP transport does instead of a generic invalid request
+      jsonrpc_return_error (&r, JSONRPC_ERROR_INVALID_REQUEST,
+			    top_tok == MJSON_TOK_ARRAY ? "batch requests are not supported" : "invalid request",
+			    NULL);
       goto output_res;
     }
```

---

## 6. `src/server.c` + `src/ctx.c` — compile-time transport guards

**Build-configuration feature request, default off.** The applying project
ships two deployment flavors of its server — a stdio-only binary for MCP
clients and a network-only binary for streamable HTTP — and does not want
both transport layers in one executable. These guards let a build compile
exactly one layer:

- **`-DMCPC_NO_NET`** removes the TCP/HTTP serving layer: the
  `mcpc_server_new_http`/`mcpc_server_new_tcp`/`mcpc_server_start_http`
  entry points, the `_start_tcp`/`_svimpl_tcp`/`_new_tcp_listen`/
  `_wait_conn` machinery, the winsock `send`/`recv` branches of
  `_send_bytes`/`mcpc_srv_read_byte`, the HTTP chan-event branches of
  `_notify_clients`/`_close_listens_conn`/`_flush_rpcres` (each `#else`
  falls back to plain `_send_bytes`, so no variable goes unused), the HTTP
  session branch of `_route_request`, the HTTP terms of
  `mcpc_ctx_cancelled`/`mcpc_ctx_request_client`, and the bodies of
  `mcpc_state_seal`/`mcpc_state_open` — the only HMAC/base64 callers in
  `ctx.c`, which then return `nullptr` (a NO_NET build therefore has no
  request state to seal or verify; `mcpc_server_set_state_secret` becomes
  inert). The stdio layer is untouched.
- **`-DMCPC_NO_STDIO`** removes the mirror image: `mcpc_server_new_iostrm`,
  `_wait_iostrm`/`_svimpl_iostrm`/`_start_iostrm`, and the IOSTRM branches
  of `mcpc_server_new`/`mcpc_server_start`. The HTTP layer is untouched.

Both are plain `#ifndef` wraps: with neither macro defined (the upstream
default, and how mcpc's own test suite builds) the code compiles to exactly
the upstream behavior — nothing reordered, no logic changed. The applying
project's `ast-grep-mcp-c/Makefile` `release` target pairs the NO_NET build
with excluding the five network translation units (`hmac http httpd net
random`) and `-lws2_32` entirely; a missed guard site surfaces as a loud
link error rather than dead code.

Guard sites (each marked `// local patch (ast-grep-mcp-c): transport
guard`; full hunks via `git diff src/server.c src/ctx.c`):

| Guard | Sites |
|---|---|
| `MCPC_NO_NET` | `server.c`: constructor block (`mcpc_server_new_http`/`_tcp`/`start_http`), `_send_bytes` HTTP + TCP branches, `_flush_rpcres`, `mcpc_srv_read_byte` TCP branch, `_new_tcp_listen`…`_start_tcp` block, `mcpc_server_start` TCP+HTTP branches, `_notify_clients`, `_close_listens_conn`, `_route_request` session branch; `ctx.c`: `mcpc_ctx_cancelled`, `mcpc_ctx_request_client`, `mcpc_state_seal`, `mcpc_state_open` |
| `MCPC_NO_STDIO` | `server.c`: `mcpc_server_new` IOSTRM varargs branch, `mcpc_server_new_iostrm`, `_wait_iostrm`/`_svimpl_iostrm`/`_start_iostrm` block, `mcpc_server_start` IOSTRM branch |

Representative hunk:

```diff
+#ifndef MCPC_NO_NET				// local patch (ast-grep-mcp-c): transport guard
   // over HTTP a client that stops waiting closes its connection, which is how it cancels
   if (!ctx->cancelled && ctx->sv->typ == MCPC_SV_HTTP && ctx->conn->http != nullptr && mcpc_net_peer_gone (ctx->conn->http->fd))
     ((mcpc_ctx_t *) ctx)->cancelled = true;
+#endif
   return ctx->cancelled;
```

```diff
+#ifndef MCPC_NO_NET				// local patch (ast-grep-mcp-c): transport guard
       mcpc_conn_t *c = sv->typ == MCPC_SV_HTTP ? mcpc_connpool_find_by_sock (sv->connpool, csock) : nullptr;
       if (c != nullptr && c->http != nullptr)
 	mcpc_http_chan_final (c->http, sv->rpcres.ptr, (size_t) sv->rpcres.len);	// the response itself
       else
 	_send_bytes (sv, csock, sv->rpcres.ptr, (size_t) sv->rpcres.len);
+#else
+      _send_bytes (sv, csock, sv->rpcres.ptr, (size_t) sv->rpcres.len);
+#endif
```

---

## Verification

With all six patches applied and both guard macros undefined (the upstream
configuration):

- The applying project's suite: 0 compiler warnings, 231 unit checks and 57
  stdio end-to-end checks passing (the latter include vectors for patches
  3–5: non-object lines, batch arrays, missing/wrong `jsonrpc`).
- mcpc's own suite: `make tst` from this tree's root → `PASSED: itst-svcalc`,
  including its streamable-HTTP end-to-end tests over real sockets (the
  patched framer's object mode and the untouched HTTP paths).
- The `MCPC_NO_NET` and `MCPC_NO_STDIO` builds were each verified to link
  with the opposite layer's symbols provably absent (`nm` on an unstripped
  link) and to pass their transport's smoke tests.

## Unrelated working-tree change

`git status` in this tree additionally shows one deletion —
`LICENSE` — that predate and
are unrelated to the patches documented here; the deletion is not part of any patch above
and no source references that file). The license texts remain available
in `license/*`.
