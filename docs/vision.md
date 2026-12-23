# Scuzz vision

Open work and implementation order. Design locks: [`philosophy.md`](philosophy.md). Ranked gaps: [`gaps.md`](gaps.md). Platforms and toolchain: [`compatibility.md`](compatibility.md). Next slice and later tune work: [`optimization.md`](optimization.md).

Edit this file when the order changes. Remove completed work. Keep only the next slice in `plans.md`.

## Product direction

Scuzz is one language and one OS application.
Agents write the language.
The OS generates tools and experiences in Scuzz for a human user.
The user and the OS create each tool together.
The user directs the job, tries the result, and accepts or refuses the behavior.
The first OS interface is a chat window.
The interface can change.
A local model is the default generator.
Chat Settings can select Kimi with a session API key.
An empty Settings key uses `KIMI_API_KEY` from the process environment.
Install the OS on a machine that can run that model.
A detected host command can run headlessly only when its provider's terms permit that use.
Peer-to-peer networking is later.
The main network use is encrypted sync across one user's devices.
Users can also chat with other users, share Scuzz programs, and share selected data.
Locks: [`philosophy.md`](philosophy.md#os).

The chat window is `examples/os`.
CI checks that package, runs it on Headless, and replays its corpus.
It keeps messages on Headless and Desktop.
The macOS window can enter full screen.
Enter sends the current message.
The pinned local model is the default provider.
The session does not download model weights by itself.
The Tools screen creates one single-file UI tool with the pinned local model.
Scuzz checks and runs each candidate on Headless before Open becomes available.
The user can open, accept, reject, or revise the tool.
The real local-model proof covers creation, use, and revision of one checked tool.
A live session restores the accepted tool and its Store data.
Hold host-command detection.
Start the peer network after the host-command path works.
Device sync can reuse local Wi-Fi pairing, a bearer token, an idempotent outbox, and a native mobile client.
Do not keep the IDE review deck for that sync path.
Locks: [`philosophy.md`](philosophy.md#device-sync).

Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.
Cut the project IDE, the proposal-review stack, and the mobile IDE client.
Cut the formal-verification experiment.
Focus remaining work on the OS and the core toolchain.

## Open: useful development

One idle type-checker probe on the evaluator takes 1041 seconds on Linux 6.12. The empty-script evaluator deadline is 1250 seconds. A drive or UI script probe keeps a 20-second deadline. A compiled shell probe keeps a 20-second deadline. Startup keeps a 30-second deadline. Detail: [`optimization.md`](optimization.md#type-checker-evaluation-cost).

The checker rejects an erased check that is the only guard of external input in live code. A direct `.require`, a `map` or `flatMap`, and an irrefutable `match` are that guard. Validate the input with `if`, `match`, or `Result`. An indirect flow across separate functions or mutable state can bypass a local guard. An `if` or `match` that selects the input source can bypass a local guard. `Json.decode` stays at its current cases. A `Stream.grouped` or `Stream.sliding` element count that does not fit in a signed 64-bit integer uses the maximum positive Int.

## UI framework capability

Improve shared UI capabilities for web, desktop, and mobile applications.
Headless remains a required peer for layout, input, and verification.

Select work from these application needs:

1. Expose shared semantics to native screen readers.
   Check Android raw touch exploration and real screen-reader behavior.
   Add iOS and Desktop screen-reader bridges.
   Add editable option search when an application needs it.
2. Add wider font coverage and other contextual scripts across font changes.
3. Apply the layered UI language in [`philosophy.md`](philosophy.md#ui-design-language).
   Use rounded controls, hairline borders, subtle shadows, hover, gradients, vector icons, and real font weights.
   Use deterministic ease-out motion on the pump clock.

Use working applications to check each capability.
Check native and evaluator behavior with the same inputs.
Keep browser, mobile, and assistive technology proof limits explicit.
The complete framework goal needs more than one layout constructor.

## Language and verification guarantees

Start further language work after the OS path is the product focus.
Prioritize application correctness.
The seven correctness topics are at their current gates.
Select a further slice from a ranked gap.
Use `Result` for external input errors. Keep domain validation active in live code.
Verification assumptions do not validate live input.

Keep one compiler, one verification command, and the existing simulation runtime.
Preserve exact evaluator and native replay, probe deadlines, claims, corpus entries, and search scope.
General compiler speed work needs a demonstrated application or proof blocker.
Reference models remain optional. They are not the default verification path.
Formal methods remain optional experiments. They are not current work.

### Improvement work order

These seven topics record the current correctness gates.
Complete one slice before starting the next slice.

1. Prevent invalid states. Use enums and validated domain types. A bound resource must use a contained Result. A private record whose fields are Int or String is a validated domain type when the module returns Result for that record. Construct it only in a function that returns that Result. Copy a field outside that function only from the same field of an existing value. A call that produces a Result and drops that Result is a discard. The same rule covers a Resource that carries a Result. The call can sit inside for, if, a lambda, or another call. A call that returns the Result keeps that Result. A call that stores the Result in an existing queue, signal, or reference keeps that Result. An IO value that carries a Result and is bound with = is a discard. A Result constructor does not prove its check. A Bool field stays open. A public record stays open. A function call does not prove that its receiver handles the error.
2. Keep input validation active. The checker rejects an erased check that is the only guard of external input in live code. A direct `.require`, a `map` or `flatMap`, and an irrefutable `match` are that guard. Validate the input with `if`, `match`, or `Result`. An indirect flow across separate functions or mutable state can bypass a local guard. An `if` or `match` that selects the input source can bypass a local guard. Extend typed decoding only for a demonstrated input need. A `Stream.grouped` or `Stream.sliding` element count that does not fit in a signed 64-bit integer uses the maximum positive Int.
3. Establish claim reach. Separate claim execution, trigger reach, and verdicts. Require relevant workloads for conditional and absence rules.
4. Examine rule strength with mutation.
Survivor records report the source span, mutation kind, diverged workloads, and passing claims.
Reports separate invalid, excluded, incomplete, and inert mutations, and list incomplete and excluded site indices.
Infrastructure failures do not count as detected defects.
Equivalent-mutant detection beyond timeline comparison remains open.
5. Exercise failure and recovery. Cover cancellation, timeout, duplicate requests, interrupted writes, and recovery. Check safety, bounded progress, and relations between executions.
6. Improve tool evidence. Separate passed, failed, incomplete, and unguarded results. Failure records report the source span, rule kind, rule name, failing workload, replay path, and shrunken witness events. Retain small replay workloads and full input identities. Use the same project checks in the language server and CLI.
7. Check compiler and runtime behavior independently.
Generated compiler checks compare evaluator results with an independent model for matches, closures, records, traits, nested interpolation, copy, or-patterns, and both module orders.
Extend native replay.
A View-valued list signal dump writes each View as its constructor kind and arguments.
A Headless proof compares native and evaluator timelines and claims for that graph.
Use independent expected results.
Run undefined behavior checks on the C runtime.
Keep live platform proof limits explicit.

For each topic, inspect existing behavior before changing it. Preserve working guarantees. Record the exact scope of each proof. Finite campaigns do not prove all programs correct.

Recovery and Undo checks cover external writes under the stated ownership limits.
Select further relation checks from demonstrated application gaps.
Keep concurrent race windows and wider incomplete scopes explicit.
Keep formal methods optional. Do not keep a formal-method proposal list as current work.

## Remaining slices

The next implementation slice is in [`plans.md`](plans.md).
Run the remaining slices in this order:

1. Cut the IDE, editor, and proposal-review stack. Move the generation catalog that the OS uses.
2. Cut the formal-verification experiment.
3. Clean dead repository paths.
4. Apply the layered UI language.
5. Unify OS chat and tools. Keep more than one saved tool.

Host-command detection stays later.
Peer networking stays after that local path works.
A later device-sync slice can reuse the kept pairing and outbox ideas.

## Active arc: OS tool generation

The chat window keeps messages.
Enter sends the current message.
The pinned local model is the default provider.
The session does not download model weights by itself.
The Tools screen creates one checked single-file UI tool.
A finite Headless run gates Open.
The user can open, accept, reject, or revise the tool.
A live session restores one accepted tool and its Store data.
Host-command detection stays later. The peer network stays later.
The first generation session is a local chat on a machine that can run a local model.
The user and the OS create one tool in that session.
The user tries the tool and continues from that result.
The tool is checked Scuzz.
A local model generates it.
Hold host-command detection.
Run a detected command only when its provider's terms permit headless use.
Keep the local model as the default.
Peer networking stays after that local path works.
Encrypt sync data before it leaves a device.
The main sync use is one user and several devices.
Later peer uses are chat between users, shared Scuzz programs, and selected data.
Do not add an unencrypted sync path, a hosted relay, a provider SDK, or a Scuzz-operated remote model service for this arc.
The direct Kimi chat provider uses the Settings key or `KIMI_API_KEY`.

## Execution boundary

The next slice cuts the IDE stack.
A Result constructor does not prove its check.
A Bool field stays open.
A public record stays open.
A function call does not prove that its receiver handles the error.
Keep unavailable external and human checks explicit.
Remove a completed slice from this file and from `gaps.md`.

Change compiler or runtime code for a language guarantee, a demonstrated application blocker, or a required shared OS operation.
Keep one clear implementation.
Do not rewrite the compiler for architecture alone.
Preserve the newest-release bootstrap constraints.
Do not reduce probe limits, skip claims, remove corpus entries, or bypass replay failures.

## Supporting work and exclusions

Compile time and evaluator parity support the OS and the toolchain.
The idle type-checker probe takes 1041 seconds.
The empty-script evaluator deadline is 1250 seconds.
Measure changes that affect compile time and parity.
Standard kits follow when an ordinary program or the OS needs them.
Ranked work: [`gaps.md`](gaps.md).

Do not start FFI, a registry, plugins, provider SDKs, a remote generator service, Tailscale or external relay tunnels, peer-to-peer sync, model training, physical-device packaging, or `*.scuzz_tune`.
Keep one pinned llama.cpp release and one model format.
Use Metal on Apple Silicon and Vulkan on Linux when a supported GPU is available.
Fall back to CPU inference when the platform backend or GPU is unavailable.
General Hub browsing, gated-model login, model conversion, and training stay later.
Do not add pixel preview infrastructure, semantic timeline alignment, social accounts, public feeds, ranking algorithms, or third-party gesture frameworks.
Keep keyboard and shared Headless input as peers.
Do not restore a project IDE.

## Risks

| Risk | Required control |
| --- | --- |
| A Kimi API key enters a session dump | Keep the Settings key in a hidden Signal. Use the environment value only for authentication. Redact field text and preedit |
| An unauthenticated peer on shared Wi-Fi calls a later sync server | Require a bearer pairing token and reject unauthorized requests before data access |
| A retried mobile outbox flushes an action twice | Key every sync action by client ID and return stored receipts idempotently |
| A write targets an outdated state | Require the expected state hash and return `stale` without changing data |
| A chat reply runs unchecked Scuzz | Check the program before the OS runs it |
| A host command sends data against its terms | Check the provider terms before launch. Skip the command when the terms do not permit headless use. Record the command and the decision |
| A host command replaces the local model without notice | Keep the local model as the default. Record which generator ran |
| Sync sends private data in the clear | Encrypt data before it leaves the device |
| Sync copies every local file | Share only selected data |
| A relay can read user data | Keep peer delivery inside the OS. Do not add a hosted relay for this arc |
| The chat window becomes the only interface | Keep the interface replaceable |
| Model setup expands into an inference platform | One pinned llama.cpp release, Metal and Vulkan device discovery, CPU fallback, one model, a pinned quant ladder, one format, and explicit setup limits |
| Model weights duplicate or damage another tool's cache | Reuse the Hugging Face hub cache. Verify size and SHA-256 before the snapshot link. Do not prune |
| A local model cannot generate useful Scuzz | Measure a small model through the same behavioral gates |
| A model consumes the target probe budget | Separate inference limits from correctness probe limits |
| Evaluator and emitted behavior differ | Shared witness replay; preserve parity failures |
| Structural dumps imply pixel fidelity | Label the view as recorded structure |
