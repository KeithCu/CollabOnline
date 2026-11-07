# Calc =PY() / =PYTHON() — scaddins pythoncompute

Thin C++ Calc AddIn that returns `XVolatileResult` with the interim error `FormulaError::Busy`
(shown as **`#BUSY!`**), then queues the request for the Online kit, which sends it through
coolwsd to a remote Python compute service. Without a kit that brokers =PY() with
`security.python_compute.enable` on (the kit sets `COOL_PYTHON_COMPUTE`; not with the feature
off, on desktop, mobile, or an Online built without `--enable-python-compute`) the cell is
`#BLOCKED!` (`FormulaError::Blocked`) at once and nothing is queued.

## Files

| File | Role |
|------|------|
| `addin.*` | `com.sun.star.sheet.AddIn` — `org.collaboraoffice.sheet.addin.PythonComputeFunctions` (`getPy` / `getPython`) |
| `volatile.*` | `XVolatileResult` and `XVolatileResultHardRecalc` holder |
| `anyjson.*` | Calc `Any` ↔ dumb JSON via `tools::JsonWriter` (emit) and one `orcus::json_parser` pass for the reply; no NumPy |
| `bridge.*` / `.h` | Pending map, param cache, outbox + C API (`pythoncompute_set_wakeup`, `pythoncompute_take_requests`, `pythoncompute_complete`) |

## Wire

```
=PY(code; data?) → AddIn → XVolatileResult(Busy, shown as #BUSY!) + request in outbox → wakeup
                 → (kit poll) take_requests: id, code, data? → pythoncompute: frame (id, code, data?)
                 → (wsd) multipart/form-data POST (meta, code, data?) → compute service
                 → pythoncomputeresult: (document-level) → complete → ResultEvent
```

### Wire format

coolwsd POSTs each request as `multipart/form-data` with the parts `meta` (JSON: the request
`id` and `timeout_ms`, from `timeout_secs`), `code` (the raw UTF-8 source) and, with a second
argument, `data` (JSON). The reply is a JSON object with `status` and `result` or
`error`. `max_payload_bytes` caps the request (the bytes of `code` and `data`) and the result.
The compute service of WriterAgent 0.8.79 or later accepts this POST.

The AddIn hands the kit the id, code and data JSON as separate byte ranges
(`pythoncompute_request`). The kit sends one binary frame: the line
`pythoncompute: id=<n> code=<n>[ data=<n>]`, with each part's length in bytes, then the parts
in that order. coolwsd builds `meta` from the id and the `timeout_secs` it also waits on, and
POSTs it first, then the other parts unchanged; a new part needs an entry in its
`PYTHON_COMPUTE_PART_TYPES` and may need `kRequestOverheadBytes` (`bridge.hxx`) raised.

The kit finds the C API with `dlsym` (globally, or in the AddIn library for non-merged builds;
`kit/PythonComputeEmitter.cpp`) on each input batch until found, installs the wakeup then, and
drains the outbox after load and on each new session; only an ongoing load or a background save
process holds requests back.

**No timeouts here.** coolwsd answers every request it accepts exactly once: the result, an
error, or its own HTTP timeout (`timeout_secs`, plus a few seconds of slack so the service
answers first). If the kit or wsd goes away, the document goes with it. So a pending cell
needs no clock of its own.

## Locking

The whole lock graph is SolarMutex → kit poll callback queue (leaf). AddIn state lives in one
leaked `BridgeState` guarded by SolarMutex only. Under Solar the AddIn only queues and calls the
wakeup, which just queues a poll callback. `take_requests` moves the outbox out under Solar,
**releases** it, and only then calls the kit callback that writes the socket. `complete` and
`finish()` take Solar; listeners run last, after all state is updated, from snapshots.

## Correctness notes

**Identity:** Same `(cell, code, data)` returns the **same** `XVolatileResult` (AddIn.idl). A
cache hit does not queue a new request. Cache keys are SHA-256 of the calling cell's
`(sheet, col, row)` (or `(-1, -1, -1)` outside a document cell), the code and the data JSON, so
two cells with the same formula run independently.

**Cache entries** are `{weak volatile, Pending|Ok|Error|Rerun, sheet, rerunWhenDone, retryAfter}`.
Results, errors raised by the user's code, and replies that cannot be parsed, are cached like `Ok`
(change the args or run hard recalc to retry). Hard recalc (`XVolatileResultHardRecalc`) marks
matching entries `Rerun` (or sets `rerunWhenDone` while `Pending`) and bypasses the transient retry
window; the next recalc reuses the same volatile and defers the `#BUSY!` listener notification.
Transient errors (coolwsd marks them `"transient":true`, such as transport, timeout or too large)
become `Error` with `retryAfter = now + 30 s` (`kRetryAfterMs`): the next recalc after that sends
again, so there is no retry storm. Entries are never erased on error. A pending entry's key is
never reused (its volatile is held and its state is not `Error`). Each time the cache has doubled,
lapsed entries are pruned; live ones are never evicted. Calc's `ScAddInListener` keeps volatiles
alive until the document closes.

**Limits:** one admin setting, `security.python_compute.max_payload_bytes` (default 16 MiB, also
for 0 or less; passed in by the kit), scales them all. A request over it is `#VALUE!` at once
(transient, retried after 30 s). The two budgets below count each request as its code and data
plus a fixed 1 KiB (`kRequestOverheadBytes`, for coolwsd's multipart framing), so many tiny
requests are bounded too. Flow control, not failure: the kit is handed requests while
those it holds without a result total at most 16 × `max_payload_bytes` (`kHandedOffPayloads`;
always at least one); the rest stay `#BUSY!` in the outbox and go, oldest first, as results come.
That also bounds coolwsd's per-document queue (behind its 8 in-flight POSTs). Backstop for kit
memory: past 64 × `max_payload_bytes`, at least 1 GiB, of pending requests (`kHeldPayloads`), a
new request is `#N/A` (transient); the only pending request is never refused.

**Errors:** Failures finish as formula errors. Detail text is for logs only.

| Failure | Cell |
|---------|------|
| Timeout / transient wsd error | `#VALUE!` (retried after 30 s) |
| Service `status=error` / bad or missing JSON result | `#VALUE!` |
| Feature off in the kit's coolwsd.xml | `FormulaError::Blocked`, shown as `#BLOCKED!`, nothing sent |
| No Online kit (desktop) | `FormulaError::Blocked`, shown as `#BLOCKED!` |
| Over the held-bytes backstop | `#N/A` (retried after 30 s) |
| Interim pending | `FormulaError::Busy`, shown as `#BUSY!` |
| Plot-not-supported / ok `null` | informational / empty string |

**JSON:** Dumb scalar/array `Any` ↔ JSON only (no full JSON object-as-cell model); an object
inside `result` is `#VALUE!`, and so is a reply whose `status` or `error` is not a string,
`transient` not a boolean, `images` not an array, or any key or string not valid UTF-8.
Non-empty lists and rectangular 2D arrays (including N×1 columns) become `sequence<sequence<any>>`
for Calc matrix formulas; `[]`, `[[]]` and `[[],[]]` are an empty string (an empty cell, like
`null`). A list that mixes scalars and rows, or whose rows differ in length, or that is nested
deeper than a list of lists, is `#VALUE!` and cached like a result. Bare JSON numbers stay
scalars; one-element lists are 1×1 matrices.
Single-cell formulas currently keep only the matrix's top-left value; automatic spill is deferred.

**JSON depth:** service JSON nested deeper than `kMaxJsonDepth` (64, counting the reply object) is rejected and cached as `#VALUE!`; inside `result`, arrays stop at two levels (a list of lists).

## Build notes

`Library_pythoncompute.mk` links `tl` (JsonWriter), `vcl` (Application / Solar), and `comphelper` (hash, LOK check).
Online coolwsd keeps using `Poco::JSON` / `JsonUtil` on the broker side — do not pull Poco into
this AddIn. The AddIn is on by default; omit it with `--disable-python-compute`.

## Debugging

There are **two** log systems; the browser console will not show either.

**coolwsd / coolkit** (`LOG_INF` / `LOG_DBG` / `LOG_WRN`): set `coolwsd.xml`
`<logging><level>trace</level>` (or use `make run`). Grep logs for `pythoncompute` /
`Python compute`.

**Core AddIn inside kit** (`SAL_INFO("scaddins.pythoncompute", …)`):

```bash
export SAL_LOG=+INFO.scaddins.pythoncompute
```

Or after connect, protocol command `sallogoverride +INFO.scaddins.pythoncompute`.
Note: non-debug coolwsd may set `logging.lokit_sal_log` to `-INFO-WARN` by default — override
`SAL_LOG` (or that config) so Info lines from this area are not stripped.

Also confirm `security.python_compute.enable` is true in the **running** config and the compute
service answers `GET /health`.

## coolwsd config (`security.python_compute`)

| Key | Default | Role |
|-----|---------|------|
| `enable` | `false` | Gate remote compute |
| `url` | `http://localhost:8000/v1/execute` | POST endpoint |
| `api_key` | empty | Optional `Authorization: Bearer …` (omit header when empty) |
| `timeout_secs` | `60` | Script timeout; wsd waits a few seconds longer |
| `max_payload_bytes` | `16777216` | Largest request (code and data) and result, in bytes |
