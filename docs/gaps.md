# Gaps and unknowns

Missing behavior and unproven claims, ranked by risk to [`philosophy.md`](philosophy.md).
Implementation order: [`vision.md`](vision.md).

Remove closed gaps.
Keep current measurements and their limits.
Do not keep a history of completed work.

## Unknowns

### 1. OS chat window and generated tools

**Unproven.** Sustained usefulness of generated tools needs more human evidence.
A detected host command runs headlessly only when its provider's terms permit that use.
The local model stays the default.
The interface can change without a second runtime.
Devices of one user can sync encrypted data.

**Status.** The chat window is `examples/os`.
It keeps each message on Headless and Desktop and restores recent chat turns from workspace Store key `os.turns`.
Chat and tools share one workspace and one message field.
The pinned local model is the default provider. Settings can select Kimi with a session key or `KIMI_API_KEY`.
Scuzz saves `os.provider` in Store and restores the selected provider in a new session without saving the API key.
Local chat proposals stay limited to simple local controls with Store persistence. Kimi chat proposals also allow tabs, JSON records, shared workspace keys, and button-triggered public HTTP GET reads, and exclude daily resets, background timers, notifications, and background network loops. Kimi chat system prompts include saved tool summaries.
Chat and tool generation use the selected provider. `Use for tool` copies an assistant reply into the shared draft without sending chat.
Local tool generation uses up to three full-file model calls with compact kit rules and epoch checks for Cancel. Kimi uses up to three tool calls with thinking enabled and supports Cancel. Initial model/payload errors on both providers now retry with `initialRetryPrompt` (a shorter-code instruction for output-limit errors, strict payload format otherwise; context overflow stops retry).
Kimi prompt blocks cover multi-tab `View.tabs`/`View.section`/`View.listTile`, JSON record persistence with `Store.getShared`/`Store.setShared`, and button-only `Net.httpGet` with `IO.attempt` and `IO.timeout`.
`Store.getShared`, `Store.setShared`, and `Store.deleteShared` share string keys across all tools in `.scuzz/os/shared-store.json` (or `SCUZZ_OS_SHARED_STORE`), while `Store.get`/`set`/`delete` remain per-tool. `Store.listShared()` returns `IO[List[(String, String)]]` of all shared keys sorted by key without key-name hardcoding. `Store.appendShared(key, itemJson)` performs the entire shared JSON array append under one cross-process lock hold so concurrent window appends do not overwrite each other. Tools get `SCUZZ_OS_SHARED_STORE` on gate runs, Headless behavior runs, and Desktop Open. Shared Store writes replace the file atomically through `Fs.write`, with per-key merge under a cross-process lock. Live `Store.setShared` and `Store.deleteShared` take a `fcntl` write lock on `<shared-file>.lock` plus a process-local busy flag, retry with timer sleeps up to about 6 s, and release the lock through `IO.ensure` on success, error, or cancellation. Simulation uses fake FS without locks. Verified with a 4-process C unit test, a 6-process compiled Scuzz writer test keeping all 240 keys and all deletes, and identical evaluator and compiled `examples/io` fuzz results. Writers outside `Store.setShared` and `Store.deleteShared` do not take this lock, and lock timeout fails with `Store: lock acquire timeout`. The `.lock` sidecar file stays on disk by design.
The Tools pane has a Shared workspace data card with `Refresh data`, saved-tool preview images on selection in live sessions, and a shared-data digest (keys plus capped values) in Kimi tool prompts and chat. On Kimi chat, `chat-data` returned `purple-sprocket-17` and team size `7` from a seeded shared Store file; a live Headless OS UI chat run rendered assistant bubble `espresso-93` for question `What is cafe.stock in our shared workspace Store?`. Live checks on Headless confirmed card startup text and `Refresh data` label updates after an external file edit. Live Headless checks with an isolated `SCUZZ_OS_SHARED_STORE` seed file also confirmed `Export shared data` writes byte-equivalent JSON to `build/os/shared-store-export.json` relative to the OS working directory and sets the canonical export path in `diagnostic`, and confirmed `Refresh data` renders new keys after an external shared-file edit. Live `Import shared data` round trip (`LIVE_SHARED_IMPORT_MERGE_OK`) restored exported `a` and `b`, overwrote externally changed `b` back to its exported value, kept an extra post-export key `c`, and refreshed the card lines and diagnostic `Imported 2 shared keys from ...`. Live `Reset shared data` modal check (`LIVE_SHARED_RESET_MODAL_OK`) on an isolated two-key shared file confirmed modal open and `Keep shared data` left the file unchanged, and `Confirm shared reset` deleted both keys to `{}`, set `diagnostic` `Cleared 2 shared keys.` on label, emptied the card, and left private OS Store untouched. With `SCUZZ_OS_KIMI_PROOF=schema-reuse` on an isolated `SCUZZ_OS_SHARED_STORE` seed file, Kimi generated a spending summary reader using key `ledger.entries` and field `price` that appeared only in the shared-data digest (neither string appeared in the user request), computed `Total: 10.50`, and rendered `Espresso` on a fresh Headless start. `SCUZZ_OS_KIMI_PROOF=cross-tool` passed in 54 s of model time on Kimi: Tool A (`Bookmark(siteName, url)` records under `bookmarks.items`) ran on Headless and saved `MarsRover9`. Tool B was generated with neither key nor field names in its user request, discovered `bookmarks.items` and `siteName` from the shared-data digest, showed `MarsRover9` and `Bookmark count: 1` on startup, and showed `SecondLink5` and count 2 on a fresh run after an external shared-file write. Both preview PNGs were inspected.
Scuzz formats each candidate with `scuzz fmt`, checks it, and runs a state-checked Headless smoke gate before Open. The smoke gate taps up to two non-tab tap targets when present, checks surviving labels and typed field text, and restores candidate private Store data. All gate Headless runs receive `SCUZZ_OS_SHARED_STORE` pointing to a candidate-local `build/gate-shared-store.json` seeded from the shared Store, so gate runs never touch or restore over the live shared file. A passing candidate renders its Headless `build/snapshot.png` inside the Tools pane. Live non-vacuous check on Kimi (`GATE_SHARED_ISOLATION_OK`): a candidate that wrote `gate.probe.heartbeat` at startup and `gate.probe.bump` on its button passed the gate and left the seeded real shared file byte-identical (`{"keep":"original-value-42"}`), while the gate copy held both probe keys plus the seeded key and the OS data card showed only `keep`.
Open runs the candidate on Desktop, and Apps launcher `Open` opens saved tools while other tool windows stay open. Close stops every open tool window by pid and restores the prior stage.
The user can accept, reject, revise, delete, or reset data for a tool. `Undo revision` restores source, tool Store state, and catalog entry from before the latest accepted revision.
A live session restores every saved tool from `.scuzz/os/tools.json` with its Store data and generator label (`gen` is `Local` or `Kimi`).
`String + String` fails check with a message that points to `Str.concat` or interpolation.
CI checks `examples/repair` and `examples/os`, runs the OS chat on Headless, proves tool restore, and replays the OS corpus.

**Current measurements and limits.**
OS fuzz with the compiled engine passes 97 of 97 required claims in corpus-only mode with 22 of 22 triggers fired and 16 of 16 sometimes reached. Live Kimi chat with a seeded restored tool (`Espresso tracker` private Store containing `favoriteDrink: cortado-47` and `api_token: TOPSECRET_SHOULD_NOT_SEND_123`) replied `cortado-47` to a question about its favorite drink (`PRIVATE_TOOL_STORE_CHAT_OK`); pure oracle `privateToolDigestSkipsSecrets` verifies secret-like keys are omitted from the digest. A compiled nonzero search run promoted `corpus/search-42-58.toml` (Create then Accept then Revise with an empty draft), which exposed a missing empty-draft branch in `toolRevisionFailurePreservesAccepted` (`Revise tool` with empty draft keeps stage and shows `Describe the tool before creating it.`). Added the branch; both compiled and evaluator `--replay` of that entry pass, and full compiled corpus replay passes. CI slices `kernel`, `tyck`, `codegen`, `compiler-cases`, `hello`, `kits`, `ui`, and `runtime` pass with the new kits, diagnostics, prompt blocks, and View ownership fix. The complex Kimi suite (`SCUZZ_OS_KIMI_PROOF=complex`) passed 4 of 4 complex apps with Headless behavior and restart checks in 2m 52s total on macOS ARM64: tabbed JSON notes on shared Store `notes.items` (24.6 s), a cross-tool shared reader of pre-seeded `notes.items` (19.8 s), a city weather dashboard fetching Open-Meteo on `Load weather` and reloading its cached label (13.1 s), and a four-habit `View.grid` board with progress and reset (83.5 s). Saved preview PNGs were inspected and render cleanly. A full unseeded live OS UI session (`scripts/os_kimi_session.py` on Kimi) for a tabbed Notes/Stats tool passed in 154 s with Desktop Open and Close, source preview, custom Headless input and restart checks (`AlphaNote7`), a UI `Revise tool` adding `Clear all`, custom Headless checks on the revision (`BetaNote8`), `Undo revision` restoring the exact prior source, and session 2 restore. That run exposed a dump bug: `Bytes` values share `SzString` with raw non-UTF-8 and NUL bytes, and signal JSON escaping truncated at NUL and emitted raw invalid UTF-8 into `debug.json`. Fixed in `rt_util.h` and `signal.c` with length-aware UTF-8-validating escaping (`\u0000` and `\ufffd`), covered by a new `test_ui` case under `make -C crates/runtime test`. Candidate preview bytes now sit in a `$mirror` signal so PNG payloads stay out of `debug.json` and timelines. `scripts/os_kimi_session.py` button pickers also skip tab headers. The `kernel` CI slice also passes with a `let` parser-hint case checked across human, JSON, and LSP diagnostics. With the checkout CLI on macOS ARM64, the full CI `hello`, `ui`, `tyck`, `tyck-replay`, and `codegen-replay` slices all pass, including exact evaluator and native timeline and claim parity checks.
The local 3-case tool suite (`SCUZZ_OS_KIMI_PROOF=local`) passes 3 of 3 in 4m 25s (counter 83.2 s, reading list 100.8 s, slider volume 58.6 s). This is one finite run on one host.
After making the checkbox and `controlsExample` blocks keyword-selected (`localNeedsControls` on request plus source text), the same `local` suite passed 3/3 again with all three cases on their first attempt and zero repairs: counter 99.4 s (2040 prompt, 642 completion tokens), reading-list 106.9 s (2043 prompt, 953 completion tokens), and slider-volume 100.1 s (2650 prompt, 582 completion tokens, still receiving `controlsExample` via `slider` and `volume` keywords). Counter and reading-list prompt tokens dropped from about 2660 to about 2040. `localKitFacts` already states compact signatures for checkbox, switch, slider, segmented, select, and editor on every Local prompt.
Ground-truth check on lambdas found that `(acc, n) =>` IS valid Scuzz tuple-pattern syntax for one tuple argument (desugared by `fmt` to `__tup` match), so earlier prompt rules claiming `never (a, b) =>` were inaccurate: `(b, i) =>` failed on `List.filter` only because `filter` passes one item, not a pair. Prompts now state the accurate one-item kit callback rule and `List.foldLeft` tuple callback. Diagnostics improved: tuple pattern on non-tuple explains the one-item callback rule, and `Unit` body in `IO[Unit]` suggests `IO.pure(...)`. Regression `diagnosticHintTypes` added to `tyck`; verified with `tyck` native binary (`tyck-ok`), compiled `tyck` fuzz (39/39 required), and compiled `os` fuzz (70/70 required, 16/16 triggers).
Inspection of real Local failure archives found `let trimmed = Str.trim(raw)` failing with generic `unexpected token` (word-count attempt 1). `Parse.parseErrorNotes` now upgrades `let`-adjacent parse hints to `pure binding name = expr (Scuzz has no let keyword)` and an unbound bare `let` reports `unbound variable let: Scuzz has no let keyword; bind pure values with name = expr`. Both prompts also state `never let name = expr`. Verified by `./scripts/ci.sh kernel` (human, `scuzz check` JSON, and LSP diagnostics share the hint and span) and compiled OS fuzz (70/70, 16/16 triggers). Whether this eliminates all `let` retries on a multi-case suite is not yet measured.
A third 3-case Local batch suite (`local3` via `SCUZZ_OS_KIMI_PROOF=local3` in `Tool.liveLocalSuite3`) covers dice with Store persistence, manual Start/Stop stopwatch with Store, and checklist toggle with Store. It passed 3/3 in 5m 45s total, all three on their first attempt with zero repairs and through the full check and Headless gate (`localBenchCase` uses `generateLive`): dice-store 99.6 s (2461 prompt, 620 completion tokens), stopwatch-store 91.2 s (2693 prompt, 609 completion tokens), checklist-toggle 130.6 s (3012 prompt, 956 completion tokens). All three completion counts fit under 1024 tokens as well as the current 1536 cap. This is one finite run on one host.
A second 3-case local suite (`local2` via `SCUZZ_OS_KIMI_PROOF=local2`: two-team scoreboard with Store, word counter with empty-input handling, and `View.segmented` level label) first scored 2/3 in 10m 0s under a 1024-token output cap: `scoreboard` hit the cap and failed at 346.8 s, `word-count` passed in 162.6 s after one repair, and `level-segmented` passed in 67.7 s. With `ctx-size 6144`, `n-predict 1536`, and `max_tokens` 1536 in local edit bodies, all three `local2` cases passed on their first attempt with zero repairs in 4m 57s total (scoreboard 141.2 s at 1111 completion tokens, word-count 70.7 s at 588 tokens, level-segmented 62.5 s at 481 tokens). Suite runs clear per-attempt logs before each case and archive them to `build/os/generation/local-<slug>-reply-<n>.json` and `local-<slug>-error-<n>.txt`. `scuzz models` metadata reports `context_tokens: 6144` and `output_tokens: 1536`.
The local model runs with a 6144-token context (about 4608 prompt tokens for tool edits) and a 1536-token tool edit output cap. Multi-attempt local repair can still take several minutes per attempt on CPU.
`scripts/os_live_workspace_session.py` passed on Kimi on macOS ARM64: writer generated in 16.4 s and reader in 13.9 s, both first try with zero repairs. Apps launcher opened both Desktop windows concurrently and `Close` stopped both pids. As concurrent Headless server processes on the default shared Store file, the reader showed `0 wishlist items` after writer items 1 and 2 were saved, stayed unchanged before `Refresh`, and after `Refresh` showed `2 wishlist items`, `OatMilk...`, and `RiceCake...`. `Repair.finish` now returns `Check.check`-clean source unchanged so elaboration never mangles valid record field reads such as `row.size` or `row.head`. `examples/repair` proof and corpus fuzz pass with this change.
Unseeded `scripts/os_kimi_session.py` passes end to end on macOS ARM64 for Kimi (35.9 s to 105.8 s total on simple domains) and Local (237.3 s total, one local repair). It checks chat proposal, `Use for tool`, candidate gates, source preview, Desktop Open and Close, Accept provenance, and session 2 restore.
Its `--checkbox-check` flag runs three separate Headless processes to verify that toggling a checkbox and tapping its action button changes text labels and writes Store, and that a fresh process restores the same state. A local three-checkbox habit tracker first failed 0/3 in 9m 02s (all three attempts repeated `List.repeat(0, 3)` and derived `Signal.map` checkbox signals). Adding exact List kit facts and a Headless-verified checkbox plus Store reference to both prompts made Local pass first try twice (105.3 s gate, 174.1 s session; then 115.4 s gate and a passing `--checkbox-check` with labels `0 of 3 done` -> `1 of 3 done` -> fresh `1 of 3 done` and Store `{"water":"1","read":"0","walk":"0"}` in 168.0 s total).
Local `View.select` dropdown picker (`Work`, `Home`, `Ideas` with an `Apply` button) also passed first try with zero repairs in 93.2 s gate time (163.6 s session). `scripts/os_kimi_session.py --select-check` verified on Headless that `ArrowDown` and `Enter` after tapping the select changed `selects` value from 0 to 1 and that tapping `Apply` kept a non-empty a11y tree. The local tool prompts also include the checked multi-widget reference (`controlsExample`) used by Kimi. A Local `View.editor` notes scratchpad with `Save note` and Store load on startup then passed first try with zero repairs in 79.2 s gate time (124.4 s session). `scripts/os_kimi_session.py --editor-check TEXT` focuses the editor via an a11y `focus` action, types `TEXT` with no field index, taps the first button, and verifies `TEXT` in the editor value, tool Store file, and a fresh process's editor value. It passed with `editor_value='Buy milk and eggs'`.
`--persist-input-check VALUE=SUBSTR` types a value on Headless, taps the primary action, and requires `SUBSTR` in text labels both right after and in a fresh Headless process without further taps. A first Local bill-split run passed creation and showed `6.25` after typing `12.5`, but its fresh-process labels were only `['Split Bill']` (it restored input and initialized result label to `""`). Adding the shared pure formatter and `floatStoreExample` reference to both prompts made Local pass the same bill-split wish and `--persist-input-check 12.5=6.25` first try (`before=[] after=['6.25'] fresh=['6.25']` in 91.3 s gate and 159.8 s session).
Oracle `toolInitialRetryPromptTargetsCause` verifies both branches of `initialRetryPrompt` and preservation of the base prompt; the shortened-retry prompt was not forced against a real token-cap truncation live. A live Kimi tip-calculator session after this change passed after one gate repair (27.1 s gate, 70.9 s session): typing `40` on bill and tapping Compute gave `Tip: 6.00 | Total: 46.00` on Headless.
Text replace reference (`replaceBlock`) states `Str.replace(text, find, replacement)` is pure 3-argument literal replacement of non-overlapping occurrences (no `Str.count`, empty find returns original text, so guard empty find) plus `Str.toUpper` and `Str.toLower`. A Local find-and-replace wish passed first try in one model call (125.4 s gate, 202.9 s session, 3197 prompt and 859 completion tokens). A reusable script option `scripts/os_kimi_session.py --headless-events JSON --headless-expect SUBSTR [--headless-fresh-expect SUBSTR]` runs an inject script on the accepted tool on Headless (restoring prior Store afterwards) and checks expected label substrings after events and optionally in a fresh process. It found `bXYXYa` after replacing `an` with `XY` in `banana`. Custom event lists also accept `{"tap_label":"..."}`, `{"type_index":N,"value":"..."}`, and `{"type_label":"...","value":"..."}` resolved from the initial Headless dump before running. Substring matching does not prove absence of extra stale labels. `--revise-headless-events JSON` with `--revise-headless-expect SUBSTR` (and optional `--revise-headless-fresh-expect SUBSTR`) runs the same check on a revised tool after Accept and before Undo when used with `--revise-wish`. A live Local date session passed create, custom initial Headless check (`2026-01-31` plus `Add days` -> `2026-02-10`), revision adding a persisted `Reset` button, custom revised Headless check (`Reset` -> `Not calculated` both after tap and in a fresh process), Undo source restore, and session 2 restore in 328.8 s total (create gate 123.6 s; revision also one model call with zero repairs at 2779 prompt and 1017 completion tokens).
Expense sum reference (`expenseBlock`) teaches `List[Float]` summing with `List.getOrElse` index recursion (avoiding foldLeft multi-name callback syntax) and Store persistence as newline-joined formatted strings with one pure `totalText` helper called after `Store.set` and at startup. A Local expense tracker wish passed first try in one model call (125.6 s gate, 199.3 s session, 2805 prompt and 878 completion tokens): adding `12.5` then `7.25` gave labels `Total: 19.75`, and a fresh Headless process also gave `Total: 19.75`. Custom Headless event expansion in `os_kimi_session.py` now inserts `pump` steps after each expanded action so async button handlers settle before the next field input.
Checklist row-toggle reference (`checklistBlock`) teaches two `Signal[List[String]]` lists (`tasks` and `done`), unique task names, `toggleIn` membership toggle, and one pure `doneSummary` helper restored from Store. A Local checklist wish passed first try in one model call with 3012 prompt and 932 completion tokens (135.4 s gate, 211.4 s session). `scripts/os_kimi_session.py --checklist-check` verified on Headless: adding `Milk` gave labels `0 of 1 done`, tapping Toggle gave `1 of 1 done`, and a fresh Headless process without taps restored `["Task Checklist", "Milk", "1 of 1 done"]`. Checklist requests get `checklistBlock` instead of the `checkboxBlock` example so the prompt gives one coherent toggle pattern. The check proves one-task toggle persistence, not multi-row ordering or duplicate titles.
Tool prompts also carry verified `Random.nextInt` and `Clock.monotonic` facts plus checked dice and manual Start/Stop stopwatch references (`Kimi.randomClockBlock()`). A Local dice roller passed first try in 97.4 s gate time (193.8 s session). `scripts/os_kimi_session.py --dice-check` taps the roll button in 10 fresh Headless runs and requires at least 8 label changes and at least 2 distinct outcomes; the run changed labels 10 of 10 times with 5 distinct outcomes. A Local manual stopwatch passed first try with one model call in 121.6 s gate time (174.6 s session). `--stopwatch-check` taps Start, waits in a live Headless process, and taps Stop: labels moved from `['Stopwatch', 'Stopped', 'Elapsed: 0.00 s']` to `Running` and back to `Stopped` with `Elapsed: 0.88 s`. `--dice-check` does not prove die-face distribution uniformity. `--stopwatch-check` checks label updates and rejects `nan` or `inf` labels, but does not prove exact Store restore or long-run timing accuracy. Manual `pump` in an inject script advances no fake-clock time in a non-fuzz Headless run, and `pump` steps 0 iterations in manual mode, so elapsed-time checks use a live Headless session with real wall time between taps.
Kimi and Local tool prompts now share `Kimi.domainBlocksFor` and `Kimi.controlsHintMatch` for keyword-selected reference examples (`Kimi.kitNotesFor`), so Kimi no longer receives all domain and widget examples in every call (`newToolRules(hintText)` and `toolRules(hintText)` take the hint text). Oracle `kimiDomainPromptSelection` checks that dice, stopwatch, and counter prompts include only their matching domain references. A live Kimi date-offset session with domain-selected `kitNotesFor` passed first try (19.1 s gate, 67.5 s session, `--persist-input-check 2026-01-31=2026-02-10` with after and fresh labels both containing `2026-02-10`).
Local tool prompts now select domain blocks (`randomBlock`, `clockWatchBlock`, `dateShiftBlock`) by keywords in the lowercased request and user text so adding domains does not grow every Local prompt past the 4608-token prompt budget (`checkContext` enforces prompt plus 1536 output <= 6144). `Clock.parse` returns `Option[Int]` and needs a full ISO timestamp with zone (`YYYY-MM-DDTHH:MM:SSZ`), so the checked `dateShiftExample` appends `"T00:00:00Z"` to a 10-character `YYYY-MM-DD` string; bare dates and invalid calendar dates such as `2026-02-30` return `Option.None` on Headless.
A first Local date-offset session exposed a Local chat failure mode: Inkling 2 Mini emits reasoning into `message.reasoning_content` even with `--reasoning off` and `reasoning_effort` `"none"`, and a 256-token reasoning budget cut can end the turn with empty `content`. Local chat now sends `reasoning_effort` `"low"`, strips thinking text, and retries once on empty content, and the server uses `--reasoning-budget-message` to end thinking into a final answer. A 512 reasoning budget worked for chat (6/6 non-empty in a direct probe) but raised tool `reasoning_content` from about 1100 to 1700–2230 characters and slowed tool calls, so the server budget is back to 256 tokens with budget message `'Stop thinking now and write the final answer.'` and chat `reasoning_effort` `"low"` (3/3 non-empty in a direct probe at 651–796 character reasoning lengths). Chat failures now store `role = "error"` turns that render without `Use for tool`, are excluded from model history, and are saved to `os.turns`. Restore sets `count` to the number of restored `you` turns rather than all turn length. `scripts/os_kimi_session.py` fails fast on error turns. With these fixes a Local date-offset wish passed `--persist-input-check 2026-01-31=2026-02-10` first try (`after=['2026-02-10'] fresh=['2026-02-10']`, 155.5 s gate, 206.0 s session, one tool model call at 3352 prompt and 1158 completion tokens). Local chat still samples at temperature 0.7, so non-empty replies are not guaranteed for every prompt.
With domain-selected prompts and the final 256-budget chat config, `local2` passed 3/3 again (scoreboard 152.6 s first try, word-count 222.5 s after one repair of a line-2 syntax error, level-segmented 113.5 s) and the same Local date-offset session passed first try again (133.6 s gate, 210.8 s session, one tool model call at 4007 prompt and 810 completion tokens). The 4007 prompt-token run leaves about 600 prompt tokens below the 4608 budget, so prompts should keep selecting only relevant domain blocks.

Its optional `--persist-check`, `--input-check VALUE=EXPECT`, and `--revise-wish` flags passed live on both providers on the tested tools. Full create, revise, accept, Headless input check, Undo, and restore passed for Kimi in 58.0 s and for Local in 251.3 s with zero local repair calls.
The Kimi 6-job tool sweep passes 6 of 6 in about 111 s and the 4-job Kimi revision suite passes 4 of 4 in about 52 s. These finite suites do not prove broad reliability.
Kimi thinking tool calls take about 50 to 120 s per call on complex tools. Kimi checks need network and a credential and do not run in default CI.
`complex2` on Kimi measured 3/4 on the first pass: Map word frequency (`cat: 3` order and restart) passed in 13.3 s; CSV budget import, `summary.csv` file export, and restart total (`1269.75`) passed; and the JSONPlaceholder post reader showed the real post 4 title `eum et est occaecati` and restored it from Store (`pass`). Multi-filter inventory failed its 3 calls after multi-statement match-arm parse errors and passing plain `List[Item]` to a `Signal[List[Item]]` parameter. Added numbered Kimi failure archives, `argMismatch` `Signal`/`Unit` hints (`tyck` `diagnosticHintTypes`), and prompt rules for distinct Signal names and one-expression match arms. Re-running `filter-inventory` passed in 63.5 s after one repair. One run also saw a transient non-JSON `<system>Success. </system>` text reply that `initialRetryPrompt` recovered. CI `maybe_wipe` clears `build/` archives, so copy evidence elsewhere before running CI slices.
Building modal overlays and image viewers exposed a native compiler View ownership bug: a local `View` bound in a `for` `=` block (desugared to `match`) and placed in `View.column([...])` or `View.showWhen` was released twice or adopted without its own ref, causing segfaults or missing child views (`Save` and `Cancel` buttons vanished from an open modal's `taps` dump). Fixed in `Emit.scuzz`: only tagged move `View` parameters transfer refs into containers; reading any other local `View` binding retains once and returns an owned slot so every container/wrapper gets its own reference. Verified by a 12-case native and AddressSanitizer matrix (all exit 0 with complete view dumps and zero ASan reports) plus `codegen` `viewLocalOwn` (`ir-ok`). `imageBlock` and `overlayBlock` added verified references; `Json.decode` placement facts and error hint added. Live Kimi results: `http-image` fetched and rendered a real `placehold.co` PNG (`Fetched picture` image role) and cached status across restart (22.8 s); after fixing a test-script mistake that did not re-open the modal in a fresh Headless process, `modal` generated and passed modal-open Save field/button discovery, typed `ModalBook9`, Save to Store, and fresh-restart persistence (31.1 s). Both final screenshots were inspected. Note macOS LSan (`detect_leaks=1`) is unsupported on this host, so ownership checks used `detect_leaks=0`.
A combined complex Kimi app (enum priority, modal dialog with two fields and Cancel/Save, Board and Summary tabs, JSON records in shared Store, and numeric record field `size`) passed on Kimi: generated and accepted in 61.0 s with zero gate-failure archives, modal Save rendered `DesignMock99`, `Priority: Medium`, and `Size: 5` on Board, Summary tab showed `Tasks: 1` and `Total effort: 5`, and a fresh Headless process restored `DesignMock99` with priority and size. An earlier run of that prompt hit `List.len arg type mismatch: expected List, got Main.Task` because `Repair.finish` elaborated partially broken source and rewrote `t.size` into `List.len(t)`. After restricting elaboration in `Repair.finish` to results that pass `Check.check`, and later testing a cross-window script whose reader failed three attempts on `IO[IO[Unit]]` Refresh handlers, prompts gained the `reloadTasks` reference and the compiler gained a nested-IO `bodyMismatchMsg` hint (body returns nested IO, do not wrap IO in `IO.pure`).
The new `chipExample` reference block (`choiceChip`, `radioGroup`+`radio`, `filterChip`, `expansionTile`, `onSubmit`, `dangerButton`) passed `sourceOk` and a live Headless check: tapping Home, Grid mode, Starred filter, and Details and typing then pressing Enter rendered `Category: Home`, `Layout: Grid`, `Starred: yes`, `Hidden detail body`, and the typed item, and Clear reset it. A live Kimi tool request for a task filter board using these controls adopted all six kits (`choiceChip`, `radioGroup`, `radio`, `filterChip`, `expansionTile`, `onSubmit`), passed the gate first try in 69.6 s with zero gate-failure archives, submitted `EnterChipTask77` with Enter into `Last task: EnterChipTask77` and the list card, and restored `Last task: EnterChipTask77` on a fresh Headless process.
A live Kimi shared task toggle tool (`FIELD_PRESERVE_KIMI_OK`) generated after `jsonUpdateBlock` used `Json.set` in its accepted source and toggled `done` from `0` to `1` on `{"title":"milk","size":5,"colorCode":"teal","done":0}` while preserving both `size` and `colorCode` (fields never present at generation time, since the seed key was added only after Accept). It passed on its third model call after two gate repairs (`122.3 s` to candidate). CI slices `kernel`, `tyck`, `codegen`, `hello`, `kits`, `runtime`, and `ui` all exited 0 on these sources, and the `ui` slice ran OS fuzz with 94 of 94 required claims passing on the later corpus check (93 in the slice run before the private-digest oracle).
Repeated identical live `scuzz exec` commands used to be silently skipped because `take_inject` compares whole-file text and `scuzz exec` wrote byte-identical JSON. `scuzz exec` now writes a fresh UUID `nonce` field per call. Verified with three identical `scuzz exec tap id:outlined:Refresh` calls on one live Headless daemon advancing `pumps` 1 to 30 to 49 to 68; `ci.sh ui` also checks a second identical `+1` exec reaches `count` 2. A full live Kimi multi-tool evolve and undo proof (`SCHEMA_EVOLVE_UNDO_OK`) generated a shared writer (`studio.tasks` records `title` and `done`, 48.7 s) and a schema-discovering reader (176.0 s). Reader showed `1 task from studio.tasks using field title` and `Milk5`. While reader stayed open, writer was revised through OS UI to add a `tag` field, accepted with a fresh updated preview PNG, and added `TeaTag7`; pre-revision `Milk5` loaded with `tag` `general`. Reader `Refresh` then showed `2 tasks` with both `Milk5` and `TeaTag7`, and OS `Undo revision` restored exact original writer source and byte-identical pre-revision preview PNG.
A live two-writer cross-tool round trip on Kimi (`CROSS_WRITER_ROUNDTRIP_OK`) proved two-way shared list interop: Tool A (`Shared idea notebook`, 16.8 s) wrote `AlphaNote111` to shared key `ideas.items` using `Store.appendShared` with fields `title` and `done`. Tool B (`Shared idea writer`, prompt contained neither key nor field names and did not name `Store.appendShared`) chose `Store.appendShared` in its accepted source and passed gate first try in 146.0 s while leaving the real shared list at length 1 (gate isolation on seeded copy). B loaded `AlphaNote111` on startup and appended `BetaNote222` with the same fields (`title`, `done`). Still-open A tapped `Refresh` and rendered `2 ideas saved` with both `AlphaNote111` and `BetaNote222`. CI slices `tyck`, `codegen`, `compiler-cases`, and `kits` also passed after the `listShared` and `appendShared` kit table and extern additions.
`SCUZZ_OS_KIMI_PROOF=capstone` passed 3 of 3 on Kimi in 2m 33s: shared JSON finance hub with tabs and Summary total `Total spent: 16.75` after fresh restart (30.7 s); 3-column kanban moving `BuildUI` via `Next` to `Doing: 1` and restoring position on restart (23.5 s); and journal editor restoring title `Daily`, body `alpha beta gamma delta` in the editor, and `Words: 4` on fresh start (66.2 s). All three preview PNGs were inspected; kanban cards rendered narrow under the then-480 px default tool window width; default is now 640x720. Kimi new-tool system prompt sizes measured from `Kimi.newToolRules`: core facts alone 9483 bytes; simple counter 9828 B; modal job 12732 B; kanban JSON job 16682 B; shared expense tabs/JSON job 18172 B; HTTP POST form job 19269 B. Real passing jobs stay at 12.7–19.3 KB (~3.2k–4.8k tokens); multi-block stacking only inflates synthetic many-domain prompts. Kept current prompt structure because these sizes delivered first-try passes. Default Local generation sanity (`SCUZZ_OS_KIMI_PROOF=local`) also passed 3 of 3 (`counter`, `reading-list`, `slider-volume`) in 4m 52s with cached Inkling 2 Mini weights after all compiler and kit changes.
`SCUZZ_OS_KIMI_PROOF=evolve` (live Kimi in an isolated workspace) passed in 89 s: v1 JSON notes stored `OldNote1` in private `Store` key `notes.items`; revision added a `Tag` field and row tag label with `Json.getStr(j, "tag", "general")` default. The revised candidate loaded `OldNote1` as `general` and saved `NewNote2` with `work` from the candidate Store. `accept` copied candidate Store into the accepted tool and both notes survived a fresh Headless run. `Undo revision` restored the exact v1 source file and v1 Store state, and v1 Headless still loaded `OldNote1`. Cleaned the temporary workspace afterwards.
`examples/io` has hermetic shared Store drivers (`sharedVsPrivateWrite`, `sharedClearKey`, `sharedListKeys`, `sharedAppendItems` in `io.scuzz_scenario`), claims (`sharedStoreIsolatedFromPrivate`, `sharedStoreClearKey`, `sharedStoreListKeys`, `sharedStoreAppendItems` in `fs.scuzz_verify`), and clean plus fault corpus files for each. All shared drives fire (`claim drives: 11/11`) and 22 required claims pass. `sharedStoreIsolatedFromPrivate` asserts separate shared and private readback values rather than exact whole-file JSON so other shared keys can coexist. Pure JSON field-preserving helpers (`Json.set`, `Json.merge`, `Json.pairs`) also matched exact parsed JSON on `scuzz run` and `scuzz eval` (`{title: milk, size: 5, tag: drink, done: 1}` from a partial update keeping `size` and `title`). `Store.listShared` is implemented in `store.c` through fake-FS-aware `Fs` loads and sorted by key bytes, registered in `Kits`, `Emit` (plus LLVM extern decl), `Eval`, and the external-input list. Verified exact evaluator and compiled parity (`--iterations 16`: 22 required, 10 search passed, 2 killed, 4 inert on both), `--iterations 0` corpus pass, and `--asan --iterations 0` pass with zero ASan reports. Native `scuzz run` and evaluator `scuzz eval` also matched exact sorted pair output with private keys excluded. C `test_io` checks fake-FS sorted pairs, non-string JSON value text (`"[1,2]"` and `"2"`), and missing-file empty list. Live Kimi (`STORE_LIST_KIMI_BROWSER_OK`) generated a generic `Shared store browser` using `Store.listShared` without hardcoded keys, first try in 19.6 s with zero gate archives: startup showed `2 shared keys` with sorted `alpha = first` and `zeta = last`, and after an external third key plus `Refresh` showed `3 shared keys` with sorted `alpha`, `beta`, `zeta` lines.
Added binder/IO hints (`<-` on non-IO suggests `name = expr`; `IO[...]` value into non-IO arg suggests `name <- expr`) without forbidding legal first-class IO values bound with `=`. Updated `tyck` `wantResDraw` exact JSON expectation and added `rejects` assertions; `ci.sh tyck` passes (`tyck-ok`). Also added shared-reader Refresh button guidance to Kimi `sharedJsonBlock`.
Nonzero fuzz campaign (`scuzz fuzz --iterations 120 examples/os` with `SCUZZ_FUZZ_ENGINE=compiled`, 22m 58s wall on macOS ARM64) searched and mutated: search found a REAL claim gap at search probe 43 (`toolCandidatePassesGate` failed on a single `tap iconleading:Create tool` with empty draft). Code behavior was right (kept stage, set diagnostic `Describe the tool before creating it.`); claim lacked the empty-draft branch. Added exact empty-draft branch (`Timeline.signalStrHas(..., "")` verified exact empty equality in `testrt.c`, asserting `stage` unchanged and diagnostic a11y text) and promoted repro as corpus `examples/os/corpus/tools-empty-draft.toml`. Witness `--replay` passed (`fuzz replay ok`) and `--iterations 0` corpus run passed 87 required claims and 86 corpus entries. That campaign's mutation segment killed 10 mutants with 0 survivors, 34 inert, and 1 incomplete probe (`mutation probes are incomplete` exit 1; probe limits and mutation policy were not weakened).
Per-window titles: `sz_ui_default_title` reads `SCUZZ_UI_TITLE` env when `Ui.setTitle` has not set `g_pending_title`. Covered by C `test_default_title_env_and_pending_order` under `make -C crates/runtime test` (all pass) and `openExecCmd`/`childEnv` oracles. Live Headless OS launch of saved tool `Budget Planner Pro` spawned a `./build/tool` process whose `ps eww` environment contained exact `SCUZZ_UI_TITLE=Budget Planner Pro` (`TOOL_WINDOW_TITLE_ENV_OK`); `Close` stopped it. OS fuzz passes 86 required claims.
Flagship three-tool shared workspace ecosystem proof (live Headless OS UI on Kimi with isolated workspace and `SCUZZ_OS_SHARED_STORE`, 147.6 s total): Tool A `Notes tool` created and accepted via UI wrote two notes into shared `desk.notes`; Tool B `Task list` created and accepted via UI wrote two tasks into shared `desk.tasks` (`done` Int) and toggled `Write report` to `done:1`. Tool C dashboard was generated from the UI draft with NO key or schema names in its request and produced source containing BOTH `desk.notes` and `desk.tasks`, rendering exact Headless labels `Notes total: 2` and `Open tasks: 1` on a fresh process. After OS session restart restored all 3 tools, Apps launcher opened all three simultaneously (3 distinct `./build/tool` processes `[67077, 67159, 67230]` running with `stage` 4), and `Close` stopped them cleanly (`THREE_TOOL_WORKSPACE_OK`). Temporary workspace deleted.
Live multi-window proof on Headless OS with two seeded saved tools (32 s): opened `App One` from Apps launcher (`stage` 4, pid alive), opened `App Two` from Apps launcher while first was still open -> both `./build/tool` processes ran simultaneously (`pids=[63949, 64036]`, `selectedId` `app-two`), and `Close` stopped and reaped all tool pids with zero remaining tool processes and `stage` back to 3 (`MULTI_WINDOW_OPEN_CLOSE_LIVE_OK`). OS fuzz stays at 84 required claims and 19/19 triggers.
Enum generation blocker fixed in `Repair.elaborate` `fixColon`: it rewrote `:` after enum names to `=` because `case` after the newline satisfied `isLower`, producing invalid `enum Priority =case Low` in `Repair.finish`/`sourceOk` for EVERY candidate with an enum. Generalized guard: never convert `:` followed by newline whitespace (covers `enum`, `trait`, and `impl ... for Type:` headers — trait and generic trait blocks also failed Repair before this guard) plus `case` after `:`. Differential sweep (`Check.check` baseline vs `Repair.report`) passed for generic records, private records, aliases, match alternatives `|`, annotated lambdas, tuple lambdas, IO `for`, Option match, multiline strings, guard binds, unit/generic enums, and trait/generic-trait + impl pairs; `repairPreservesHeaderColons` oracle added to OS verify. After fix, `Repair.finish` leaves formatted unit enum source unchanged and `Repair.report` returns `[]` for unit and payload enums; `repair` check and fuzz pass and OS fuzz reaches 85 required claims. Live `enum-tool` on Kimi then passed first try in 48.7 s (`Priority task list`): source used `enum Priority`, `record Task(prio: Priority)`, `decodeBox` with `Json.decode` and `Result.Err` fallback; Headless `Add high` saved `UrgentTask8` with `High`, survived fresh reload, and replacing persisted `"High"` with `"BogusEnum"` in `.scuzz/store.json` still exited 0 with non-empty labels.
Local shared Store parity (`SCUZZ_OS_KIMI_PROOF=local-shared` with isolated `SCUZZ_OS_SHARED_STORE` seeded `{"counter.total":"5"}`) passed on the pinned Inkling 2 Mini model in about 116 s (`local-shared proof ok`): Local candidate loaded `5` from `Store.getShared` on startup Headless labels and tapping `Add one` persisted `"6"` into the shared Store JSON file. Tool default window size changed from `480x640` to `640x720` (Desktop Open and manifest headless_size) with aspect-matched `272x306` preview slot.
Assistant bubble `Build tool` button was verified on a live Headless OS session with real Kimi inference (49 s total): a 138-character proposal bubble showed both `Use for tool` and `Build tool`; clicking `Build tool` moved `stage` to 1 with no added chat turn, gated candidate `Notes list` to `stage` 2, and `Accept` produced `savedCount` 1 with catalog entry and no API key in `debug.json` (`BUBBLE_BUILD_TOOL_LIVE_OK`). Temporary workspace was removed afterwards.
Checker guardrail added: `scuzz check` previously accepted duplicate top-level `def` or `private def` names in one module and `Emit` then emitted colliding LLVM function symbols (`invalid redefinition` at clang link). `checkProgNoDupFun` now rejects duplicate `(mod, name)` in `p.defs` with file, line, and column (`duplicate top-level function ...`). Cross-module same names and trait impl methods are unaffected. Covered by `tyck` `diagnosticHintTypes` and verified on a two-`twice` package (`Main.scuzz:4:13`) and `ci.sh tyck` (`tyck-ok`). Live `json-post` on Kimi passed first try in 17.1 s with zero repair archives: typing title `Quote " test` and tapping `Submit post` produced `Created id: 101` from real JSONPlaceholder POST and restored `Created id: 101` on fresh start without re-posting. Along with `evolve` v1/v2 and the three `capstone` apps, the last six Kimi tool generations passed first try with zero `kimi-*-error.txt` repair archives. Screenshot inspected.
The Apps launcher page (`page` 2, app bar `Apps` button) was verified on a live non-testMode Headless session seeded with two catalog tools: launcher showed both summaries, generator labels, and `2 saved apps`; `Select App Two` set selection to `app-two` and returned to `page` 0; `Open App One` built and spawned the tool Desktop window and returned to workspace `stage` 4 with clean finalizer shutdown (`LIVE_APPS_LAUNCHER_OK`). Screenshot review caught action buttons overflowing the right screen edge in a horizontal card row; switched cards to a vertical stack with wrapping buttons and re-inspected a clean full-width screenshot.
Live two-tool OS UI shared Store proof (`python3 scripts/os_shared_tools_session.py`, requires Kimi key): Tool A `Notes list` created and accepted via OS UI wrote `FromSeed` and `WrittenByA` under `notes.items` on Headless. Tool B created via UI draft with no key or format names found `notes.items` and the newline format from the OS shared-data digest, rendered `Shared count: 2` with both notes on Headless, survived live UI saved-tool selection round-trips and `Refresh data` on the Shared workspace data card, and restored with Tool A in session 2. Total 91 s on macOS ARM64. Prompt facts now also forbid encoding numbers as JSON strings and require honest image restart labels when image bytes are not persisted.
Tool generation keeps single-file sources under 110 non-blank lines for new Kimi tools and 120 for Kimi revisions; Local stays compact below about 45 lines. Tabbed and shared-Store tools are inside the contract. Tools with background schedules and large multi-module projects remain outside it.
`Undo revision` keeps one LIFO stack of at most five snapshots in `.scuzz/os/undo.json`, newest first. Only the stack top is undoable, so a newer revision on another tool blocks Undo on an older selection until that top entry is undone. Stack deeper than five is dropped. A live Kimi two-revision proof passed with a session restart mid-stack: startup restored a two-entry `undo.json` with Undo available, first Undo restored V2 with one step left, second Undo restored V1 and deleted `undo.json`, and a third session restored V1 with Undo disabled. Undo claims also check `undoStack` lengths (1->0 for one step and 2->1->0 for two steps). `Delete tool` prunes that tool's snapshots from `undoStack` and `undo.json` and removes `undo.json` when empty: verified live on a seeded two-snapshot fixture without model calls (`LIVE_DELETE_UNDO_PRUNE_OK`, `undoStack` length 2 to 0, `undoAvailable` 1 to 0, `undo.json` removed).
`scripts/os_kimi_session.py --two-tools-check` also passed live on Kimi in 93.4 s. It created Water tracker and Km to miles converter in one session, named-revised A while B was selected (selection switched to A before generation), and verified A files changed while B files stayed unchanged. Selecting B then hid Undo while A's snapshot was on stack top, and selecting A re-enabled it. Undo restored A source and left B unchanged, and session 2 restored both tools. `--provider local --two-tools-check` also passed the same two-tool named-revision and cross-tool LIFO Undo lifecycle on Local in 412.5 s (Glass counter A, Km to miles converter B, named revision of A selected from draft while B was selected, A-only revision accept and Undo, B unchanged, both tools restored in session 2).
Single-line `Repair.repairLine` still cannot restructure multi-line blocks.
Sustained human usefulness across many sessions is unproven. Live checks ran on one macOS ARM64 host.
The OS application runs on a host. It is not a machine bootloader.

**Priority.** Hold host-command detection.
Keep the chat window usable.
Start peer networking after the host-command path works.
Later device sync can reuse local Wi-Fi pairing, a bearer token, an idempotent outbox, and a native mobile client.
Do not restore a project IDE for that path.

### 2. Evaluator parity and type-checker cost

**Unproven.** Evaluator timelines remain equal to compiled timelines on new programs.

**Finite parity.** CI compares exact timelines and claims for generated type-checker and code-generation drives.
These finite checks do not prove all programs equal.
The `tyck-replay`, `codegen-replay`, and `web-motion` slices run corpus replay with `SCUZZ_FUZZ_ENGINE=compiled`.
The `ui` slice runs its counter, studio, and OS corpus replays with `SCUZZ_FUZZ_ENGINE=compiled`.
These runs also write the evaluator source directory for the parity checks.
An empty-script evaluator probe has a 1250 s deadline.
A drive probe has a 20 s deadline.
The Linux memory limit applies.

**Constructor and View parity.** A constructor proof checks both declaration orders, defaults, named arguments, records, and match fields.
A Headless proof checks a View-valued list signal.
The Docs corpus has 18 passing entries.
A negative color passed through View.border can still differ.
The native dump records the unsigned color.

**Compiler scope proof.** Generated compiler proofs check repeated names in separate match arms, nested expressions, closure captures, aliases, and heap results.
A compiled regression checks nested `match` field offsets on a cross-module record when an earlier record also has `summary` and `source` fields.
Bare zero-argument function names fail check instead of typing as return values while emitting closures.
String interpolation never applies the `_u` SSA-name unbox heuristic to a `String` expression. This fixes record `.copy` inside loops corrupting interpolated string values. `MatchLib.copyInLoopOk` is a native regression and passes in `tyck-ok`.
Immediately applied lambdas (`for` `=` desugaring) pass concrete `Check` lambda pins to untyped lambda arguments. Untyped lambda parameters with a field access also infer their record type from a unique field owner in scope. This fixes untyped lambda values called on `.copy` results emitting empty field values in native code while evaluator values were correct. `MatchLib.untypedLambdaCopyFieldOk` is a native regression and passes in `tyck-ok`.
Kit method syntax now lowers to the prefix kit call in native `Emit` when the receiver type is known, no user method overrides it, and the call is not `IO.map`. `Eval.tyHeadOf` also maps handle values (`Ref`, `Deferred`, `Queue`, `Fiber`, `Stream`, `Bytes`, `Image`) to their kit namespaces so evaluator method calls find the same kits. `MatchLib.kitMethodNativeOk` passes in `tyck-ok`, and 3-way `check`/`eval`/`run` parity held on List, Str, Map, Set, Ref, Deferred, Queue, IO map, and match-arm method programs.
Thirteen behavior seeds compare evaluator output, native output, and compiled corpus replay with an independent host model.
These finite checks do not prove all binding scopes correct.

**Known cost.** One idle type-checker probe on the evaluator takes 1041 s on Linux 6.12 and exceeds 1250 s on CI runners.
The empty-script evaluator deadline is 1250 s.
The client waits 1250 s for an evaluator probe response.
A client timeout stops the evaluator child and returns code 124.
Startup has a separate 30 s wait.
A drive or UI script probe keeps a 20 s deadline.
A compiled shell probe keeps a 20 s deadline.
The code-generation idle timeline differs from the compiled timeline.
Search campaigns keep the evaluator engine by default.
Corpus replay slices select the compiled engine.

**Proof.** Replay selected UI and IO witnesses compiled.
Keep the existing campaign parity checks.
Optimize demonstrated costs without reducing evidence.
Semantic timeline alignment stays later.

### 3. Mobile on real devices

**Unproven.** JNI/ObjC embedding, touch, soft-keyboard text input, and platform HTTP on hardware.
Hardware runs need provisioning.
Simulator and emulator proofs do not close this gap.

**Proof.** Run Counter on one device with `scuzz package` and the platform toolchain.

The local iOS loop targets arm64 simulators on iOS 16 or later.
Physical-device signing and release distribution remain open.
iOS and Android support Net HTTP clients with platform certificate trust and permit local-network HTTP.
Physical-device HTTP checks remain open.
Net HTTP servers remain host-only.

## Known gaps

### UI framework capability

Real device checks for responsive layouts remain open.
Real device checks for virtual lists remain open.
Real mobile device bitmap checks remain open.
Image color profiles, orientation metadata, and animated formats remain open.
Browser accessibility and real screen-reader checks remain incomplete.
Raw touchscreen conversion and real screen-reader checks remain open.
macOS, iOS, and real screen-reader checks remain open.
Physical-device and real screen-reader checks for sliders, progress indicators, split panes, segmented choices, select controls, expansion controls, tooltips, composite controls, and inline actions remain open.
Color emoji, author-supplied fonts, and locale-specific CJK forms remain open.
Other contextual scripts and mark placement across font changes remain open.
Monospace fallback faces remain open.
Smaller CJK font delivery remains open.
Real-device styled text checks remain open.
Real-device rotation checks remain open.
Real operating-system preference changes remain unverified on Apple platforms.
Real-device motion checks remain open.
Operating-system theme selection and real-device theme checks remain open.
The layered UI language in [`philosophy.md`](philosophy.md#ui-design-language) paints widgets on the shared path.
The OS and Studio use that chrome.

Use the UI work order in `vision.md`.
Prove each capability with an application, shared input, and exact native and evaluator replay.
Keep these gaps open until the corresponding runtime behavior and platform checks pass.

### Device sync

Peer networking stays later.
A later OS slice can reuse local Wi-Fi pairing, a bearer token, an idempotent FIFO outbox, and a native mobile client.
Physical phone Wi-Fi checks stay open until that slice ships.

### Verification scope and application correctness

- **Input boundaries.** The `Json.decode` rules live in [`philosophy.md`](philosophy.md#kernel-dialect) and `scuzz docs language`.
These cases stay open.
`Option` of another list stays open.
A map of a map stays open.
Integer keys stay open.
A record field whose type is a set stays open.
Other sets stay open.
A direct field of a recursive record stays open.
A direct field of a recursive enum stays open.
Generic records stay open.
A case with more than one field stays open.
An enum that mixes a unit case and a case with a field stays open.
A generic enum stays open.
`Option` of `Json` stays open.
Nested `Option` stays open.
A list or `Option` of an enum stays open when a case has a field or the enum has a type parameter.
An `Option`, a map, a set, or a list of a different type as that one field stays open.
A list of `Option` of a unit enum, `Json`, a list, or a nested `Option` stays open.
A nested list of `Option` stays open.
A record field whose type is a map stays open.
Verification assumptions do not validate live input.
The checker rejects an erased check that is the only guard of external input in live code.
An indirect flow across separate functions or mutable state can bypass a local guard.
An `if` or `match` that selects the input source can bypass a local guard.
A Bool field stays open.
A public record stays open.
- **Failure handling.** A bound resource must use a contained Result.
A call that produces a Result and drops that Result is a discard.
A function call does not prove that the receiver handles the error.
Keep expected errors explicit through input and effect boundaries.
- **Behavior rules.** Make rules about state, effects, cancellation, duplicate requests, and recovery easy to express and diagnose.
Cover interrupted writes and recovery.
Keep concurrent race windows explicit.
- **Mutation attribution.** Equivalent mutants that change observable intermediates without violating user intent still need human or claim review.
- **Reference models.** Deferred. A model is optional. It is not the default verification path.

### Browser

Full web accessibility stays open.
The page uses one browser thread.
Worker threads stay out.
A second UI runtime stays out.
A browser cannot send a datagram.

### Supporting compiler work

- **Compile time.** `scuzz check examples/compiler` takes 4.63 s in one sample.
`scuzz build --full examples/tyck` takes about 16 s in one sample.
Refresh these measurements after compile-time changes.
Reduce demonstrated checker or LLVM emission costs only when they block the OS or a required proof.
- **Standard kits.** OS threads remain missing. Add kit work only when it blocks an ordinary program or the OS.

### Local model evidence

Inkling 2 Mini is the pinned local model.
Execution of this catalog on macOS ARM64 Metal and on Linux Vulkan remains unverified.
These finite cases do not prove sustained useful generation.
GPU detection and CPU fallback need further host proof.
Peak memory remains unknown.
Larger source scopes can exceed the fixed context.
Controlled replies do not prove usefulness.

**Proof.** Run the pinned backend on each supported host.
Measure peak memory and useful output for the fixed catalog.
Use real weights and the OS chat and tool path.
Report unavailable hosts separately.
Do not expand the catalog or claim quality from model size.

**Measurement.** Peak memory for the current catalog remains unverified.
The pinned revision, quant files, and artifact digests live in `examples/generation`.
The process budgets are 12 GiB, 18 GiB, 24 GiB, and 32 GiB.
Linux enforces the selected budget as a virtual memory limit.
One OS session does not establish sustained usefulness.

## Cuts and later work

Do not add user FFI, `extern`, plugins, library publishing, git or registry dependencies, or `scuzz add`.
Do not start a provider framework, remote generator service, telemetry, or model training.
Limits and exclusions for the current arc live in `vision.md`.

Generated setup inputs.
Multiple named scenarios and campaign selection.
Session event journal and live time ops.
Stable scroll keys.
Windows desktop.
OS IME candidate windows.
macOS release packaging in default CI.
Developer ID signing and notarization.
Full web accessibility.
Real phone and screen-reader checks.
Multiple UI factories in host hot reload.
General model browsing.
Metal and Vulkan performance measurements.
Gated-model login.
Model conversion.
Automatic oracle mining.
Semantic timeline alignment.
Divergence attribution to source defs.
Pixel previews.
Emit scalar fallbacks.
Device sync.
Host-command detection.

Nonzero compiled fuzz on `examples/io` across seeds 42 (`--iterations 64`), 7 and 99 (`--iterations 256`) ran 360 search probes with 0 failures and 216 mutation sites (24, 96, 96): 77 mutants killed, 0 survived, 139 inert, 0 invalid, 0 reused, 0 incomplete. All 22 required claims passed and all 11 claim drives fired in each run; source corpus files were unchanged (0 promoted).

`Store.appendShared` checks: native `scuzz run` and evaluator `scuzz eval` produced exact `["first",{"n":2},"plain"]` (plain non-JSON input appended as string); 8 concurrent compiled processes each appending 25 JSON objects produced exactly 200 items with 200 unique ids; C `test_io` and fake-FS `sharedAppendItems` pass; live Kimi (`APPEND_PROMPT_KIMI_OK`) chose `Store.appendShared` without the kit name in the prompt, passed gate first try in 51.7 s with zero gate archives, kept pre-seeded `seed-idea`, and appended `Idea...` (`votes: 0`). Runtime C suites also passed all four ASan binaries (`test_io` clean on default recipe; `test_ui` passed with `detect_odr_violation=0` for the reload-dylib duplicate global, documented in `developer-environment.md`) and all four UBSan binaries (`make -C crates/runtime test-ubsan`). After adding `Store.appendShared` to `localSharedRule`, Local `SCUZZ_OS_KIMI_PROOF=local-shared` passed again (`local-shared proof ok` with seed `{"counter.total":"5"}`).
