# Gaps and unknowns

Missing behavior and unproven claims, ranked by risk to [`philosophy.md`](philosophy.md). Implementation order: [`vision.md`](vision.md).

Remove closed gaps. Keep current measurements and their limits. Do not keep a history of completed work.

## Unknowns

### 1. OS chat window and generated tools

**Unproven.** Sustained usefulness of generated tools needs more human evidence. A detected host command runs headlessly only when its provider's terms permit that use, and the local model stays the default. The interface can change without a second runtime. Devices of one user can sync encrypted data. Users can chat with other users, share Scuzz programs, and share selected data.

**Status.** The chat window is `examples/os`. It keeps each message on Headless and Desktop. The macOS window can enter full screen. Enter sends the current message. The pinned local model is the default provider. Settings can select Kimi and accept a session API key. An empty Settings key uses `KIMI_API_KEY` from the process environment. Kimi uses the Anthropic Messages API at `api.kimi.ai`. Hermetic checks cover provider selection, credential precedence, and response parsing. A live macOS request through `KIMI_API_KEY` checks the response text. The session does not download model weights by itself. The Tools screen creates one single-file UI tool with the pinned local catalog. Scuzz checks and runs each candidate on Headless before Open becomes available. The user can open, accept, reject, or revise the tool. A live session restores the accepted tool from `.scuzz/os/tool`. Store keeps tool data in `.scuzz/store.json`. A live tool run uses the tool directory as the working directory. CI checks `examples/repair` and `examples/os`, runs the OS chat on Headless, and replays the OS corpus. Hermetic workflows cover creation, failed creation, repair, acceptance, rejection, revision, and preservation of accepted source. A live fixture passes the real checker and finite Headless gate. A real macOS ARM64 Metal session used backend b12898 and the UD-Q2_K_XL quant. The initial generation took 61.54 s. The revision took 53.84 s. Both replies needed zero repairs and were accepted. The tool added Walk, and Done removed it. One session does not establish sustained usefulness. The OS application runs on a host. It is not a machine bootloader.

**Priority.** Hold host-command detection. Keep the chat window usable. Start peer networking after the host-command path works. Later device sync can reuse local Wi-Fi pairing, a bearer token, an idempotent outbox, and a native mobile client. Do not keep the IDE review deck for that path.

### 2. Evaluator parity and type-checker cost

**Unproven.** Evaluator timelines remain equal to compiled timelines on new programs. Index-based state alignment remains clear when a run adds or removes steps.

**Finite parity.** CI compares exact timelines and claims for generated type-checker and code-generation drives. An IO proof keeps user signals visible and hides internal storage. These finite checks do not prove all programs equal. One idle type-checker probe on the evaluator takes 1041 s on Linux 6.12. An empty-script evaluator probe has a 1250 s deadline. A drive probe has a 20 s deadline. The Linux memory limit applies.

**Constructor and View parity.** A constructor proof checks both declaration orders, defaults, named arguments, records, and match fields. Its evaluator and native timelines and claims are equal. A Headless proof checks a View-valued list signal. The list holds text, a column with padding, and a button. The proof also checks a direct View signal and a nested tuple. A dump writes each View as its constructor kind and arguments. Evaluator and native timelines and claims are equal. The Docs corpus has 18 passing entries. Docs idle and corpus runs have equal native and evaluator timelines and claims. Campaigns run on the evaluator. These finite checks do not prove all View signal graphs equal. A negative color passed through View.border can still differ. The native dump records the unsigned color.

**Compiler scope proof.** Inline bindings use names from their expression scopes. Renaming includes local function calls. Nested matches use the checked scalar result type. Generated compiler proofs check repeated names in separate match arms, nested expressions, closure captures, aliases, and heap results. The generated proofs also check generic record access and wildcard fields with heap values. Thirteen behavior seeds compare evaluator output, native output, and compiled corpus replay with an independent host model. The seeds cover nested interpolation, record copy, trait calls, closures, and or-patterns on Int, Bool, String, and enum values. Module proofs compare both file orders on the same model. These finite checks do not prove all binding scopes correct.

CI compares three sequences of 192 map operations with native maps.
It checks balance, key order, lookup, deletion, and prior values.
The API proof checks callback order.
It checks integer, float, and Boolean values.
It checks compound keys, NaN order, and both signs of zero.
Selected map timelines and claims agree.
Native dispatch uses a tail-call loop.
A proof checks string and list results after 20,000 tail calls.

**Known cost.** One idle type-checker probe on the evaluator takes 1041 s on Linux 6.12.
The required idle probe exits 0.
The empty-script evaluator deadline is 1250 s.
The client waits 1250 s for a probe response.
Startup has a separate 30 s wait.
A drive or UI script probe keeps a 20 s deadline.
A compiled shell probe keeps a 20 s deadline.
A failed source check reports its error before a request.
These are sequential samples on one Linux host.
Comparison distances use a hash lookup.
Function lookup uses an index by module and name.
Maps use a balanced tree.
Record access reads only selected fields.
Source-offset lookup avoids a tuple allocation.
Completed values avoid temporary expressions and environments.
The type-checker and CLI campaigns stay on the evaluator.
The code-generation idle timeline differs from the compiled timeline.
That campaign runs compiled.
They do not prove evaluator parity.
View signal dumps write constructor kind and arguments.
A function, signal, text value, image, or theme argument stays a handle.
These dumps do not describe pixels.

**Proof.** Replay selected UI and IO witnesses compiled. Keep the existing campaign parity checks. Optimize demonstrated costs without reducing evidence. Semantic timeline alignment stays later.

### 3. Mobile on real devices

**Unproven.** JNI/ObjC embedding, touch, soft-keyboard text input, and platform HTTP on hardware. Hardware runs need provisioning. Simulator and emulator proofs do not close this gap.

**Proof.** Run Counter on one device with `scuzz package` and the platform toolchain.

The local iOS loop targets arm64 simulators on iOS 16 or later. Physical-device signing and release distribution remain open. iOS and Android support Net HTTP clients with platform certificate trust and permit local-network HTTP. Hosted iOS simulator checks cover HTTP requests, streamed downloads, cancellation, certificate trust, and reactive network UI. Native JNI HttpURLConnection checks cover Android HTTP requests, streamed downloads, headers, redirect refusal, cancellation, certificate trust, and local-network manifest rules; physical-device HTTP checks remain open. Net HTTP servers remain host-only.

## Known gaps

### UI framework capability

Real device checks for responsive layouts remain open.
Real device checks for virtual lists remain open.
Real mobile device bitmap checks remain open.
Image color profiles, orientation metadata, and animated formats remain open.
Browser accessibility and real screen-reader checks remain incomplete.
Android exposes virtual controls to platform accessibility tools.
The shared runtime supplies owned semantic snapshots and validates actions against current visible controls.
Headless records and replays accessibility actions by semantic position.
A finite Android emulator proof checks 100 repeated-label controls, text editing, UTF-16 selection, range actions, modal exclusion, and stale actions after replacement.
Android service checks cover virtual input focus, cleared focus, and native Backspace over a selected emoji.
Android emulator checks cover initial focus events for new dialog controls.
Android emulator checks compare scaled and clipped semantic bounds with visible screenshot pixels.
Hover-event routing passes with Android exploration mode enabled.
Raw touchscreen conversion and real screen-reader checks remain open.
Android records accessibility actions, viewport changes, and lifecycle input.
A finite emulator proof replays that record in Headless.
Named Signals, field text, byte selection offsets, and the semantic tree agree.
Linux Desktop exposes semantic controls over AT-SPI2 D-Bus.
Private D-Bus checks replay recorded Linux Desktop accessibility actions in Headless.
macOS, iOS, and real screen-reader checks remain open.
Keyboard checks cover a form, named radio groups, manual tabs, nested dialogs, named range sliders, and editors.
Range checks cover signed 64-bit bounds, stepped values, pointer input, and browser accessibility data.
Physical-device and real screen-reader checks for sliders remain open.
Named progress checks cover live values, range limits, hidden indicators, dialogs, and input exclusion.
Native checks cover signed 64-bit limits and escaped names.
Physical-device and real screen-reader checks for progress indicators remain open.
Busy progress checks cover a named indicator with no numeric value, a hidden indicator, and replacement by a clamped percentage or by removal.
Split-pane checks cover keys, collapse, restore, retained state, and named browser separators.
Physical-device and real screen-reader checks for split panes remain open.
Dialog checks cover initial focus, focus return, removed openers, and empty dialogs.
Browser checks cover named modal groups and background exclusion.
Pointer checks cover card surfaces, scroll boundaries, hover, secondary input, and cancelled gestures.
Shared runtime checks cover repeated labels and 100 focus targets.
Segmented choice checks cover names, equal widths, keys, repeated labels, and browser radio states.
Empty, single, and 100-choice groups have shared runtime checks.
Physical-device and real screen-reader checks for segmented choices remain open.
Select checks cover pending input, commit, cancel, type-ahead, dialogs, and bounded popup rows.
Type-ahead uses the Unicode full case fold. The fold uses common and full mappings and excludes Turkic mappings.
Native checks cover empty, invalid, repeated, and 1000-option lists.
Browser checks cover combobox relations, active options, keys, wheel input, touch input, and viewport changes.
Physical-device and real screen-reader checks for select controls remain open.
Reactive option checks cover replacement, empty lists, recovery, retained fields, and stale pointer input.
An editable select commits typed text that matches no option.
A matching option commits that option.
Cancel drops the pending text.
Compiled UI corpus replay under ASan covers Headless with portable software paint.
Prebuilt Skia and GPU backends remain uninstrumented.
Expansion checks cover header input, body conditions, nested fields, focus return, and linked browser regions.
Physical-device and real screen-reader checks for expansion controls remain open.
Tooltip checks cover focus, hover, popup input, Escape, composition, clipping, themes, and browser descriptions.
Native and evaluator checks compare exact visibility, timelines, and claims.
Physical-device and real screen-reader checks for tooltips remain open.
Composite keyboard checks cover `View.tabs`, `View.indexBook`, `View.focusGroup`, modal `View.overlay` focus traps, and focus return.
Physical-device and real screen-reader checks for composite controls remain open.
Inline action checks cover wrapped fragments, Int keys, callbacks, focus, source copying, and browser button order.
Physical-device and real screen-reader checks for inline actions remain open.
Default native Skia checks cover kerning, ligatures, combining accents, Arabic joining, and mixed-direction lines.
Source cluster checks cover wrapping and ellipsis. Field checks cover shaped carets and pointer positions.
Same-font span checks cover kerning, ligatures, Arabic joining, combining marks, and fallback clusters.
Native paint checks compare 25 style and source-cluster cases with unsplit text.
24 native and browser cases check Arabic joining across font and size changes.
They include direction controls, isolates, transparent marks, line breaks, and ellipsis.
Empty isolates also block joining.
Browser checks cover joined source ranges, colored glyphs, copying, wrapped-action selection, and retained focus.
Pinned Noto fonts supply native and browser fallback for Arabic, Devanagari, Thai, and Simplified Chinese.
Finite checks cover source clusters, mark bounds, CJK field positions, and composition.
Browser checks cover delayed font loading, retained focus, source copying, and font advances.
The CJK font download uses 17.8 MB before compression. Smaller font delivery remains open.
Color emoji, author-supplied fonts, and locale-specific CJK forms remain open.
Native and browser field checks cover leading and trailing bidi caret affinity for paint, pointer input, and visual arrow movement.
Other contextual scripts and mark placement across font changes remain open.
Native software and OpenGL use the shared native shaper and clipped glyph coverage rows.
Their monospace paint uses pinned DejaVu Sans Mono glyph outlines.
Monospace metrics scale without pixel rounding.
Unicode editor checks cover pointer input, arrow movement, insertion, and source byte offsets at two scales.
They pass for software, OpenGL, Skia, ASan, and UBSan.
Monospace fallback faces remain open.
Paint checks cover proportional advances, source clusters, styles, paragraph ranges, and large zoom values.
Full runtime checks pass for all three native renderers. Android arm64 and x86_64 builds pass.
ASan and UBSan checks pass for the portable shaper and glyph raster path.
168 script, size, and style cases compare widths, carets, clusters, and glyph outlines with Skia.
They include proportional and monospace spans at fractional font sizes.
The glyph reference uses unhinted Skia with subpixel positions.
Text advance and glyph placement defects fail these checks.
Current UI checks pass for software, OpenGL, Skia, ASan, and UBSan.
Browser shaping checks pass in all five configurations.
Current text and control checks pass in all five configurations. Package CI passes.
Android API 36 emulator checks cover text changes, typing after a combining mark,
keyboard viewport changes, button input, and retained state after resume.
The emulator uses x86_64, four cores, and 4 GB of memory.
Monospace application checks also cover counter input, typing, keyboard viewport changes, and resume.
Software and OpenGL application snapshots have a maximum channel delta of 1.
Software and OpenGL replay produce exact native and evaluator timelines and claims.
The OpenGL campaign completes within the probe limits with Mesa worker threads disabled.
Default-renderer replay and clean Headless UI checks pass.
Package CI and the rebuilt CLI manual checks pass.
Hosted macOS and arm64 iOS simulator checks cover native startup, network UI, source reload, state retention, keyboard viewport changes, and shutdown.
Real-device styled text checks remain open.
Opacity transitions use the shared pump clock and retain input state.
Renderer checks cover overlap, nested layers, clips, transparency, and GPU orientation.
Runtime checks cover retargeting, hidden cancellation, pause, reduction, and recorded pumps.
Size transitions use the shared pump clock and retain child state.
Native and browser checks cover exact steps, retargeting, clipping, input, reduction, and zero size.
Native and evaluator replays compare exact timelines and claims.
Content-size transitions measure the child with incoming constraints and keep fractional dimensions.
Native checks cover wrapped text, constraints, exact steps, clipping, and retained input.
Browser checks cover pixels, following content, retargeting, hidden cancellation, reduction, and input state.
Native and evaluator replays compare exact content-size timelines and claims.
Position transitions use the shared pump clock and current child layout.
Native checks cover exact steps, both axes, clipped parents, source limits, and retained selection.
Browser checks cover moving control bounds, old and current pointer locations, hidden cancellation, and reduction.
Browser range checks keep signed 64-bit source values while display clamps the coordinates.
Native and evaluator replays compare exact position timelines, claims, and control bounds.
Scale transitions use the shared pump clock and keep layout and text wrapping unchanged.
Native and browser checks cover nested scales, clips, glyphs, source limits, and displayed input bounds.
Zero scale excludes paint, input, focus, and accessibility. Child state remains available.
Browser checks compare glyph coverage with a separate Canvas reference at six scales.
Native and evaluator replays compare exact scale timelines, claims, and control bounds.
Rotation transitions use the shared pump clock and keep layout and text wrapping unchanged.
Native and browser checks cover nested rotations, clips, glyphs, source limits, and displayed input bounds.
Native and evaluator replays compare exact rotation timelines, claims, and control bounds.
Real-device rotation checks remain open.
Linux Desktop reads the Settings portal motion preference and receives live changes.
A private bus check covers initial values, invalid signals, foreign senders, stale replies, and service restart.
Recordings include the initial session preference before live input.
Shared runtime checks compare 400 Desktop and Mobile event recordings with Headless replay across five transition types.
They check retained input, field selection, and the forced native setting.
Additional checks cover pause, reduction, View replacement, and resume.
The shared runtime checks and private portal check pass under ASan and UBSan.
Native and evaluator replays compare session motion preferences and recordings across six transition types.
Android reads the animation setting before application startup and observes live changes.
Android emulator checks cover initial preferences, live changes, visible input, resume, and restart.
The Android viewport excludes the system bars and display cutout.
Android emulator checks cover keyboard insets, typing, dismissal, reopening, and retained text.
Apple preference sources read the initial setting and observe native notifications.
Hosted SDK checks cover both sources with forced preference values and native notification delivery.
Real operating-system preference changes remain unverified on Apple platforms.
Real-device motion checks remain open.
Operating-system theme selection and real-device theme checks remain open.
The layered UI language in [`philosophy.md`](philosophy.md#ui-design-language) is not yet the painted default.

Use the UI work order in `vision.md`.
Prove each capability with an application, shared input, and exact native and evaluator replay.
Keep these gaps open until the corresponding runtime behavior and platform checks pass.

### Device sync

Peer networking stays later.
A later OS slice can reuse local Wi-Fi pairing, a bearer token, an idempotent FIFO outbox, and a native mobile client.
Physical phone Wi-Fi checks stay open until that slice ships.
Do not keep the IDE card feed, swipe review, or steer queue as product gaps.

### Verification scope and application correctness

- **Input boundaries.** The `Json.decode` rules live in [`philosophy.md`](philosophy.md#kernel-dialect).
These cases stay open.
`Option` of another list stays open.
A map of a map stays open.
Integer keys stay open.
A record field whose type is a set stays open.
Other sets stay open.
A record may name itself through a field whose type is a list of that record.
A direct field of that record stays open.
An enum may name itself through one case field whose type is a list of that enum.
A direct field of that enum stays open.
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
`Json.field` omits the field name.
Verification assumptions do not validate live input.
The checker rejects an erased check that is the only guard of external input in live code.
A direct `.require`, a `map` or `flatMap`, and an irrefutable `match` are that guard.
An indirect flow across separate functions or mutable state can bypass a local guard.
An `if` or `match` that selects the input source can bypass a local guard.
A private record whose fields are Int or String is constructed only in a function that returns Result for that record.
A copy outside that function can replace a field only from the same field of an existing value.
The Result function checks the input.
The checker does not prove that check.
A Bool field stays open.
A public record stays open.
- **Failure handling.** A bound resource must use a contained Result.
Resource.use counts only when its function uses the payload.
A call that produces a Result and drops that Result is a discard.
The same rule covers a Resource that carries a Result.
The call can sit inside for, if, a lambda, or another call.
A call that returns the Result keeps that Result.
A call that stores the Result in an existing queue, signal, or reference keeps that Result.
An IO value that carries a Result and is bound with = is a discard.
A function call does not prove that the receiver handles the error.
Keep expected errors explicit through input and effect boundaries.
- **Behavior rules.** Make rules about state, effects, cancellation, duplicate requests, and recovery easy to express and diagnose. Check relationships between executions without a second app implementation. Cover interrupted writes and recovery. Keep concurrent race windows explicit.
- **Mutation attribution.** Surviving mutants emit structured records in `summary.json` and `scuzz fuzz --message-format=json`. Each survivor record reports its site index, mutation kind, file, 1-based line and column span, diverged workloads, and passing claims. Human output reports the exact `file:line:column` span, enclosing symbol, mutation kind, diverged workloads, and passing claims. Reports list `incomplete_sites` and `excluded_sites` explicitly and preserve survivor attribution across cached `.scuzz/mutate.results` reuse and both execution engines. Equivalent mutants that change observable intermediates without violating user intent still need human or claim review.
- **Reference models.** Deferred. A model is optional. It is not the default verification path.

### Formal verification

Formal methods stay optional experiments.
The default application check is `scuzz fuzz`.
Cutting the current experiment is allowed.
Do not keep a formal-method proposal list as current work.
Solver dependencies stay out of the default toolchain.

### Browser

Full web accessibility stays open.
The page uses one browser thread.
Worker threads stay out.
A second UI runtime stays out.
A browser cannot send a datagram.

### Supporting compiler work

- **Compile time.** `scuzz check examples/compiler` takes 4.63 s in one sample. The CLI SHA-256 is `4bf1aeddc4148d4db8c674bffc2503bb70cd5405227483fcf1d896ba77d55c73`. CLI corpus replay and PR checks run at the same time. `scuzz build --full examples/tyck` takes about 16 s in one sample. Refresh these measurements after compile-time changes. Reduce demonstrated checker or LLVM emission costs only when they block the OS or a required proof.
- **Standard kits.** OS threads remain missing. Add kit work only when it blocks an ordinary program or the OS.

### Local model evidence

Inkling 2 Mini is the pinned local model. Execution of this catalog on macOS ARM64 Metal and on Linux Vulkan remains unverified. These finite cases do not prove sustained useful generation. GPU detection and CPU fallback need further host proof. Peak memory remains unknown. Larger source scopes can exceed the fixed context. Controlled replies do not prove usefulness.

**Proof.** Run the pinned backend on each supported host. Measure peak memory and useful output for the fixed catalog. Use real weights and the OS chat and tool path. Report unavailable hosts separately. Do not expand the catalog or claim quality from model size.

**Measurement.** Peak memory for the current catalog remains unverified. The pinned revision, quant files, and artifact digests live in the generation package that `examples/os` uses. The process budgets are 12 GiB, 18 GiB, 24 GiB, and 32 GiB. Linux enforces the selected budget as a virtual memory limit. One OS session does not establish sustained usefulness.

## Cuts and later work

Do not add user FFI, `extern`, plugins, library publishing, git or registry dependencies, or `scuzz add`. Do not start a provider framework, remote generator service, telemetry, or model training. Limits and exclusions for the current arc live in `vision.md`.

Generated setup inputs. Multiple named scenarios and campaign selection. Session event journal and live time ops. Stable scroll keys. Windows desktop. OS IME candidate windows. macOS release packaging in default CI. Developer ID signing and notarization. Full web accessibility. Real phone and screen-reader checks. Multiple UI factories in host hot reload. General model browsing. Metal and Vulkan performance measurements. Gated-model login. Model conversion. Automatic oracle mining. Semantic timeline alignment. Divergence attribution to source defs. Pixel previews. Emit scalar fallbacks. Device sync. Host-command detection.
