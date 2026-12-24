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
It keeps each message on Headless and Desktop.
Chat and tools share one workspace.
The pinned local model is the default provider.
Settings can select Kimi for chat and tool generation and accept a session API key.
An empty Settings key uses `KIMI_API_KEY` from the process environment.
The session does not download model weights by itself.
The chat session creates single-file UI tools with the pinned local catalog or with Kimi when Kimi is selected.
Scuzz checks and runs each candidate on Headless before Open becomes available.
The user can open, accept, reject, or revise a tool.
A live session restores every accepted tool from `.scuzz/os/tools.json`.
Each tool keeps Store data in its own directory.
CI checks `examples/repair` and `examples/os`, runs the OS chat on Headless, proves tool restore, and replays the OS corpus.
A real macOS ARM64 Metal session used backend b12898 and the UD-Q2_K_XL quant.
The initial generation took 61.54 s.
The revision took 53.84 s.
Both replies needed zero repairs and were accepted.
One session does not establish sustained usefulness.
Later local counter runs on Headless used the strengthened gate with interaction smoke and reload.
Two local runs failed before prompt and starter changes (134 s and 98 s).
After exact kit signatures in `Repair.editRules` and a short-line `starter()`, one local counter build passed all gates in 71.2 s.
Single-line repair still cannot restructure multi-line blocks.
A later 3-case local suite (counter, reading list, slider volume) first scored 0/3 with one-shot `editBody` (0/3 in 10m 57s). The local counter source was valid but failed `scuzz check` only on `needs formatting`. The other two cases used tuple lambdas `(b, i) =>`, `Icon.trash()`, and a pure `Unit` body in an `IO[Unit]` function.
After running `scuzz fmt` on candidates before `scuzz check` and storing formatted source, plus compact local kit and lambda rules and a bounded 3-call local repair loop with epoch checks, the same 3 local cases passed 3/3 in 4m 25s (counter 83.2 s, reading list 100.8 s, slider volume 58.6 s). Run this suite with `SCUZZ_OS_KIMI_PROOF=local scuzz run --target headless examples/os`. One 3/3 run is encouraging but is not yet a large local sample.
The full CI `ui` slice also passed with the checkout CLI.
The Headless smoke gate now derives its script from the initial structural dump and checks labels and typed field text after taps. OS fuzz passed 63 required claims and pure oracle cases for field-present, field-removed, button-only, and blank-view outcomes.
Kimi `parseExample` no longer hardcodes integer C-to-F math (it anchored converters to integer-only division). Both Kimi and local prompts now show `Float.parse` with `Float.format(v, 2)` and ban `+` for string concatenation. `scripts/os_kimi_session.py --input-check VALUE=EXPECT` types a value on Headless, taps the primary button, and checks the expected substring in a11y labels while restoring tool Store data.
Kimi decimal Celsius (`36.5` to `97.7`) passed first try in 94.5 s with label `36.5 °C = 97.7 °F`.
`scripts/os_kimi_session.py` also supports `--revise-wish` (plus `--revise-input-check` and `--revise-must-label`) for a full create, behavior check, UI `Revise tool`, accept, revised behavior check, `Undo revision`, original behavior check, and session 2 restore loop. A live Kimi Celsius converter ran this full loop in 58.0 s on macOS ARM64: original `20=68` label check, revision added `Clear result` label while keeping `20.00 °C = 68.00 °F`, Undo removed `Clear result` and restored exact original source and behavior. The same lifecycle with `--provider local` also passed in 251.3 s with zero local repair calls on create (93.3 s gate) or revise, keeping `68.00 F` for input `20` and removing `Clear result` after Undo.
Local decimal Celsius failed twice (8m 36s and 8m 51s): models wrote `Float.format(...) + " F"`, and the compiler reported `arithmetic needs Int or Float, got String and String` at `c * 9.0`, which misled two repair rounds. `String + String` now reports `strings do not support +; use Str.concat(a, b) or string interpolation` with a tyck regression and tyck fuzz 39/39 passing. With compact match-arm rules in `localKitFacts`, Local then passed the same decimal converter first try with zero repairs in 93.3 s gate time (165.7 s session) and produced Headless label `36.5 C = 97.7 F`.
Unseeded `scripts/os_kimi_session.py --persist-check` also checks that text labels after repeated primary-button taps equal labels after a fresh Headless process. It passed on a water counter (`3 glasses` persisted) and a reading list (`persist-sample` persisted).
`scripts/os_kimi_session.py --provider local` also passed the unseeded Headless UI path on macOS ARM64: `os.provider` restored from Store, local chat proposed a Store-backed glasses counter without auto-reset, `Use for tool`, one local repair, all candidate gates in 167.5 s, source preview, Desktop Open and Close, Accept with `gen: "Local"`, and full restore in session 2 (237.3 s total). The script also seeds `os.provider` in Store and tests its restore on the Kimi path.
Unseeded `scripts/os_kimi_session.py --wish` runs on macOS ARM64 with Kimi passed four varied domains: water intake tracker, reading list with Add and Remove, Celsius to Fahrenheit converter with Convert, and button-only tally counter with +1 and Reset. Each reached a checked and smoke-gated stage 2 candidate, opened and closed on Desktop, accepted, and restored in a second session. The reading list passed first try in 35.9 s total. The converter and tally counter each used one automatic repair before passing in 44.0 s and 61.6 s.
A three-checkbox habit tracker wish first failed after three model calls (about 295 s): chat proposed automatic daily reset, then generation invented `Time.today` and `View.spacer`. Adding verified widget and `Clock` signatures to `kitNotes`, curbing unbuildable chat proposals, and parsing fenced Scuzz blocks inside prose changed that wish: chat proposed a Store-backed counter without daily reset, and the run passed all gates and session restore (302.5 s, two model calls, one payload retry). A volume preset tool with a slider and segmented choices then passed first try with no repair in 57.3 s gate time (103.8 s session). Kimi thinking tool calls still cost about 50 to 120 s per call on complex tools.
Per-tool Reset data also passed simulation and live checks.
Simulation claim and path oracle pass in OS fuzz with `toolDataReset` reached.
Live Reset data deleted only the selected tool's Store file and kept source, catalog, selection, and workspace Store.
A new session restored the tool with its Store file still absent.
One-step revision Undo passed simulation and one live Kimi run on macOS ARM64.
OS fuzz passed 61 required claims with 16 of 16 triggers fired. Its claim checks the revision-to-original source transition, summary reset, and `undoAvailable` reset.
In the live Kimi run, a revision reached stage 2, accept wrote `.scuzz/os/undo.json` and replaced the source, and Undo restored exact V1 source and prior Store JSON text, removed `undo.json`, and survived a session restart in 52.5 s.
Undo keeps one snapshot for the latest accepted revision only. Undo history across multiple revisions is later work.
One macOS ARM64 session also used `KIMI_API_KEY` from the environment with an empty Settings key.
It ran Kimi chat in the Headless UI.
It created a counter tool with Kimi and passed `scuzz check` and the finite Headless gate.
It opened and closed the candidate, accepted it, revised it with Kimi, accepted the revision, and restored it in a new Headless session.
No UI dump contained the API key.
Live Kimi checks need a credential and network access.
Default CI does not run live Kimi requests.
A bounded live suite also ran three diverse jobs on Kimi.
The jobs were a Store-backed list with removal, a validated Celsius converter, and a two-team scoreboard.
All three passed source and Headless gates in about 63 seconds total with short tool names.
The baseline on the same host with single-line repair passed 1 of 3 in 161 seconds.
This finite result does not prove reliability across broader jobs or model changes.
A driven Headless UI session also tested Kimi with recent chat context.
The user discussed a meters-to-feet converter in chat, then pressed Create tool with an empty message field.
The first candidate passed the gates.
Reject removed its directory from disk.
A second chat message changed the job to kilometers-to-miles with factor 0.621371.
Create tool with an empty field passed the gates on the first candidate and used 0.621371.
Accept and a new Headless session restored that tool.
No UI dump contained the API key.
The tool gate also runs a Headless interaction script that types and taps buttons, restores Store data, and reloads on Headless.
The local tool proof and all three suite tools passed that gate.
Three Headless sessions also checked provider memory.
Selecting Kimi and leaving Settings wrote only `os.provider` to workspace Store.
A new session started on Kimi without persisting the API key.
Switching back to Local also persisted and restored Local.
A live Headless session also checked direct Open and Delete.
Open launched the prebuilt tool binary directly.
Close killed that binary pid with no remaining process.
Session exit while a tool was open also stopped the binary with no remaining process.
Delete removed one saved tool directory and its Store data while keeping another tool and its Store data.
Deleting the last saved tool emptied the catalog, and a new session restored zero tools.
Kimi tool generation and repair now use at most three model calls per request.
The three-case suite still passed 3 of 3 under that budget in about 82 seconds total.
A live Headless session also tested Cancel during generation.
Cancel returned to stage 0 immediately and hid the Cancel button.
The late model reply arrived after Cancel.
The session stayed at stage 0 with its cancelled message and leaked zero candidate directories.
A second live suite ran three harder jobs: live search filtering, Float expense sums, and two-list task moves.
Baseline before the zero-argument call check passed 2 of 3 because bare `sampleNames` crashed a Headless run.
After the checker lock and prompt rule all three passed in about 68 seconds total.
This finite result still does not prove broad reliability.
Source preview is also verified.
Corpus claims check candidate and accepted source view and hide steps and pass in fuzz.
A live Headless session on a saved tool also showed and cleared its source on toggle.
Live chat history persistence also passed a restart proof.
One live session chatted with Kimi and saved `os.turns` in workspace Store with no API key.
A new Headless session restored those turns and rendered them in the transcript.
Round-trip, cap, and role-filter oracles also pass in OS fuzz.
New chat clearing also passed a live restart proof.
New chat wrote an empty `os.turns` list while keeping `os.provider` and other Store keys.
A new session restored zero turns.
Saved tools now record generator provenance.
A live Kimi create and accept wrote `gen: "Kimi"` to `tools.json` and showed `Generated by Kimi` in the pane.
A new session restored that label from the catalog.
Catalog entries without `gen` load as `Local`.
One six-job sweep passed 5 of 6 before a search filter reference example was added (`live-search` failed on a JavaScript-style `(() => { ... })()` block).
After adding the checked search reference example and anti-IIFE rule, the six-job sweep passed 6 of 6 in about 111 seconds total (13.7 to 26.9 s per job).
One finite sweep does not prove sustained reliability across all jobs.
Kimi revision also passed a bounded suite on fixed checked base sources.
The four revisions were adding Reset to a counter, adding Store persistence to a counter, adding a second search text field, and adding Clear all.
Each revision had to pass all gates and increase a feature marker count over its base source.
All four passed in about 52 seconds total (6.3 to 23.7 s per job).
Kimi-revised counters also passed driven behavior checks on Headless.
Two `+1` taps produced visible count label 2 and a Reset tap produced 0 in structural dumps.
A Store-persisted counter showed label 3 after three taps and also showed label 3 in a fresh process with no taps.
These finite checks cover two counter revisions only.
Named revision targeting also passed simulation and live proofs.
The session claim and pure oracle cover unique, ambiguous, and absent summary matches.
In a live Kimi session with two saved tools, Beta was selected and the draft named Alpha.
Revise tool switched selection to Alpha, used Alpha source and Store, and passed gates on the first candidate.
Accept updated only Alpha source while keeping Alpha Store and leaving Beta source and Store untouched.
`Use for tool` also passed a live Headless proof.
A restored assistant bubble showed exactly one `Use for tool` button while the user bubble showed none.
Tapping it filled the shared draft with the proposal and sent no chat message.
Create tool then used Kimi to reach a gated stage 2 candidate, and Reject removed it with zero leaked directories or processes.
Unseeded collaborative self-authoring sessions also passed end to end.
`python3 scripts/os_kimi_session.py` runs a real chat wish to a live Kimi proposal on Headless OS.
It uses `Use for tool`, creates a candidate with Kimi, inspects and hides source, opens and closes Desktop, accepts the tool, and starts a second session.
The second session checks restored chat turns, provider, accepted source, and provenance.
Two clean runs passed in 52.0 s and 100.1 s total with candidate gates at 25.1 s and 73.3 s.
Another proposal also built and accepted a Glass Counter tool.
The script restores workspace Store and catalog bytes and deletes created tool directories.
No dump or file contained the API key.
Driven sessions do not replace longer human usefulness evidence.
The OS application runs on a host.
It is not a machine bootloader.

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
Bare zero-argument function names now fail check instead of typing as return values while emitting closures.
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
