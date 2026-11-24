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
| `volatile.*` | `XVolatileResult`, `XVolatileResultHardRecalc` and `XVolatileResultClaim` holder |
| `anyjson.*` | Calc `Any` ↔ dumb JSON via `tools::JsonWriter` (emit) and one `orcus::json_parser` pass for the reply; decodes the first image with `GraphicFilter` / `ReadDIB`; no NumPy |
| `bridge.*` / `.h` | Pending map, param cache, outbox + C API (`pythoncompute_set_wakeup`, `pythoncompute_take_requests`, `pythoncompute_complete`) |

## Wire

```
=PY(code; data?) → AddIn → XVolatileResult(Busy, shown as #BUSY!) + request in outbox → wakeup
                 → (kit poll) take_requests: id, code, init_script?, data?, shared → pythoncompute: frame (id, code, init_script?, data?)
                 → (wsd) multipart/form-data POST (meta, code, init_script?, data?) → compute service
                 → pythoncomputeresult: (document-level) → complete → ResultEvent
```

### Wire format

coolwsd POSTs each request as `multipart/form-data` with the parts `meta` (JSON: the request
`id` and `timeout_ms`, from `timeout_secs`), `code` (the raw UTF-8 source), for a document with
an init script `init_script` (its raw UTF-8 source) and, with a second argument, `data` (JSON). The
reply is a JSON object with `status` and `result` or `error`, the latter with an
optional `traceback`, and optionally `images[]`, whose entries hold `format` and `data_b64`; the
AddIn ignores `format` and detects the format from the decoded bytes. `max_payload_bytes` caps
the request (the bytes of `code`, `init_script` and `data`) and the result. The compute service of
WriterAgent 0.8.79 or later accepts this POST and sends `images[]` with `data_b64`.

The AddIn hands the kit the id, code, init script and data JSON as separate byte ranges
(`pythoncompute_request`), and whether the call asks for the shared session. The kit sends one
binary frame: the line `pythoncompute: id=<n> code=<n>[ init_script=<n>][ data=<n>][ shared=1]`,
with each part's length in bytes, then the parts in that order; `shared=1` has no part. coolwsd
builds `meta` from the id and the `timeout_secs` it also waits on, and POSTs it first, then the
other parts unchanged; a new part needs an entry in its `PYTHON_COMPUTE_PART_TYPES` and may need
`kRequestOverheadBytes` (`bridge.hxx`) raised.

The kit finds the C API with `dlsym` (globally, or in the AddIn library for non-merged builds;
`kit/PythonComputeEmitter.cpp`) on each input batch until found, installs the wakeup then, and
drains the outbox after load and on each new session; only an ongoing load or a background save
process holds requests back. The kit exports the session setting in
`COOL_PYTHON_COMPUTE_SESSION` at process start, so the first `=PY()` already asks for the right
session.

**Service contract** (writeragent compute service 0.9.6 or later): coolwsd POSTs each request
to `url` (its path must end in `/execute`), with `?session_id=` in the query, never in the body,
when the request runs in a shared session. Reset Python Session and the document's close POST an
empty body to the same path with `/execute` replaced by `/session/reset?session_id=`; only HTTP
200 with `{"status":"ok"}` is success. Any other reply, 404 included, fails the reset and nothing
is calculated again. A host outside the KIT allowlist has no reset endpoint, as a path that does not
end in `/execute` has none. A successful reset makes the document's `=PY()` cells (and only those)
run again in the new namespace; it is not Hard Recalculate. A reply may also carry
`"session_reset": true` when the service lost or evicted the namespace: the AddIn logs it and
asks the kit to run the document's `=PY()` cells once. Later such replies are only logged until no
request was pending for the transient retry window, so that recalculation, however long it takes,
cannot retrigger itself; a second loss in a busy document needs Reset Python Session. A
`session_reset` in the reply to an isolated request is only logged. An older service ignores
`session_id`, so cells run isolated without any message, and every reset fails. The service learns
the session from `session_id` alone and never sees `shared`.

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
`(sheet, col, row)` (or `(-1, -1, -1)` outside a document cell), the init script, any unpaired
surrogate (argument name and UTF-16 code unit), which has no UTF-8 form, the code, the data JSON,
and whether the call asks for the shared session, so two cells with the same formula run
independently.

**Shared session:** `security.python_compute.session` (which the kit exports in
`COOL_PYTHON_COMPUTE_SESSION` at start) is `isolated` (the default: every cell runs alone) or
`document` (all `=PY()` cells of a document whose user-defined property `PythonSharedSession` is
the boolean `true`, set under File > Properties > Custom Properties, run in one namespace; ODS and
xlsx keep the property; other documents run isolated). Calc passes a caller object exposing the
document's properties as `caller` to `getPy` (empty when there is no document), and the
AddIn reads the property from it on every `getPy` call (a few UNO queries and one property lookup
per cell, and a second lookup in `document` mode); a request that is shared says so (`shared=1` in
the kit's frame), and that is part of its cache key. In `document` mode, setting the property to a
new value or removing it reruns the document's `=PY()` / `=PYTHON()` cells once the Properties
dialog's remove-and-add burst settles (`ScDocShell::DoFlushDocInfo`), so each runs again in the
session it asks for; in `isolated` mode the property is ignored, so changing only it sends no
request. A kit reads
`security.python_compute.session` when it starts and coolwsd on each request, so switching to
`document` needs new kits, while switching to `isolated` runs open documents isolated at once.
coolwsd makes the session id and decides again: in `document` mode it shares a request only if it
says `shared=1`, and that can only select the document's own session. The per-document opt-in is
enforced by the kit's shared flag alone: coolwsd never reads the property, and a kit that asks
wrongly can only share its own document's cells. An older AddIn that ignores
`COOL_PYTHON_COMPUTE_SESSION` never asks, so its cells run isolated.

**Init script:** a document's user-defined string property `PythonInitScript` (File > Properties >
Custom Properties, type Text; ODS and xlsx keep it) is Python the service runs before the cells'
code, once per namespace: once per script for isolated cells, which each get a copy of its
namespace, and once for a shared session. It needs WriterAgent 0.9.5 or later. The AddIn reads it
on every `getPy` call, in every session mode, and sends it as `init_script` (omitted when empty
or not a string), which is part of the cache key; coolwsd forwards it as the `init_script` part.
When a change settles, Calc marks only the document's `=PY()` / `=PYTHON()` cells dirty and
recalculates them and the formulas their new results change, as Reset Python Session does, so a
document without such cells recalculates nothing; removing the property also reruns them. The
Properties dialog removes every custom property and adds them back by name on OK, and the deferred
rerun sees the final values, not each intermediate one; a change it sees during a calculation or
an undo action applies at the next property change, or to a cell when it next recalculates. The
script is capped at 64 KiB, measured as UTF-8 bytes of the script text; an over-cap script sends no
request and the cell shows `#VALUE!` with a reason naming `PythonInitScript`, its length and the
limit. The dialog edits one line: separate statements with semicolons. The service limits neither
the number nor the size of namespaces; one lives until the service runs out of memory.

In a shared session a result also depends on the namespace, so the identity rule changes for
finished results. Calc claims each `=PY()` result for the formula cell whose own evaluation uses
it, right after the call and before it listens to it or reads it
(`XVolatileResultClaim::claim` with the cell address), and the cache entry records that its cell
claimed its finished `Ok` result. A cell's first claim is its recalculation caused by the
result's arrival; when the same cell claims it again, `claim` returns true and Calc calls again,
as it would run a synchronous add-in again; that call sends a new request into the same volatile,
so Calc keeps its one `ScAddInListener`. One formula with the same call twice shares one run.
The AddIn keeps no request body after the hand-off. A rerun sets the Busy error but does not tell
the listeners, since Calc is interpreting: `take_requests`, the kit's drain, tells them after it
hands off the requests (a posted event tells them if no drain comes first), so the cell keeps its
last value until then and its dependents see `#BUSY!` as on a first run.
Claims of pending entries, transient errors inside their retry window and the Blocked error
change nothing. Hard Recalculate runs every matching entry again (see Cache entries). When the
service reports that it lost the namespace (`"session_reset": true`), the kit marks only the
document's `=PY()` cells dirty and recalculates them. After a reset
(this one or Reset Python Session) every finished shared result runs again at its next call,
claimed or not, and a shared request that was pending runs once more after its result, as it
may have run in a namespace without the other cells' state. A cell showing a transient error
sends again at the first recalculation after its window, in the current namespace. Cells run in
the order Calc interprets them: the outbox, the kit and coolwsd (one shared request at a time
per document; isolated ones run beside it) are all first in, first out. There is no dependency
scheduler: a cell that needs another cell's result must name that cell in `data`.

Limitations: an evaluation that is not a document cell's own formula (the Function Wizard, a
conditional format, a validation formula, a `LET` or `LAMBDA` body), and the extra evaluations of
a cell by multiple operations (`MULTIPLE.OPERATIONS`) and by iterative references, do not claim,
so they show the last result and run the code again only after a reset. A formula entered again
at an address whose finished result has the same code and data takes that result without a run of
its own if the address has not claimed it yet, and runs the code again if it has. Results are
kept by cell address: after a row or column insert or delete moves a cell, its next calculation
runs the code again. After Reset Python Session, a cell in the
retry window of a transient error or a `#BLOCKED!` cell does not run again; the former sends again
after its window. The reset marks only the document's `=PY()` / `=PYTHON()` formula cells dirty and
recalculates those, so an unrelated formula is not recalculated.

**Pending inputs:** a result with no answer yet is the Busy error (`#BUSY!`). In every session
mode, isolated included, a `=PY()` call whose argument is a Busy cell, a range that covers one, or
a matrix with a Busy element is not made: it is Busy too, as a formula is for any error argument,
so the wait passes on to its dependents. Busy is never sent as error text (see Errors in arguments).
A formula that propagates the error of a Busy cell (`=A1*2`, `A1:A3*2`) is Busy itself, so a
`=PY()` that reads it waits too, however many cells away the pending one is. The input's result
dirties the cell, which then calls. A copy of a Busy cell, such as the one undo restores, is dirty,
so its next calculation listens to the result again. A cell whose text really is `#BUSY!` is data.
While a cell is Busy, a recalculation of it settles: it reruns no call, and records its claims
only once its result is no longer Busy.

**Cache entries** are `{weak volatile, Pending|Ok|Error|Rerun, sheet, rerunWhenDone, retryAfter,
shared, claimable, claimed}`.
Results, errors raised by the user's code, and replies that cannot be parsed, are cached like `Ok`
(change the args or run hard recalc to retry). Hard recalc (`XVolatileResultHardRecalc`) marks
matching entries `Rerun` (or sets `rerunWhenDone` while `Pending`) and bypasses the transient retry
window; the next recalc reuses the same volatile and defers the `#BUSY!` listener notification.
Transient errors (coolwsd marks them `"transient":true`, such as transport, timeout or too large)
become `Error` with `retryAfter = now + 30 s` (`kRetryAfterMs`): the next recalc after that sends
again, so there is no retry storm. The AddIn's refusal of a request that holds an unpaired UTF-16
surrogate is cached as `Error` the same way; after the window the next recalc checks the request
again. Entries are never erased on error. A pending entry's key is never reused (its volatile is
held and its state is not `Error`). Each time the cache has doubled, lapsed entries are pruned; live
ones are never evicted. Calc's `ScAddInListener` keeps volatiles alive until the document closes.

**Limits:** one admin setting, `security.python_compute.max_payload_bytes` (default 16 MiB, also
for 0 or less; passed in by the kit), scales the budgets. A request over it is `#VALUE!` at once
(transient, retried after 30 s). The two budgets below count each request as its code, init
script and data plus a fixed 1 KiB (`kRequestOverheadBytes`, for coolwsd's multipart framing), so
many tiny requests are bounded too. Flow control, not failure: the kit is handed requests while
those it holds without a result total at most 16 × `max_payload_bytes` (`kHandedOffPayloads`;
always at least one); the rest stay `#BUSY!` in the outbox and go, oldest first, as results come.
That also bounds coolwsd's per-document queue (behind its 8 in-flight POSTs). Backstop for kit
memory: past 64 × `max_payload_bytes`, at least 1 GiB, of pending requests (`kHeldPayloads`), a
new request is `#N/A` (transient); the only pending request is never refused. A column costs one
bracket pair per cell in the request.

**Errors:** Failures finish as formula errors. The reason a reply carries (the service's error,
coolwsd's transport or timeout reason, or the AddIn's parse failure), or the AddIn's own reason for
a request it refuses, stays on the volatile as the `Reason` of its
`XVolatileResultDetail::getDetail()`, with the traceback of a failed reply beside it as the
`Details`; each is cut to 8192 UTF-16 code units and an ellipsis when the reply is read, the Blocked
error carries none, and the `Output` is empty. Calc keeps the reason and the traceback with the
error the call gave, and shows them only while the cell shows that error: the reason's first line,
without control or bidi control characters, trimmed and cut to 512 code units, is the cell's error
description in Online, and the status bar shows it after the error, as in
`#VALUE!: ZeroDivisionError: division by zero`. Online's error help also shows the traceback, when
the reply had one, without those characters but line feeds and tabs. A cell whose formula sheet
protection hides shows neither the reason nor the traceback. Of several failed calls in one
formula, the cell keeps the reason of the last one whose error it shows; IFERROR and IFNA drop the
reasons of the calls in the argument they replace, but a call in a LET binding keeps its reason
when the body absorbs it.

| Failure | Cell |
|---------|------|
| Timeout / transient wsd error | `#VALUE!` (retried after 30 s) |
| Service `status=error` / bad or missing JSON result | `#VALUE!` |
| ok, with images | the first image, as the cell's image result; `result` is ignored |
| An image that does not decode within the bounds below, or whose bitmap the backend cannot allocate | `#VALUE!` |
| An image whose text is over `kMaxImageBase64Bytes`, or whose base64 decode or a decoder step throws `std::bad_alloc` | `#VALUE!` (retried after 30 s) |
| Feature off in the kit's coolwsd.xml | `FormulaError::Blocked`, shown as `#BLOCKED!`, nothing sent |
| No Online kit (desktop) | `FormulaError::Blocked`, shown as `#BLOCKED!` |
| Unpaired UTF-16 surrogate in code, data or `PythonInitScript` | `#VALUE!`, no request; the reason names the argument and the code unit |
| Over the held-bytes backstop | `#N/A` (retried after 30 s) |
| Interim pending | `FormulaError::Busy`, shown as `#BUSY!` |
| ok, `null` result, no images | empty string |

**JSON:** Dumb scalar/array `Any` ↔ JSON only (no full JSON object-as-cell model); an object
inside `result` is `#VALUE!`, and so is a reply whose `status` or `error` is not a string,
`transient` or `session_reset` not a boolean, `images` not an array, or any key or string not
valid UTF-8.
On the request a range is always a list of rows (`[[1],[2],[3]]` is a column, `[[1,2,3]]` a row),
and several arguments are a list. The split follows depth: a top-level array whose elements are
all arrays of scalars is one grid; one that holds a bare value or a grid (an array of arrays) is an
argument list, so `[[1,2,3],[4,5,6]]` is one 2×3 grid, not two arguments. A single-cell reference
or literal is a bare value; `A1:A1` or a 1×1 matrix is `[[v]]`. Python sees both as a 1×1 range. So
a list of several arguments holds bare values and nested grids (`[5, [[1, 2]]]`). Splitting bare
values needs writeragent 0.9.6 or later; that service reads an older kit's flat range as one input
per cell, so upgrade both together.
In a result, non-empty lists and rectangular 2D arrays become `sequence<sequence<any>>` for Calc
matrix formulas; a flat list `[1,2,3]` is a column and `[[1,2,3]]` is a row. `[]`, `[[]]` and
`[[],[]]` are an empty string (an empty cell, like `null`). A list that mixes scalars and rows, or
whose rows differ in length, or that is nested deeper than a list of lists, is `#VALUE!` and
cached like a result. Bare JSON numbers stay scalars; one-element lists are 1×1 matrices.
Calc fits the result to a matrix formula: a single value, row or column repeats, other extra cells
are `#N/A`, and a smaller range truncates.
Single-cell formulas currently keep only the matrix's top-left value; automatic spill is deferred.
Scripts written against the flat convention change meaning: a column has shape (N, 1) in Python,
not (1, N), so `data[0]`, `len(data)` and `data.shape` change, and a flat result fills down
instead of across.

**Errors in arguments:**
- An error cell in a range or a matrix argument reaches Python as a string with its fixed English
  name: `"#DIV/0!"`, `"#VALUE!"`, `"#REF!"`, `"#NUM!"`, `"#N/A"`, `"#NAME?"`, `"#NULL!"`,
  `"#SPILL!"`, `"#CALC!"` or `"#BLOCKED!"`, and `"Err:<n>"` (Calc's error code) for an error
  without an English constant. The name does not depend on the UI language, and Python still runs.
  The add-in declares this per function with the `ERRORS_AS_TEXT` flag of
  `org::collaboraoffice::sheet::XAddInFunctionCapabilities`, which Calc reads once when it
  registers the add-in; the conversion is Calc's.
- A one-cell range is a range: `A1:A1`, `$A$1:$A$1`, `OFFSET(A1;0;0;1;1)` and `INDIRECT("A1:A1")`
  pass the error text, and so does a 1×1 matrix such as `TRANSPOSE(A1:A1)`.
- A circular reference in a range or matrix argument, including a range that covers the formula
  cell itself, still fails the call and Python is not called.
- An error in a cell reference or a scalar (`A1`, an `INDEX` that yields one cell such as
  `INDEX(A1:A3;2)`, `OFFSET(A1;1;0)`, `1/0`) propagates as the formula's error and Python is not
  called; write `A1:A1` to handle the error in Python. A one-cell range and a single cell name the
  same cell but arrive as different shapes (`[[x]]` vs `x`); only the formula decides which error
  rule applies.
- A Busy cell or element (a pending `=PY()` result, or a formula calculated from one) is not sent
  as text (`FormulaError::Busy`, `Err:1001`); the call is Busy and waits (see Pending inputs).
- A text cell that holds `#DIV/0!` and an error cell are the same string in Python.
- Text with an unpaired UTF-16 surrogate has no UTF-8 form: the call is `#VALUE!` and Python is not
  called. A surrogate pair is one character and is sent.

**Images:** the bytes of `images[]` come from the compute service, which runs the user's code. The
first entry's `data_b64` is the result; the other entries are checked as JSON and dropped. An empty
`images` array is no image, so `result` is used; a first entry without a `data_b64` string is
`#VALUE!`. The `data_b64` text must be strict base64 of a PNG, JPEG or BMP, and is at most
`kMaxImageBase64Bytes` (16 MiB) before the base64 decode; coolwsd's `max_payload_bytes` bounds it
too. SVG and SVGZ are not accepted, since an SVG's embedded `data:` images decode in any format and
size; TIFF is not accepted because its header does not bound its decode; GIF is not accepted because
its decoder inflates LZW data after the image is complete (a GIF is refused from its signature,
before the format detector walks its frames), and WebP because its decoder allocates Huffman tables
per header field and parses its header again for each 4096 bytes vcl feeds it; the detector refuses
a BMP over 24 bits per pixel, so a 32-bit RGBA BMP is `#VALUE!`; and it reads the 12-byte header of
an OS/2 BMP as a 40-byte one, so an OS/2 1.x BMP is `#VALUE!`. Before anything decodes, the header's
pixel size must be at least one pixel and at most `kMaxImagePixels`, 16,777,216 pixels in all (4096
× 4096 as a square). A PNG is refused unless it is the signature and a 13-byte IHDR chunk, then only
PLTE, tRNS, pHYs, tEXt and IDAT chunks: at most one PLTE (up to 768 bytes), tRNS (up to 256) and
pHYs (up to 9) chunk each, and at most 16 tEXt chunks of up to 4096 bytes; then a 0-byte IEND chunk
that ends the bytes, with at most `kMaxPngChunks` (16384) chunks in all; so an APNG, a PNG with an
`msOG` chunk (an embedded GIF), with compressed text or a colour profile (`zTXt`, `iTXt`, `iCCP`),
with bytes after IEND, or cut short, is refused. libpng inflates and drops image data after the last
row, so only the byte bound bounds the IDAT inflate, at about 1000 times the bytes. libpng refuses a
PNG wider or taller than 1,000,000 pixels though it fits the bound. The image then decodes with
`GraphicFilter` in the format its header names, a BMP as its DIB alone with `ReadDIB`, so an
animation trailer after it is not read. The decoded size is checked against the same bound after the
decode, and an image over it, or an animation, is `#VALUE!` once decoded. A JPEG whose image data is
truncated or corrupt, or a PNG whose image data is corrupt, may not be `#VALUE!`: the reader keeps
what it decoded before the fault, and the rest of the image is filled. The decode runs on the main
thread when the result is delivered, so a large valid image stalls the kit for the length of its
decode. A progressive JPEG is bounded by vcl's limit of 100 scans (`LIMITSCANS`,
`vcl/source/filter/jpeg/jpegc.cxx`). The decoded image goes to Calc as an `XGraphic` in the result
`Any`, and the cell shows it as its image result. The add-in drops the image's `GfxLink` after the
decode, so the result keeps only the decoded bitmap, not the file bytes.

**JSON depth:** service JSON nested deeper than `kMaxJsonDepth` (64, counting the reply object) is rejected and cached as `#VALUE!`; inside `result`, arrays stop at two levels (a list of lists).

## Build notes

`Library_pythoncompute.mk` links `tl` (JsonWriter), `vcl` (Application / Solar, `GraphicFilter`), and `comphelper` (hash, LOK check, base64).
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
| `max_payload_bytes` | `16777216` | Largest request (code, init script and data) and result, in bytes |
| `session` | `isolated` | `isolated` or `document` (one namespace per document whose `PythonSharedSession` property is true); see Shared session |
