# Scuzz philosophy

Scuzz is a programming language and an OS application.
This file defines product intent, fixed design decisions, and language direction.
Edit it when a decision changes.

Open work and order: [`vision.md`](vision.md).
Supported features and exclusions: [`compatibility.md`](compatibility.md).
Host setup: [`developer-environment.md`](developer-environment.md).
Future performance work: [`optimization.md`](optimization.md).
App instructions, manifests, and kits: run `scuzz docs start`, `scuzz docs manifest`, and `scuzz docs kits`.

## Thesis

Agents write the language.
A human uses the OS application.
The OS generates tools and experiences in Scuzz when that user needs them.
The user and the OS create each tool together.
The user directs the job, tries the result, and accepts or refuses the behavior.
The OS writes and checks the Scuzz.
The first OS interface is a chat window.
The interface can change.
A local model is the default generator.
Install the OS on a machine that can run that model.
Peer-to-peer networking comes later.
The main network use is sync across one user's devices.
Encrypt that data before it leaves a device.
Users can also chat with other users, share Scuzz programs, and share selected data.
See [OS](#os).

The language stays small and functional.
Keep syntax concise.
Use `for` as the primary binder.
Effects use built-in `IO`.
The language and standard kits cover common needs.
Ship one compiler, one formatter, one linter, and one verification strategy.
The compiler can compile itself.
Headless mode, hot reload, and debugging tools support agents.

Compile programs through LLVM to native binaries.
GUI programs can also target WebAssembly.
Scuzz Docs is the first browser application.
One evaluator supports verification, `scuzz eval`, and the browser playground.
Deployment uses compiled programs.

Use one UI design language and Skia through the `Ui` effect.
Headless, Desktop, and Mobile are peer runtimes.
The product compiler lives in `examples/compiler`.
The product CLI lives in `examples/cli`.
The parser lives in `examples/syntax`.
The technical manual lives in `examples/manual`.
The pinned local catalog lives in `examples/generation`.
Showcase applications live in `examples/hello`, `examples/counter`, `examples/studio`, `examples/docs`, and `examples/os`.
CI proof packages also live under `examples/`.
The C runtime lives in `crates/runtime`.
Paint lives in `crates/ffi-skia`.
Embedders live in `crates/embedder-desktop`, `crates/embedder-mobile`, and `crates/embedder-web`.

The OS chat window is `examples/os`.
The interface has three pages: chat and tools workspace (`page` 0), Settings (`page` 1), and the Apps launcher (`page` 2).
The app bar `Apps` button opens the launcher.
The Apps launcher lists saved tools with generator label, one `Select <summary>` button per tool, and window controls per tool directory: `Open <summary>` when that directory is closed, and `Window running` text plus `Close <summary>` when it is open, plus a `No saved apps yet` empty state when the catalog is empty. A `Filter apps by name` text field (`appFilter` signal) hides non-matching cards with `View.showWhen` by trimmed case-insensitive summary substring match (`appQueryMatch`) while the header count stays total saved count.
Live `Open <summary>` selects the tool, launches it on Desktop, and returns to the workspace where `Close` stops it.
`Select <summary>` selects the tool and returns to the workspace.
Simulation uses the pure fake launch path and never spawns processes.
`twoToolsStaySaved` keeps its catalog assertions for all pages and checks Tools pane row buttons on `page` 0.
That session keeps messages.
Chat and tools share one workspace.
The pinned local model is the default provider.
The session does not download model weights by itself.
The user creates a single-file UI tool from the chat field with the selected provider.
Scuzz repairs and checks the generated source.
A finite Headless run must paint the candidate before Open becomes available.
The user can open, accept, reject, or revise the candidate.
The user can show or hide the candidate or selected tool source in the Tools pane.
Hidden source clears the preview text from session signals.
Signal JSON dumps escape embedded NUL bytes as `\u0000` and replace invalid UTF-8 bytes with `\ufffd`.
`$mirror` signals stay out of session dumps; the candidate preview image bytes live in a `$mirror` signal.
A revision starts from the selected accepted source.
A failed revision preserves the saved tools.
A live session restores every accepted tool and its Store data.
See [OS](#os) and `vision.md` for remaining gates.

## Defaults

| Topic | Choice |
| --- | --- |
| Verification | One strategy: mutation, fuzzing, properties, simulation, and determinism. Use `scuzz fuzz --iterations` |
| Claims and drivers | Claims use `Timeline => Verdict` in `*.scuzz_verify`. Drivers have no oracle. Put `.require` in live bodies |
| UI verification | Headless is required. `--differential` compares live dumps across Skia renderers |
| Source checks | `scuzz check` checks formatting and types. `scuzz fmt` formats live sources, scenarios, and claims |
| Code generation | LLVM IR. Emit reads checked types |
| Renderer | Thin Skia C interface. Impeller remains deferred |
| Effects | Built-in language and runtime operations. All external IO and nondeterminism use `IO`. No application-level `IO.delay`. Simulation is hermetic |
| Modules | A `scuzz.toml` package is a crate. A `Foo.scuzz` file is a module |
| Toolchain | One `scuzz` CLI, compiler, evaluator, formatter, and checker. `VERSION` defines the product version. Bootstrap uses the newest GitHub `v*` release |
| UI model | Pure `View` construction and effectful `Ui` sessions |
| Watch | `scuzz watch` rebuilds. IO-only `run --watch` restarts. UI `run --watch` reloads Views |

## Decisions

### Product name

Brand in prose: **Scuzz**.
Scuzz names the language and the OS application.
CLI `scuzz`.
Compiler package `examples/compiler`.
Manifest `scuzz.toml`.
Sources `*.scuzz`, plus `*.scuzz_scenario` and `*.scuzz_verify`.
C ABI `sz_` / `Sz*` / `SZ_*`.
Do not add a second product name.

### OS

The OS is the application a human uses.
It runs on the current host.
It generates tools and experiences in the Scuzz language.
Do not add a second language for those tools.

The user and the OS create a tool in one session.
The user supplies the job, tries the tool, and accepts or refuses the behavior.
The OS writes the Scuzz and checks it.
The next step uses the user's latest decision.
The user does not edit the language dialect.

The first interface is a chat window.
The interface can change.
Do not treat the chat window as the only interface.
The chat window is `examples/os`.
Chat and tools share one workspace.
Headless and Desktop run the same session.
The macOS window can enter full screen.
The session keeps each message.
The session saves the last 30 valid chat turns in workspace Store key `os.turns` on send and on reply.
Each saved turn text holds at most 3000 characters.
Only `you`, `scuzz`, and `error` roles with non-empty text are restored.
Live startup restores saved turns and sets the count signal to the number of restored `you` turns.
Simulation does not read or write `os.turns`.
Assistant `scuzz` chat bubbles show a `Use for tool` button.
A failed chat reply appends an `error` turn with the failure text, clears `status`, saves turns, and renders without `Use for tool`. `history` excludes `error` turns so failures do not enter model chat history or tool context digests.
Local chat strips text through the last `</think>` tag and cuts off any trailing unclosed `<think>` block before accepting the reply, and writes the raw chat response to `build/os/generation/local-chat-reply.json`.
`Use for tool` copies the trimmed reply text capped at 2000 characters into the shared `draft` field.
`Use for tool` does not send a chat message or start tool generation by itself.
Assistant `scuzz` bubbles also show a `Build tool` primary button.
`Build tool` copies the reply text into the shared draft with the same 2000-character trim cap and immediately starts tool creation from that draft without sending a chat message. While tool generation is already running (`stage` 1), `Build tool` leaves the draft unchanged and shows the status `Tool generation is already running. Try again when it finishes.`
`Tool.createFromDraft` selects the live `create` path or the pure `createFake` path by `testMode`.
New chat clears `turns` and `count` and writes an empty turn list to `os.turns` in live sessions.
New chat does not change saved tools or tool Store data.
A tool failure diagnostic from JSON checker output shows the first line number and message.
A failed tool generation restores its request text into the shared draft field so the user can edit and retry without retyping. On Cancel the draft stays cleared.
Enter in the message field sends that message.
The same field supplies a tool request.
Create tool and Revise tool use that request.
The pinned local model is the default provider.
The Settings screen also selects Kimi.
Chat and tool generation both use the selected provider.
Kimi uses the Anthropic Messages endpoint `https://api.kimi.ai/coding/v1/messages` and the `kimi-for-coding` model.
The user can enter the Kimi API key in Settings.
The Settings key takes precedence over `KIMI_API_KEY`.
When Settings is empty, Kimi reads `KIMI_API_KEY` from the process environment.
Scuzz does not save either value or include it in UI dumps.
Scuzz saves the selected chat provider in workspace Store key `os.provider` when the user leaves Settings.
Local is the default when Store has no provider value.
The session does not download model weights by itself.
When the weights are cached, the session installs the pinned inference program if it is missing.
Local tool generation writes one `src/Main.scuzz` file through the shared local inference owner.
Kimi tool generation writes that file through the Kimi Messages endpoint when Kimi is selected.
Each candidate and each accepted tool lives under `.scuzz/os/tools/<id>/`.
The catalog of accepted tools lives in `.scuzz/os/tools.json`.
Each catalog entry records its generator label in `gen` (`Local` or `Kimi`).
A missing or empty `gen` value loads as `Local`.
The Tools pane shows `Generated by <label>` for the selected saved tool.
A live session restores every accepted tool from that catalog.
Accept adds a new tool or replaces the selected tool.
When a Revise tool request contains exactly one saved tool summary, the session selects that saved tool before reading revision base and Store.
Zero or multiple summary matches keep the current selection.
Revision copies the selected tool Store file into the candidate before the Headless gate.
Accept copies the candidate Store file into the selected tool.
When the candidate has no Store file, accept removes Store data from the selected tool.
A live tool run uses the tool directory as the working directory.
The starter habit tracker loads and saves habits through Store.
The current request and raw model reply live under `build/os/generation/`.
Scuzz resolves the CLI through `SCUZZ`, then `SCUZZ_HOME/bin/scuzz`, then `scuzz` on PATH.
It formats the candidate with `scuzz fmt`, stores the formatted source as the candidate source, then checks it and runs it on Headless before enabling Open.
It also builds a finite Headless interaction script from the initial structural dump. The script taps up to the first two tap targets that are not tab headers (or the first two taps when only tab headers exist) and selects and types into the first field when one exists.
Every gate Headless run uses a candidate-local copy `build/gate-shared-store.json` seeded from the workspace shared Store and passed through `SCUZZ_OS_SHARED_STORE`. Gate startup and smoke writes never write or restore over the live shared Store file. After smoke the gate restores the gate copy from its seeded bytes before the final `reloaded` run, so preview `snapshot.png` renders clean pre-smoke startup state rather than smoke-added items.
It restores candidate private Store data after the smoke script and reloads the candidate on Headless.
A passing candidate shows its Headless `build/snapshot.png` image in the Tools pane before Open and Accept.
Accept, selection of a saved tool, Reject, and Cancel clear that preview image.
Open and live tool runs receive `SCUZZ_OS_SHARED_STORE` with the absolute workspace path to `.scuzz/os/shared-store.json`.
`Store.getShared`, `Store.setShared`, and `Store.deleteShared` read and write string keys in that shared file across every tool in the workspace. `Store.listShared()` takes no arguments and returns `IO[List[(String, String)]]` of all shared keys sorted by key (string values unwrapped, non-string JSON values as JSON text, empty list when the file is absent); it reads one snapshot without taking the write lock. `Store.appendShared(key, itemJson)` returns `IO[Unit]` and appends one item to a shared JSON array string value inside one cross-process lock hold (read, append, atomic replace), so two open windows appending to the same list do not lose each other's items. `Store.replaceShared(jsonText)` validates that `jsonText` parses to a JSON object (otherwise fails without touching the file) and replaces the whole shared object with that JSON value under one cross-process lock hold, preserving non-string JSON values. `itemJson` is JSON text (parsed as a JSON value; invalid JSON text is appended as a plain string); a missing or non-array key starts `[item]`. Simulation uses fake FS without locks. Kimi `sharedJsonBlock` teaches `Store.appendShared` for multi-writer shared lists so tools do not append to a stale in-memory list and overwrite the whole list.
Plain `Store.get`, `Store.set`, and `Store.delete` stay private to one tool.
Shared Store uses the fake filesystem in simulation and ignores the environment override there.
On live runs `Store.setShared` and `Store.deleteShared` serialize each read-modify-write transaction and `Store.replaceShared` writes its replacement object inside the same lock with a POSIX write lock on a `<shared-file>.lock` sidecar and a process-local busy flag.
The lock uses non-blocking `fcntl` tries with timer sleeps and a bounded retry budget, and `IO.ensure` releases the lock on success, failure, or cancellation.
The sidecar lock file is never unlinked so concurrent processes always lock the same inode.
The Tools pane shows a Shared workspace data card with up to 20 shared keys and value previews plus a footer naming how many more shared keys exist (`... and N more shared keys (Export shared data writes all)`) when over 20.
Live startup and `Close` load that card, and `Refresh data` reloads it on tap.
`Export shared data` copies the shared Store file to `build/os/shared-store-export.json` relative to the OS working directory and reports the canonical export path in the diagnostic.
`Export shared data` handles write errors through `IO.attempt` and reports `Shared data export failed` on failure.
In simulation `Export shared data` sets a simulation message without file writes.
`Import shared data` reads `build/os/shared-store-export.json` relative to the OS working directory and merges up to 200 non-empty keys into shared Store through `Store.setShared` (under the cross-process lock), preserving keys that are not in the export.
After a successful import the card reloads and the diagnostic reports the imported key count and canonical path; a missing export file or failed merge reports an explicit message without touching other keys.
In simulation `Import shared data` sets a simulation message without file writes.
A `Tool private data` card (`View.showWhen` on `hasAccSrc` from `acceptedSource`) shows up to 20 private Store lines (`key: value` via `parseSharedLines`) of the selected saved tool from `<dir>/.scuzz/store.json`. Live runs load it after startup restore, on live tool selection (`selectSavedLive` after `rememberSaved` sets `acceptedDir`), and on `Close`. Missing files yield empty lines, and simulation sets an empty list without file reads.
`Shared key name` and `Shared value text` fields bind `sharedEditKey` and `sharedEditValue`. `Save shared key` trims the key, refuses a blank key without writing, and writes the value string through `Store.setShared` then reloads card lines; `Load shared key` fills the value field from `readSharedRaw` without writing. Both sit before the shared `draft` field on page 0, so page-0 `draft` is field dump index 2 while Settings keeps field index 0 on its own page.
`Save shared key`, `Import shared data`, and `Confirm shared reset` in live runs first write an automatic backup to `.scuzz/os/shared-store-backup.json` through `saveSharedBackupNow` when the current shared JSON object is non-empty (`sharedBackupWorthSaving`). The backup stores exact raw JSON text so numbers, booleans, arrays, and strings keep their types. Empty or missing shared objects never overwrite an existing backup.
`Restore shared backup` opens a second confirmation modal (`sharedRestoreConfirm` signal) mounted beside `sharedResetModal` at the root `View.stack` in `Main.session`. `Keep current shared data` closes it without writes. `Confirm shared restore` reads the backup file and calls `Store.replaceShared(raw)` so keys added after the backup are removed and JSON value types are preserved, reloads card lines, and sets `diagnostic` from `sharedRestoreDiag` (`Restored shared data from backup.`, `No shared backup file to restore.`, or `Shared restore failed.`). In simulation it closes the modal and reports `Restored shared data in simulation.` without file writes. Three temporal claims, oracle `sharedBackupAndRestoreHelpers`, and corpus files `shared-restore-confirm.toml` and `shared-restore-cancel.toml` cover open, cancel, and confirm.
`Reset shared data` opens a confirmation modal (`sharedConfirm` signal). The `View.overlay` mounts in a root `View.stack` around `View.appShell` in `Main.session` (not inside `Tool.pane`'s `View.split` child, where wrapping `View.scroll` in `View.stack` collapsed left-pane scroll height). The backdrop covers and centers the dialog on the full OS window, verified by Headless PNG inspection. `Keep shared data` closes the modal without any Store write. `Confirm shared reset` closes the modal and deletes each key returned by `Store.listShared()` at confirm time through `Store.deleteShared` (under the cross-process lock), reloads the card, and sets `diagnostic` to `Cleared N shared keys.` (or `Shared data reset failed`). Keys written after the snapshot are not in that list. Private tool and OS Store files are never touched. Simulation runs the same flow on fake FS; three temporal claims and two corpus schedules cover open, cancel, and confirm.
Kimi tool generation reads the shared Store file and appends up to 12 keys with capped value samples to the tool request (`sharedDigestFromJson`) so related tools can reuse existing key and field names without the user restating them. When more than 12 keys exist the digest header states `showing first 12 of N shared keys; call Store.listShared() for all` so the model knows the sample is partial. Kimi chat digest states `showing first 8 of N shared keys` when over 8 keys, and `localSharedDigest` states `showing first 6 of N shared keys` when over 6 keys.
Kimi chat receives a capped snapshot of current shared Store keys and values (`sharedChatDigest`) next to the saved tool digest so it can answer questions about workspace data. Kimi chat also receives a capped digest of saved tools' private Store entries (`privateToolsChatDigest`): up to 4 tools with non-empty private Store, up to 3 keys per tool with values capped at 80 characters and lines at 300 characters and total block at 1500 characters. Keys containing `token`, `secret`, `password`, `apikey`, or `api_key` (case-insensitive) are omitted, and simulation skips private Store file reads.
The smoke run must exit cleanly, leave non-empty labels, and keep the typed text in that field when the same field label remains present. A smoke state failure triggers the same repair path as a check failure.
Open runs an incremental desktop build and executes the tool binary directly with Desktop runtime environment and the tool directory as working directory.
Tool windows default their window title from `SCUZZ_UI_TITLE` when set (`sz_ui_default_title` prefers an explicit `Ui.setTitle` `g_pending_title`, then `SCUZZ_UI_TITLE`, then `"Scuzz Lang"`).
OS Desktop `Open` sets `SCUZZ_UI_TITLE` to the tool summary trimmed and capped at 80 characters (`toolWindowTitle`, fallback `"Scuzz tool"`), and `childEnv` unsets `SCUZZ_UI_TITLE` for Headless gate and child `scuzz run` processes.
Open tool windows are tracked in reactive `openWindows: Signal[List[(String, Int)]]` pairs of `(dir, pid)`. Live `openDir` refuses a duplicate window for a directory already in `openWindows` and sets `diagnostic` to `Already open: <title>` without spawning. Launcher `Open <summary>` and per-window `Close <summary>` keep the user on `page` 2, so several tool windows can be opened and closed individually from the launcher. Per-window `Close` and workspace Close-all send SIGTERM and close stdin through `closeOnePid`, then poll `Sys.alive` with `waitPidsStopped` (up to 40 tries of 50 ms) because SIGTERM shutdown is asynchronous: a pair is removed from `openWindows` only after the process is reaped. When the last open window closes, `stage` returns from 4 to `openStage`; if a process is still alive after polling it stays tracked and Close sets `Tool window is still closing; try Close again.`. Close-all stops every owned window and restores `openStage` only when none remain. Session exit cleanup uses the same `closeSession` path. `Select` on a running tool uses `selectSavedInWindow` so it updates selection and returns to `page` 0 without closing windows or leaving `stage` 4.
Delete tool on a selected saved tool opens a confirmation modal (`toolDeleteConfirm`, title `Delete saved tool`, mounted at root `View.stack` in `Main.session`). Keep saved tool closes it without changes. Confirm delete tool closes the modal and removes its catalog entry, its tool directory, and its Store data.
Deleting one saved tool preserves other saved tools and their Store data.
Reset data on a selected saved tool opens a confirmation modal (`toolResetConfirm`, title `Reset tool data`) before deleting anything. Confirm tool reset deletes only that tool directory's `.scuzz/store.json` file, closes the modal, clears `privateLines` so the Tool private data card updates immediately (showing `No private Store keys for selected tool.` when empty), and sets `diagnostic` to `Reset tool Store data. The tool itself is kept.` Keep tool data closes the modal without deleting.
Reset data keeps source, catalog entry, selection, and workspace Store unchanged.
Before an accepted revision overwrites tool files, Scuzz pushes an undo snapshot onto a stack of at most five snapshots in `.scuzz/os/undo.json` (`items` array, newest first).
Each snapshot holds the prior catalog summary, source, and generator plus the prior tool Store file text and presence flag.
Undo revision is offered when the session stack is non-empty and the top snapshot id matches the selected saved tool. Selecting a different saved tool disables Undo while its snapshot is not on top.
Undo revision restores the top snapshot's source, Store state, and catalog entry for the selected tool, pops that entry, and rewrites `.scuzz/os/undo.json` with the remaining stack (or deletes the file when the stack becomes empty).
Undo requires the snapshot id to pass `idOk`, match the selected tool, and belong to the saved catalog.
Delete tool also drops that tool's snapshots from `.scuzz/os/undo.json` and deletes `undo.json` when no snapshots remain.
Live startup loads `.scuzz/os/undo.json` into the session stack and drops snapshots whose id is not in the restored catalog. Undo works as one LIFO stack across tools: a later revision on another tool sits on top until undone.
Local chat and local tool generation share one local inference process.
The owned local inference process runs with a 6144-token context and caps server output at 1536 tokens. Local chat requests cap output at 1024 tokens. Local tool edit requests cap output at 1536 tokens. The server reasoning budget stays 256 tokens with a budget-exhaustion message that instructs the model to write the final answer (a 512 budget also made tool reasoning longer and tool calls slower). Local chat requests send `reasoning_effort` `"low"`, strip thinking tags from the reply, and retry one chat completion once if the cleaned reply text is empty. Local chat `reasoning_effort` `"none"` is avoided because the pinned backend does not treat `"none"` as a valid effort level and still thinks.

A local model is the default for every generation task.
Install the OS on a machine that can run a local model.
The current generator stays the pinned local catalog in [Local generation](#local-generation).
The OS can also detect an installed host command.
The first commands are `claude`, `codex`, `kimi`, `grok`, and `agy`.
A similar installed command can join that set.
Run a detected command headlessly only when that provider's terms of service permit the use.
Skip the command when the terms do not permit it.
Record the command name and the terms decision for the session.
A local model stays the default when a host command is also available.
Do not add a provider SDK or a Scuzz-operated remote model service for this path.
The direct Kimi provider handles chat and tool generation with the Settings or environment credential described above.
Kimi tool calls enable thinking with a 4096-token budget and auto tool choice.
Kimi tool candidates accept tool calls or text payloads, including fenced JSON, tag, invoke, fenced Scuzz code blocks inside prose, and raw Scuzz source replies.
An unparsed tool reply writes its error and raw body to `build/os/generation/last-payload-error.json` before failing the call.
Kimi and local tool system prompts state verified kit signatures for checkbox, switch, slider, segmented, select, editor, and local date `Clock` helpers, and exclude `Time`, `View.spacer`, and `View.label`. Prompts also state that `View.scroll` defaults to 64 px preferred height (`pref_h=64` in `view.c`): short lists should omit `View.scroll` and use plain `View.column` or `View.card(View.column(...))` with `View.each`, and tall scrolling lists should wrap `View.scroll` in `View.expanded(1, ...)`.
Both tool prompts also state exact List prefix rules (`List.at` panics on out-of-range indices so prefer `List.getOrElse` or an index guard on user or filtered lists, plus `List.setAt`, `List.fill(n, value)`, `List.len(xs)`, and no `List.repeat`, `xs(i)`, or `.len` property) and checkbox contracts: `View.checkbox` toggles its own `Signal[Int]` with no callback and never receives a derived `Signal.map` signal. Both prompts include a checked checkbox and Store reference that saves on a `Save` button and initializes its label from loaded Store values. Both prompts also include the checked multi-widget reference covering switch, slider, segmented, select, and editor kits.
Both prompts include a Float and Store label persistence rule and checked reference: a computed label that must survive restart is formatted by one pure helper called both after `Store.set` in the action handler and to initialize the label Signal from `Store.get` at startup. A saved computed label never starts from a fixed empty string while only the input is restored.
Tool prompts state `Random.nextInt(bound)` returns `IO[Int]` uniform from 0 to `bound - 1` with `bound >= 1`, and include a checked 1–6 dice reference that persists the last roll to Store.
Tool prompts state `Clock.monotonic()` returns `IO[Int]` milliseconds and include a checked manual Start/Stop stopwatch reference that guards `s <= 0` and `t < s`, saves elapsed milliseconds to Store, and uses no background timer loop.
Tool prompts state `Clock.parse(text)` returns `Option[Int]` (matched with `Option.Some` and `Option.None`, never `Result`) and needs a full ISO timestamp with zone, so a 10-character `YYYY-MM-DD` date is parsed by appending `"T00:00:00Z"`. `Clock.addDays(ms, days)` and `Clock.formatDate(ms)` are pure `Int` and `String` helpers and bind with `=`.
Both Local and Kimi tool prompts select domain reference blocks (`Kimi.domainBlocksFor`: random dice, manual stopwatch, date arithmetic, row-button checklist toggle with a done list and intersection count, literal 3-argument `Str.replace` with non-empty find guard, Float expense sum via `List.getOrElse` index recursion) by keywords in the lowercased request and source text, instead of appending every domain example to every prompt. Kimi `kitNotesFor` keeps core language, Store, parse, list, and widget signature facts plus `todayDateExample` and `floatStoreBlock` always, and selects `controlsExample` via `Kimi.controlsHintMatch` and `checkboxBlock` on `checkbox`. Local `localToolRules` uses the same `Kimi.domainBlocksFor` and `Kimi.controlsHintMatch` functions. The checklist block keeps `tasks` and `done` as two `Signal[List[String]]` values, enforces unique task names, toggles done membership by value, and computes the summary label from one pure `doneSummary` helper in handlers and startup.
Kimi chat proposals describe one or two sentences without code. Kimi proposals can use local controls with Store persistence, tabs, JSON record persistence, shared workspace Store keys, and public HTTP JSON GET reads on a button press, without automatic daily resets, background timers, notifications, or background network loops. Local chat proposals stay limited to simple local controls with Store persistence.
Kimi `complexBlocksFor` selects verified prompt reference blocks by keywords: multi-tab `View.tabs` and `View.section` with per-tab view helpers (`tabsBlock`), JSON record encoding plus `Store.getShared`/`setShared` (`sharedJsonBlock`, whose reference includes a checked `reloadTasks` helper and `Refresh` button and warns never to wrap an IO call in `IO.pure`), and button-triggered `Net.httpGet` with `IO.attempt` and `IO.timeout` plus JSON `Json.path` and Store label caching (`httpBlock`). Kimi new tool prompts target under 110 non-blank lines and revise prompts target under 120 lines. Chat requests include a digest of saved workspace tool summaries in the Kimi system prompt. `SCUZZ_OS_KIMI_PROOF=complex` runs four complex Kimi apps with label-resolved Headless behavior and restart checks and saves previews under `build/os/generation/complex-<slug>.png`.
`SCUZZ_OS_KIMI_PROOF=schema-reuse` and `SCUZZ_OS_KIMI_PROOF=cross-tool` require `SCUZZ_OS_SHARED_STORE` pointing to an isolated seed file and prove prompt-driven schema discovery and cross-process shared Store reads without key or field names in the reader request.
`SCUZZ_OS_KIMI_PROOF=chat-data` writes seeded shared Store values to the isolated `SCUZZ_OS_SHARED_STORE` file and proves `Kimi.chatReply` answers from `readSharedChatDigest`. Selecting a saved tool in a live session loads its `build/snapshot.png` into the Tools pane preview card when present. Revision and Undo cache `snapshot.png` previews by source SHA-256 under `.scuzz/os/previews/`: revision saves pre-revision and candidate previews before replacing the accepted tool and restores the revised preview, and `Undo revision` restores the preview matching the restored source (or removes the stale preview when none was cached).
`SCUZZ_OS_KIMI_PROOF=complex2` runs Map word frequency with `View.editor`, CSV `Fs` import/export, multi-field filter inventory, and a JSONPlaceholder post reader by user ID, each with Headless behavior and restart checks.
Kimi tool generation archives failed gate, payload, and final attempts to `build/os/generation/kimi-<kind>-<jobHash8>-<n>-*` files (`kimiArchiveTag(job)` is the first 8 hex characters of `Hash.sha256(job)`), so parallel or sequential jobs in one workspace do not overwrite each other's failure archives. Gate failure archives are written once per failed candidate check/gate, and a failed `Kimi.fixTool` call retries the fix call without re-archiving the previous source and fails with the `fixTool` error on budget exhaustion or context overflow.
Kimi `complexBlocksFor` also selects `overlayBlock` (modal `View.overlay` layered in `View.stack` with local `View` helper bindings), `imageBlock` (button-only `Net.httpGetBytes`, `Image.decode`, `View.image`, Store-cached status text without binary Store values), and concise `Json.decode` helper-position facts inside `sharedJsonBlock`.
Kimi `complexBlocksFor` also selects `chipBlock` on chip, radio, category, collapsible, or expandable keywords: `choiceChip`/`radio` write their `valueInt` to a shared `Signal[Int]` with no callback, `filterChip`/`switchListTile`/`checkboxListTile` toggle their own `Signal[Int]`, `expansionTile` header toggles `openSig`, `onSubmit` wraps a `View.textField` for Enter submit, and `dangerButton` styles destructive buttons. `kitNotesCore` also states the `View.onSubmit` Enter wrapper and `View.dangerButton` on every Kimi tool prompt.
Shared JSON prompt rules add `jsonUpdateBlock` with checked pure helpers `setJsonField`, `mergeJsonFields`, and `jsonFieldKeys`: shared JSON records that other tools also write are updated with `Json.set` or `Json.merge` on the parsed object so unknown fields added by other tools are preserved, never rebuilt from a partial struct. `Json.pairs(obj)` returns `List[(String, Json)]` for dynamic field inspection in object order.
`SCUZZ_OS_KIMI_PROOF=complex3` runs the modal and HTTP image cases with Headless modal-button discovery, save, restart, image-node, and cached-status checks.
`SCUZZ_OS_KIMI_PROOF=complex5` runs `Complex.liveComplexSuite5` with a required absolute `SCUZZ_OS_SHARED_STORE` path for digest discovery and fails IO unless all 3 pass: digest-only menu discovery with `Json.getBool` (`cx5-menu-discover`), WIP-limited three-column shared flow board with `Json.set` field preservation (`cx5-wip-flow`), and multiline `View.editor` CSV summary saved to private `csv.text` and shared `csv.summary` (`cx5-csv-editor-share`). Each case checks Headless behavior and fresh-process restore and copies preview PNG and source under `build/os/generation/`. `SCUZZ_OS_KIMI_PROOF=complex4` runs three durable cases for the newer blocks and kits and fails IO unless all 3 pass: choiceChip plus `onSubmit` Enter plus private Store restart (`cx4-chip-submit`), `Store.appendShared` into seeded `suite.notes` with count and restart non-duplication (`cx4-shared-append`), and dynamic `Store.listShared` browser with `Refresh keys` after an external third key write (`cx4-shared-browser`). It saves preview PNGs, sources, and `complex4-summary.txt` under `build/os/generation/` and removes temporary candidate dirs and case shared files.
`python3 scripts/os_shared_tools_session.py` runs a live Kimi OS UI two-tool proof where the second tool discovers the first tool's shared key and format from the shared-data digest.
`python3 scripts/os_live_workspace_session.py` runs in an isolated temporary OS workspace on Kimi. It generates and accepts a shared wishlist writer and a wishlist summary reader without giving the reader key or field names. It opens both tools concurrently from the Apps launcher on Desktop and stops both with `Close`. Then it runs both built tool binaries as concurrent Headless server processes on one shared Store file, adds two items through the writer UI, checks the reader stays unchanged before `Refresh`, and checks `Refresh` renders both item titles and the count `2 wishlist items`. Prompts encode numeric JSON fields with `Json.Int` or `Json.Float` (never strings) and label restored image status honestly when pixels are not persisted.
Kimi revise rules add a `reviseDataRule` when Store or Json appears in the job and source: keep existing Store keys, decode new JSON record fields with defaults such as `Json.getStr(j, "tag", "general")`, and never reset Store on startup. Kimi `complexBlocksFor` also selects `httpPostBlock` on HTTP POST keywords: `Json.stringify(Json.Obj(...))` bodies (never string interpolation of user text), `Net.httpPost` with `Content-Type` and `Accept` headers on a button only, 2xx and `Result` checks, and Store-cached result labels so restart never re-posts. `SCUZZ_OS_KIMI_PROOF=json-post` verifies a live POST to JSONPlaceholder with a double quote in the typed title and restart label restoration.
Kimi `complexBlocksFor` also selects `enumJsonBlock` on enum or priority keywords: top-level `enum` for closed statuses, `match` helper to encode case names, and `Json.decode` wrapper helper in `Result[String, Box]` return position with a `Result.Err` fallback helper so corrupt persisted enum strings load a safe fallback. `SCUZZ_OS_KIMI_PROOF=enum-tool` verifies add-high, restart enum decode, and corrupt enum Store fallback on Headless.
`SCUZZ_OS_KIMI_PROOF=capstone` runs three integrated Kimi apps with Headless behavior and restart checks: a shared-JSON expense tracker with tabs and Summary total (`finance.expenses`), a three-column `View.grid` kanban with JSON column indices and `Next` moves, and a `View.editor` journal persisting JSON title and body with word-count label restoration.
`SCUZZ_OS_KIMI_PROOF=evolve` (run with cwd set to an isolated workspace directory) generates a private Store JSON notes v1, saves `OldNote1` on Headless, revises to add a Tag field and row display, verifies the revised candidate loads `OldNote1` with default `general` and saves `NewNote2` with `work`, accepts the revision and checks both notes still load, then runs `undoLive` and checks exact v1 source and v1 Store restoration.
Kimi repairs source with full-file rewrites.
Kimi tool generation and repair use at most three model calls per tool request. An initial payload failure retries with a cause-specific instruction (`initialRetryPrompt`): shorter compact code when the error reports an output limit, and strict schema payload format otherwise. Kimi context-limit errors stop without retry.
The user can cancel tool generation while it is in progress.
Cancel returns the session to the previous ready or empty state and stops further Kimi calls.
A cancelled or superseded result never publishes, never writes session status, and never leaves its candidate directory.
Kimi tool candidates pass the same source check and Headless gate as local candidates.
Kimi tool generation and repair include recent chat turns from the shared workspace.
When Kimi is selected and the message field is empty, Create tool and Revise tool use the recent conversation as the request.
Local tool generation still requires request text in the field.
Local tool generation parses structured JSON edits and uses at most three full-file model calls per tool request, with compact verified kit rules and a gate-failure repair prompt on retries. A model-call or JSON payload failure before gate also retries with `initialRetryPrompt` so an output-limit cut asks for a shorter file instead of repeating the identical prompt.
Local generation and repair check the session epoch before model calls and after replies, so Cancel stops late publication.
Local generation writes each attempt's raw reply and gate error to `build/os/generation/local-reply-<n>.json` and `local-error-<n>.txt`.
Tool windows default to `640` by `720` logical pixels on Headless and Desktop Open (`previewImageView` uses a matching `272` by `306` slot).
Local tool rules add `localSharedRule` on shared or workspace keywords (`Store.getShared`/`setShared`/`deleteShared` signatures, atomic `Store.appendShared` for multi-window list appends, and `<-` binding) and `generateLive` appends `localSharedDigest` (up to 6 shared keys with 100-character values, 900-character cap, plus an over-cap count note when more exist) from the workspace shared Store file to the Local request, including retry requests. Simulation skips reading the shared file.
Reject removes an unaccepted candidate directory from disk.
Session exit removes an unaccepted candidate directory that was never accepted.
Host-command detection stays later.

Peer-to-peer networking is later work.
Build it into the OS.
Do not add a hosted relay or a remote model service for this network.
The main use is sync across one user's devices.
Encrypt the data before it leaves a device.
Other uses are chat between users, sharing Scuzz programs, and sharing selected data.
A share names its data.
Do not sync every local file by default.

Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.
Order and open limits stay in [`vision.md`](vision.md) and [`gaps.md`](gaps.md).
Device sync stays later. See [Device sync](#device-sync).
Do not restore a project IDE.

### Tooling

One CLI. One typer. One formatter. One linter. One compiler. One evaluator. One testing strategy.
No second analyze frontend.
No `*.g.scuzz` codegen.
No `src/test` runner.
No bolted-on mutation, fuzz, or property ecosystems.

- **Watch** rebuilds when sources or `scuzz.toml` change. `[ui]` `run --watch` is hot reload. It stops when the inject document contains a quit op. IO-only `run --watch` kills and reruns.
- **Static hygiene** is `scuzz check`. A reported parser error cannot pass the shared project check. `scuzz fmt` preserves a file with a parser error. No `lint` subcommand.
- **Verification** is built into `scuzz` and the language. Write `oracle name` for a drive oracle. An oracle returns Bool. A search failure fails `scuzz fuzz`. A mutation survivor does not. Catalog: run `scuzz docs verify`.
- **JSON diagnostics** (`scuzz check --message-format=json`) are the language-server protocol. `scuzz lsp` wraps `check`. Do not grow a second typer or schema.
- **Language server.** `scuzz lsp` uses the same checker as `scuzz check`. Do not ship a second language-server binary.
- **`scuzz.toml` is data.** Package, path deps, `[ui]`, optional `[fuzz].score_floor`. Unknown keys are rejected. No `scuzz add`. No git or registry deps. No library publishing.
- **Docs.** `scuzz docs` prints the technical manual from `examples/manual`. Kit rows come from `examples/compiler/src/Kits.scuzz`. `examples/docs` supplies the [Counter walkthrough](#counter-walkthrough).
- **Fingerprint.** A miss rebuilds. Cache keys include the SHA-256 of the executing compiler. Each output directory owns its live and verification cache stamps.
- **Build.** `scuzz build` emits LLVM IR and links the native executable. `--full` forces emission and linking.
- **`scuzz package`.** `--target` is linux, macos, android, ios, web, or all. Hardware device runs stay open ([`gaps.md`](gaps.md)).
- **iOS local loop.** `scuzz devices` lists simulators. `scuzz run --target ios` builds, installs, and streams app output. `--watch` reloads Views after source changes. Run `scuzz docs ios`.

### Counter walkthrough

The walkthrough grows one Counter through eight stages.
Each stage has one prompt and one live artifact.
Continue stays above the stage body and remains disabled until its gate passes.
The app bar shows the stage name and `n/8`.

| Stage | Required behavior |
| --- | --- |
| Intro | Introduce the language and tools. No gate |
| Run | Bind `inc(0)` in `@main` |
| View | Mount a View. Selecting `+1` does not change the label |
| Check | Show `leftFirst` source with seed 0 and seed 128. The rule requires L to win. Seed 0 fails because R wins. Seed 128 passes because L wins. Open `count.scuzz_verify` and run `oracle incAdds` |
| State | Mount the Counter Signal. Continue waits for `+1` |
| Search | Fuzz `oracle hidden` in the verify file |
| Cover | Show reached lines of `inc`. No gate |
| Mutation | Show live source, mutant source, and the diff. `incAdds` rejects the mutant |

A claim names a rule for a recorded run.
Scuzz selects seeds and records each schedule as a Timeline.
The claim reads the Timeline after the run and returns a Verdict.
See [Verification posture](#verification-posture) for the claim contract.

Use `View.tabs` for progress.
Keep Index Book as a separate kit.
Stage IDs remain stable when titles change.
Do not use an empty `@main` in walkthrough snippets.
Docs and the native evaluator host share `examples/ui-host/mount`.

### Local generation

These locks cover the pinned local model that the OS uses.
Missing behavior stays in [`gaps.md`](gaps.md).
Implementation order stays in [`vision.md`](vision.md).

- **Managed local generation.** Scuzz manages model selection, download, cache reuse, and the inference process. Use llama.cpp as the first backend and single-file GGUF text models as the first format. Pin backend archives and verify their sizes and SHA-256 digests. Prefer Metal on Apple Silicon and Vulkan on Linux when a supported GPU is available. Use the pinned CPU archive when Linux has no usable Vulkan device. Use CPU inference when the backend reports no supported GPU. Offer one pinned model, Inkling 2 Mini. Choose its quant from total host memory. A host below 18 GiB uses UD-Q2_K_XL. A host with at least 18 GiB uses UD-Q3_K_XL. A host with at least 24 GiB uses UD-Q4_K_XL. A host with at least 32 GiB uses UD-Q8_K_XL. The exact catalog lives in `examples/generation`. Do not accept arbitrary model names, repositories, files, or paths. Do not switch the model id automatically. Do not embed an inference engine in the compiler. This generator has no configurable remote inference endpoint and no API key.
- **Resource use.** Bound CPU threads, context, output, requests, and memory. Slow generation never weakens behavioral checks. Model sizes do not prove useful Scuzz output.
- **Model cache.** Download pinned files from HTTPS with `Net.httpGetToFile`. Verify the exact size and SHA-256 before rename. Store each file in the Hugging Face hub cache. Resolve the cache from `HF_HUB_CACHE`, then `HUGGINGFACE_HUB_CACHE`, then `HF_HOME/hub`, then `$XDG_CACHE_HOME/huggingface/hub`, then `~/.cache/huggingface/hub`. Put bytes in `blobs/<sha256>`. Point `snapshots/<commit>/<file>` at that blob. Keep model files out of packages and the workspace. Do not prune the hub cache or update a selected revision silently.
- **Explicit local setup.** Show the model identity, the selected quant, the license link, the download size, the cache location, and the configured resource limits before Download. Fetch only the explicitly selected artifact. Gated model login and new model conversion stay later.
- **Owned inference.** Start one local inference process for the selected model. Bind private transport to loopback only. Stop owned inference on session exit. Do not run a system service or terminate unrelated model processes.
- **CLI model management.** `scuzz models list` shows the quant selected for this host and its cache state without network access. `scuzz models download inkling-2-mini` streams that pinned artifact from Hugging Face into the hub cache and exits. Both commands share model data and cache operations with the OS. Download does not select a session model, start inference, or fetch backend binaries.
- **Existing tools stay.** `scuzz lsp` remains the language server. `scuzz fuzz` remains the verification command. `scuzz diff` remains the git-revision comparison. Headless remains a peer runtime. `[ui]` `run --watch` remains hot reload.

### Device sync

Peer-to-peer networking stays later.
The main use is encrypted sync across one user's devices.
Local Wi-Fi pairing can come before a full peer network.

Keep these transport ideas for later OS device sync:

- Pair on local Wi-Fi HTTP. Do not require Tailscale, a relay, or an external tunnel.
- Protect sync endpoints with a bearer pairing token of 16 to 128 URL-safe characters.
- Store the token on the host. Print the token at startup. Reject unauthorized requests before data access.
- Give each client action a unique identity. Store receipts so a retry stays idempotent.
- Keep a persistent FIFO outbox on the client. Flush it in order on the next Wi-Fi connection.
- Keep unpaired and offline actions in that outbox.
- Require an expected state hash on a write. Return `stale` without changing data when the hash differs.
- Run a native mobile client on Headless, iOS, and Android as peers.

Do not ship a proposal-review deck or a mobile IDE client.
Do not start device sync in the current OS slice.

### Self-hosting

The product CLI is Scuzz (`examples/cli`).
`scripts/bootstrap.sh` fetches the newest GitHub `v*` release.
It builds a temporary compiler from `examples/compiler` with one build entry point.
That compiler builds the full product CLI with the current emission rules.
The script removes the temporary compiler.
Do not ship two toolchains.
Product version lives in `VERSION`.

`Repair.finish` returns source unchanged when `Check.check(src)` is already `"[]"`, so valid formatted Scuzz never goes through elaboration (`row.size` is never rewritten into `List.len`). When raw source fails `Check.check`, `Repair.finish` tries three steps in order and accepts a candidate only when `Check.check` passes completely: close/comma/arrow token insertion or extra close removal (`closeFixCandidates` tries the hinted `)`, `]` or `}` delimiter plus `,` and `=>`, plus removing a 1-character `)`/`]`/`}` token when the parser error offset is on a closing delimiter, at each of the first three parser error token offsets capped at 12 candidates, and returns `Parse.pretty` output of the first candidate passing `Check.check`; parser fallback often hints `]` or `)` even when a comma or lambda arrow is missing), then `elaborate` plus `Parse.pretty` (`finishElaborated`), and otherwise raw source unchanged (`finishAfterCloseInsert` and `finishElabText`). Raw fallback keeps diagnostics and repair prompts on the real errors and original line numbers, never phantom errors such as `List.len(t)` from rewriting `t.size`.
`examples/repair` `elaborate` (`fixColon`) never rewrites `:` to `=` when a newline follows the colon (`enum`, `trait`, and `impl ... for ...:` headers) or after an `enum` or `trait` keyword or before a `case` token. Earlier it corrupted `enum Priority:\n case ...` into `enum Priority =case Low`, which made enum tool sources fail `sourceOk` and `Repair.finish`.
`examples/syntax` is the lexer and parser.
Binder and IO diagnostics also add fix hints: `<-` on a non-`IO` value points to pure `name = expr`, and passing an `IO[...]` value to a non-`IO` parameter points to `name <- expr` (pure `=` on first-class `IO` values remains legal Scuzz).
Call argument mismatch diagnostics add fix hints when a `Signal[...]` parameter gets a plain value (pass the Signal or wrap in `Signal.make`), when a `Signal[...]` value goes to a non-`Signal` parameter (read with `Signal.get`), or when `Unit` goes to an `IO[...]` parameter (`IO.pure(())`).
`Parse.parseErrorNotes` upgrades parse hints involving the identifier `let` to `pure binding name = expr (Scuzz has no let keyword)`, and an unbound variable named `let` reports a message pointing to `name = expr` bindings. Both `scuzz check` and `scuzz lsp` share these notes. Tool prompts state pure bindings never use `let`.
`examples/compiler` is the checker, evaluator, emit, and compile pipeline.
`examples/fmt`, `examples/tyck`, and `examples/codegen` prove printer, checker, evaluator, and emitter.
The temporary compiler excludes `Eval.scuzz`.
The temporary build path only calls builtins that the newest `v*` bootstrap emits.
Its sources use only forms that release emits.
The full CLI and evaluator can call builtins that the checkout compiler emits.
A `for` pattern bind stays out of compiler sources until a release emits it.
Parse `Param` and `Fun` stay strings.
A path-dependent file over 40k keeps def heads and a stub body, so Check can resolve a qualified call.

### Evaluator

`Eval.scuzz` in `examples/compiler` evaluates a checked program.
It is Scuzz.
It is one module of the one compiler, not a second toolchain.

- **Scope.** `scuzz eval` runs a package on the host. `scuzz fuzz` searches, mutates, and measures coverage on the evaluator. `scuzz run` and `scuzz package` use compiled applications.
- **Same meaning.** A program has one meaning. A difference between evaluator output and emitted output, other than speed, is a compiler bug or an evaluator bug. Hide internal signal storage from IO and UI probe timelines. `scuzz fuzz` replays the corpus on the compiled binary after an evaluator campaign. A difference fails the campaign.
- **Child failures.** Preserve a child's error value through `Fiber.join`.
- **One scheduler.** The evaluator maps `IO` to native `IO`. It does not own a scheduler, fibers, fakes, faults, clocks, or timelines. Replay follows the recorded picks. A recorded fiber that is not ready, or a run that outlasts its recorded picks, fails the probe as schedule drift.
- **A scheduler step is one effect.** `pure`, `flatMap`, `handleError`, `attempt`, `ensure`, and loop entry run in the same step as the effect that follows them. A fiber yields at an effect, at a fork, or at a park.
- **Views are data at `Value`.** A `View.*` call evaluates to a description. `Ui.run` hands the description to the host. Only a `[ui]` package can mount these values. Docs and the native probe host use the same mount package.
- **One kit table.** `Kits.scuzz` is the one list of builtins. The evaluator dispatches by kit name. A kit without an evaluator case fails the compiler's own verification.
- **Checked input only.** The evaluator runs after `check` passes.
- **Erasure matches live builds.** `.require`, `where`, and `Property.sometimes` erase in `eval` and `run`. They stay active under `fuzz`.
- **Tail calls.** A self tail call runs in constant evaluator stack, as emit does.
- **Unsupported operations.** An unsupported construct or kit stops evaluation with a Scuzz file and line.

### Memory ownership

Use libc `malloc` and `free` through `sz_alloc` and `sz_free`.
Heap values use reference counts.
There is no collector.
Constructor patterns borrow fields while an arm runs.
An arm retains a borrowed heap result before it returns.
A match releases its owned temporary after the arm produces its result.
Immutable data forms no cycles.
`View` container and wrapper children are move positions; wrappers adopt the supplied child reference without retaining it.
Top-level `def` `View` parameters are move parameters and transfer their owned reference into parent containers or wrappers.
`for` `=` bindings desugar to match arms, so local `View` bindings are borrowed references whose scrutinee temporary the match releases after the arm.
Reading a borrowed local `View` variable in codegen emits `sz_retain` and produces an owned value slot so lists, wrappers, and function calls each receive an independent owned reference.
Move `View` parameters carry an internal emitter-only marker (`$viewmove` in `Param.w`) that never changes types or LLVM signatures.

### Skia

No vendored Skia tree.
Thin `sk_capi` (measure + draw).
The default UI backend is the pinned Skia CPU prebuilt.
`SCUZZ_SKIA=sk_sw` is the explicit opt-out.
`SCUZZ_SKIA=gpu` composites on OpenGL.
Shared native code shapes text and computes glyph coverage.
`sk_capi` draws anti-aliased rounded rects, strokes, clips, shadows, linear gradients, and paths.
Structural dumps stay the same.
The channel delta against `sk_sw` stays within 2.
Impeller stays deferred.
Callers depend only on `sk_capi.h`.
Editor glyphs use an embedded DejaVu Sans Mono face.
`View.text` uses the embedded Inter Variable face.

### IO and impurity

Use one failure channel: `SzError` on `IO[T]`.
Typed `IO[E, A]` does not add an environment parameter.
Use built-in kits.
Do not add application-level `IO.delay`, user FFI, `extern`, plugins, or `ZIO[R, E, A]`.
A panic reports a Scuzz file and line.

Cooperative fibers run on one thread.
`IO.race`, `IO.timeout`, and `IO.both` cancel the other child and wait for its finalizers.
Simulation is hermetic and has no live sockets.

Use one Net API with shared request checks, timeline events, and simulation dispatch.
CLI and server HTTP use HTTP/1.0 with OpenSSL.
iOS and macOS GUI clients use URLSession and platform certificate trust.
Android GUI clients use HttpURLConnection and platform certificate trust.
GUI clients verify loopback certificates, preserve status responses, and do not follow redirects.
Mobile shells permit local-network HTTP and require HTTPS for remote services.
The web GUI client uses fetch on the browser thread.
`Net.httpGet`, `Net.httpGetBytes`, and `Net.httpPost` keep the 2 MiB body cap.
TCP and UDP bodies stay `String`.
A browser cannot send a datagram.
Do not expose POSIX sockets or add an application transport API.

Keep pure kits small.
Signatures come from `scuzz docs kits`.

| Kit | Behavior and limits |
| --- | --- |
| Clock | UTC civil dates and ISO-8601 instants. Named time zones remain unsupported |
| Float | Convert, compare, round, parse, and format Float values |
| Store | Keep string keys and values in `.scuzz/store.json`. Shared keys use `Store.getShared`, `Store.setShared`, `Store.deleteShared`, `Store.listShared`, `Store.appendShared`, and `Store.replaceShared` in `.scuzz/os/shared-store.json` (`SCUZZ_OS_SHARED_STORE` overrides the live path). Simulation uses the fake filesystem | `examples/io` scenario drivers and claims prove shared/private isolation, delete readback, and sorted key discovery in fake FS under both fuzz engines |
| String patterns | POSIX ERE on UTF-8 bytes. `replaceMatch` does not expand backreferences |
| Hash | Software SHA-256 and HMAC-SHA-256. Do not add other digests or an OpenSSL dependency |
| Hex | Encode and decode lowercase hex of UTF-8 bytes |
| Base64 | RFC 4648 on UTF-8 bytes. No URL-safe alphabet |
| UUID | `v4` uses built-in Random. No parser or other UUID version |
| Bytes | `Fs.readBytes`, `Fs.writeBytes`, and `Net.httpGetBytes` carry `Bytes`. TCP and UDP bodies stay `String` |

SIGINT and SIGTERM cancel the live program through its IO scheduler.
The scheduler runs finalizers before exit.
`Fs.write` replaces a regular file in one operation.
Power-loss behavior remains unproven.
The browser working directory keeps a file across a page reload.
A path outside that directory fails.

`Stream` is one finite pull interpreter.
Bind a Stream with `=`.
`<-` needs `IO`.
Do not add backpressure, publishers, or a second stream kit.

### `Ui` vs `View`

| Layer | Role | Purity |
| --- | --- | --- |
| **`View`** | Widget tree | Sync/pure `build` |
| **`Ui` / `UiSession`** | `mount` / `pump` / `inject` / `snapshot` | Effectful (`UiRuntime`) |

Headless is a peer of Desktop and Mobile.
The frame boundary is `pump`.
A live loop paints when the session is dirty.
It waits when nothing changes.
World effects stay built-in `IO`.
No UI feature without a Headless path.
`Ui.run(_ => view)` is the session.
Dump and inject ops: run `scuzz docs commands`.

Desktop windows are resizable.
A window resize sends the shared resize event.
Headless replays it.
Use deterministic ease-out steps on the pump clock.
Do not add a spring.
Do not read wall-clock time.

`scuzz run` carries the session channel on every runtime.
The session watches `build/inject.json` and rewrites `build/debug.json`.
A live session replays an inject file only when its whole file text changes since the last played file text. Hand-written live inject files must vary content on each play (for example include a unique `nonce` field, which the inject parser ignores).
`scuzz exec` writes a fresh UUID `nonce` field into every inject document so two identical consecutive `scuzz exec` commands both run. `scuzz exec` also accepts `accessibility I focus`, `accessibility I clearFocus`, `accessibility I activate`, and `accessibility I setText S` (with `-1` or a non-negative a11y node index `I`) and chains them with other ops in one call. For explicit field dump indices it accepts `textAt I S` (replaces field `I` text via `text` op) and `typeAt I S` (inserts text into field `I` via `type` op), keeping other fields unchanged. It also accepts `resize W H [SCALE]` with positive integer dimensions and optional positive integer scale (`resizeScaleSplit` only treats a following positive-integer token as `SCALE`, so trailing ops such as `pump` stay separate); width and height are validated at the CLI before writing inject.
`run --exec` plays a finite ops program after the first pump, then quiesces and exits.
Without `--exec` a `[ui]` run stays live until a `quit` op or signal.
`scuzz exec` writes ops to a live session.
`scuzz package` strips the channel.

Widget constructors, transitions, and accessibility behavior: run `scuzz docs gui` and `scuzz docs kits`.

### IO apps vs Headless

| Path | Meaning |
| --- | --- |
| **Headless** | `UiRuntime` peer. Still `View`, Skia, and structural dumps |
| **IO-only** | No `[ui]`, no `Ui.run`. Plain `@main: IO[Unit]` exec |

Missing `[ui]` omits Skia from the link.
IO-only is not a fourth runtime peer.

### Kernel dialect

The language `scuzz` implements.
Proof packages include `examples/hello`, `examples/kernel`, `examples/io`, `examples/bytes`, `examples/counter`, `examples/studio`, and `examples/scale`.

Locks (not an API catalog; run `scuzz docs language` and `scuzz docs kits`):

- Expression dialect only. `for` is the primary binder. `=` is pure. `<-` is an effect. No `val`, statement blocks, or `var`.
- Integer division rounds toward zero. A zero divisor fails with a Scuzz source error.
- A left-arrow binding requires IO.
- A `for` binding pattern covers every possible value of its type. Use `match` for a partial pattern.
- Interpolated strings use the same escape rules as ordinary strings.
- Optional `package`. Top-level `def`, `private def`, `oracle`, and `import`. `@main def ...: IO[Unit]`. Two top-level `def` or `private def` declarations cannot share a name in one module (`check` rejects duplicate top-level functions; different modules may reuse names).
- Payload enums, `record` sugar, thin traits with static dispatch, and monomorphized generics.
- Call zero-argument functions with `()`. A bare zero-argument function name in a value position fails check.
- A nested `match` binds pattern variables from its own scrutinee type. Outer generic `match` specializations do not change inner pattern field types.
- Named types in declarations must resolve. A single capital letter can be an open type.
- A file stem names a module. Enums, records, aliases, and traits use the declaring module in their type identity.
- Indent trait and `impl` methods. A top-level `def` starts in column 1.
- A private record constructor stays inside the declaring module. A private record whose fields are Int or String is a validated domain type when the module returns Result for that record. Construct it only in a function that returns that Result. The checker does not prove that check.
- A `for` binding of a `Result` must retain and use the result. A call that produces a Result and drops that Result is a discard. A function call does not prove that its receiver handles the error.
- External integer input uses `Str.parseInt`. JSON field access uses `Json.field` and `Json.path`. `Json.decode` reads the cases in `scuzz docs language`. Open decode cases stay in [`gaps.md`](gaps.md).
- Built-in kits plus `Signal`, `View`, `Ui`, `Property.*`, and `.require`.
- No macros, no implicits, no HKT beyond `IO`, no null.

## Language direction

Expression-only dialect.
`for` is the kernel binder.
`=` aliases a pure value.
`<-` sequences an effect.
No `val`.
No `var`.
No `let` (pure body bindings use `name = expr`).
No statement blocks.
`{ case ... }` is a lambda, not a block.
Kit calls use prefix form (`List.map(xs, f)`, `Str.trim(s)`).
Kit method syntax (`xs.map(f)`) is also accepted. Native code and the evaluator both lower it to the same prefix kit call when no user method overrides that name. `IO.map` keeps its IO lowering.
`.flatMap`, `.handleErrorWith`, `.apply`, `.copy`, and `.require` keep their dedicated forms.
Lambda parameters bind one value. `(a, b) =>` is tuple pattern syntax for one tuple argument (`fmt` desugars it to `__tup => __tup match { case (a, b) => ... }`). It typechecks for tuple callbacks such as `List.foldLeft` (`(B, A) => B`) and fails on `List.map`/`List.filter` callbacks that pass one item. Prompts state this one-item kit callback rule instead of claiming `(a, b) =>` is never valid syntax. `tuple pattern needs a tuple` and `Unit` body vs `IO[Unit]` mismatch diagnostics carry explicit lambda and `IO.pure(...)` fix hints.

Repair rewrites generated tool source into this dialect before check.
The parser does not accept foreign spellings.
A remaining diagnostic sends that diagnostic and its source line to one local model request.
The repair repeats for at most four diagnostics.
Keep a line only when later check accepts the file and the line keeps the quoted text.

Scala nouns, Rust/Cargo verbs.
No JVM packages.
Scala Native is not a dependency.
Path deps remain the unit of reuse.
Do not add a package registry.
Details: run `scuzz docs language`.
Keep or cut: [`compatibility.md`](compatibility.md).

## Verification posture

App correctness uses rules about observable behavior.
Prefer mutation, fuzzing, properties, simulation, and determinism.
All are first-class in the language and in `scuzz`.
Reference models are optional.
They are not the default app verification path.

The default application check is `scuzz fuzz`.
Keep solver dependencies out of the default toolchain.
Do not add a general proof language or a mandatory app model.

- **Claims** live in `*.scuzz_verify`. The author surface is `Timeline => Verdict`. Do not add a temporal-operator calculus.
- **Live Result use.** A Result binding needs a use that remains in live code. A use only in erased `.require` arguments does not satisfy the check.
- **`.require`** and `Property.sometimes` stay in live function bodies. They erase from live builds.
- **Drivers** live in one `*.scuzz_scenario`. They are impure, parameterized, and oracle-free. `check` rejects `Property.*` and `.require` in scenario files.
- **Simulation is hermetic.** Fuzz, mutation, and TestRuntime keep impurity inside fakes. No live sockets.
- **Live loopback replay.** `scuzz fuzz --live` uses host loopback sockets. Search and mutation stay on the simulated network.
- **ASan replay.** `scuzz fuzz --asan` replays the corpus on the compiled binary under AddressSanitizer.
- **Behavioral diff.** `scuzz diff` compares a git revision with the working tree. The exit code is 1 only for a regression.
- **One `scuzz fuzz`, two engines.** Search, mutation, and coverage run on the evaluator. Corpus replay, `--replay`, `--relate`, `--asan`, and `--live` run compiled. CI corpus-only replay slices select the compiled engine with `SCUZZ_FUZZ_ENGINE=compiled`. A search failure found on the evaluator replays compiled before the campaign ends.
- **Verification assumptions.** `Property.assume` does not validate production input. Validate external input with `if`, `match`, or `Result`. The checker rejects an erased check that is the only guard of external input in live code.
- **Mutation rejection.** A detected defect has terminal property or claim rejection evidence. An incomplete mutation stays in the score denominator and fails the campaign.
- **Shared project checks.** The CLI and language server use one project check path.
- **Generated compiler checks.** `examples/compiler-cases` supplies one bounded source generator. Finite checks do not prove every program correct.

```text
src/
  Todo.scuzz              # live module: defs + where + .require + sometimes
todo.scuzz_scenario        # one world: setup, replacements, drivers
count.scuzz_verify        # Timeline => Verdict session claims and `oracle` drive oracles
```

One `*.scuzz_scenario` file per project that uses scenarios.
Multiple named scenarios and generated setup stay later.
Live `scuzz run` loads `*.scuzz` only.
No free-floating `tests/` package roots.
Direction beyond this: [`optimization.md`](optimization.md).
Ranked gaps: [`gaps.md`](gaps.md).

## UI design language

Scuzz Style is the default UI design language.
Use a layered theme.
Use rounded controls, hairline borders, and subtle shadows.
Use hover states.
Use gradients where a surface needs depth.
A layered surface can use blur on the shared paint path.
Use vector icons.
Use real font weights.
Headless, Desktop, and Mobile use the same paint path.
Use Skia.
Diagnose behavior through structural dumps.
Do not add pixel-preview infrastructure unless a required check already needs it.
Color ratios do not prove full accessibility conformance.

The default paint uses layered neutrals, hairline borders, and the default radius.
Inter Variable supplies weights 400, 500, 600, and 700 through the `wght` axis.
Labels sit on the optical center from ascent and descent.
`View.icon` paints a compact vector icon set on the path primitives.
`sk_capi` supplies rounded-rect, shadow, gradient, and path primitives.
Controls paint hover tints, a 2 px accent focus ring, and pill or circular marks.
Cards, popups, and tooltips paint subtle drop shadows.
Transitions use ease-out steps on the pump clock.
`View.button` is the primary fill. `View.outlinedButton` is secondary. `View.textButton` is ghost.
`View.dangerButton` uses the danger fill. `View.iconLeadingButton` paints a leading icon and a label.
The OS and Studio use this chrome.

Construct immutable themes with `Theme.light()`, `Theme.dark()`, or `Theme.colors`.
Apply a theme with `View.theme(theme, child)`.
The nearest wrapper supplies the colors for controls, text, and tooltips.
Use `Theme.metrics` to change font size, spacing, and control height.
Theme values do not follow operating-system appearance changes.

Build immutable styled text with `Text.span` and `Text.concat`.
Use `View.richText` to display one paragraph.
The native renderers use one HarfBuzz shaper for proportional text.
Pinned Noto fonts supply fallback for Arabic, Devanagari, Thai, and Simplified Chinese.
Proportional text uses pinned Inter Variable glyph outlines.
Editor cells and monospace spans use pinned DejaVu Sans Mono glyph outlines.

Container constructors take one `List[View]` for their children.
Do not mount one View in two parents.
Tab and Shift+Tab move focus through visible controls in tree order.
Use `View.overlay` for a named modal dialog.
Pass layout constraints from parents to children.
Return measured sizes to parents.
Use nested constructors and one layout model.

Widget constructors and accessibility behavior: run `scuzz docs kits` and `scuzz docs gui`.
Full web accessibility remains open.
Browser limits: [`compatibility.md`](compatibility.md#browser-target).
