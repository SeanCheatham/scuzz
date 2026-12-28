# Scuzz vision

Open work and implementation order.
Design locks: [`philosophy.md`](philosophy.md).
Ranked gaps: [`gaps.md`](gaps.md).
Platforms and toolchain: [`compatibility.md`](compatibility.md).
Later tune work: [`optimization.md`](optimization.md).

Edit this file when the order changes.
Remove completed work.
Keep only the next slice in `plans.md`.

## Product direction

Scuzz is one language and one OS application.
Agents write the language.
The OS generates tools and experiences in Scuzz for a human user.
The user and the OS create each tool together.
The first OS interface is a chat window.
The OS also has an Apps launcher page for launching and selecting saved tools without using chat. It tracks open windows per tool directory, prevents duplicate windows for the same directory, and closes one or all windows on request.
The interface can change.
A local model is the default generator.
Chat Settings can select Kimi for chat and tool generation with a session API key.
An empty Settings key uses `KIMI_API_KEY` from the process environment.
Install the OS on a machine that can run that model.
A detected host command can run headlessly only when its provider's terms permit that use.
Peer-to-peer networking is later.
Locks: [`philosophy.md`](philosophy.md#os).

The chat window is `examples/os`.
CI checks that package, runs it on Headless, proves tool restore, and replays its corpus.
Chat and tools share one workspace.
The pinned local model is the default provider.
The session does not download model weights by itself.
The chat session creates single-file UI tools with the pinned local model or with selected Kimi.
Scuzz checks and runs each candidate on Headless before Open becomes available.
The user can open, accept, reject, or revise a tool.
A live session restores every accepted tool and its Store data.
Hold host-command detection.
Start the peer network after the host-command path works.
Do not restore a project IDE.

Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.
Focus remaining work on the OS and the core toolchain.

## Open: useful development

An idle type-checker probe on the evaluator takes 1041 seconds on Linux 6.12 and exceeds the 1250-second deadline on CI runners.
Corpus replay slices run with `SCUZZ_FUZZ_ENGINE=compiled`.
A drive or UI script probe keeps a 20-second deadline.
A compiled shell probe keeps a 20-second deadline.
Startup keeps a 30-second deadline.
Detail: [`optimization.md`](optimization.md#type-checker-evaluation-cost).

The checker rejects an erased check that is the only guard of external input in live code.
Validate the input with `if`, `match`, or `Result`.
`Json.decode` stays at its current cases.

## UI framework capability

Improve shared UI capabilities for web, desktop, and mobile applications.
Headless remains a required peer for layout, input, and verification.

Select work from these application needs:

1. Expose shared semantics to native screen readers.
   Check Android raw touch exploration and real screen-reader behavior.
   Add iOS and Desktop screen-reader bridges.
2. Add wider font coverage and other contextual scripts across font changes.
3. Apply the layered UI language in [`philosophy.md`](philosophy.md#ui-design-language).
   `sk_capi` primitives are on the shared paint path.
   Theme, fonts, and icons are on the shared paint path.
   Widget chrome is on the shared paint path.
   The OS and Studio use that chrome.

Use working applications to check each capability.
Check native and evaluator behavior with the same inputs.
Keep browser, mobile, and assistive technology proof limits explicit.

## Language and verification guarantees

Start further language work after the OS path is the product focus.
Prioritize application correctness.
The seven correctness topics are at their current gates.
Select a further slice from a ranked gap.
Use `Result` for external input errors.
Keep domain validation active in live code.
Verification assumptions do not validate live input.

Keep one compiler, one verification command, and the existing simulation runtime.
Preserve exact evaluator and native replay, probe deadlines, claims, corpus entries, and search scope.
General compiler speed work needs a demonstrated application or proof blocker.
Reference models remain optional.

### Improvement work order

These seven topics record the current correctness gates.
Complete one slice before starting the next slice.

1. Prevent invalid states. Use enums and validated domain types.
2. Keep input validation active.
3. Establish claim reach.
4. Examine rule strength with mutation.
5. Exercise failure and recovery.
6. Improve tool evidence.
7. Check compiler and runtime behavior independently.

For each topic, inspect existing behavior before changing it.
Preserve working guarantees.
Record the exact scope of each proof.
Finite campaigns do not prove all programs correct.

## Remaining slices

Host-command detection stays later.
Peer networking stays after that local path works.
A later device-sync slice can reuse the kept pairing and outbox ideas.

## Active arc: OS tool generation

The chat window keeps messages.
Enter sends the current message.
Chat and tools share one workspace.
The pinned local model is the default provider.
The session does not download model weights by itself.
The chat session creates checked single-file UI tools.
Scuzz formats and checks each candidate and runs a state-checked Headless smoke gate before Open.
The user can open, accept, reject, revise, delete, or reset data for a tool, and undo the latest accepted revision.
A passing candidate shows its Headless snapshot image inside the Tools pane.
Tools can share workspace data across processes through `Store.getShared`, `Store.setShared`, and `Store.deleteShared` while private `Store` keys stay per-tool.
The Tools pane Shared workspace data card lets the user load and save one shared key by name without an external script. The OS backs up non-empty shared data before card save, import, or reset writes, and a confirmed Restore shared backup action replaces the whole shared object from that backup.
Kimi can generate multi-tab, JSON-record, shared-Store, and button-triggered HTTP GET tools from keyword-selected verified references.
Multi-app shared workspace flows are proven: independent generated tools write distinct shared JSON keys and a later tool discovers both from shared context to render combined summaries, and several tool windows can run side by side under one OS session.
A live session restores every accepted tool and its Store data, recent chat turns, and selected provider.
Host-command detection stays later.
The peer network stays later.
The first generation session is a local chat on a machine that can run a local model.
The user and the OS create tools in that session.
Each tool is checked Scuzz.
A local model generates it.
Hold host-command detection.
Keep the local model as the default.
Do not add an unencrypted sync path, a hosted relay, a provider SDK, or a Scuzz-operated remote model service for this arc.
The direct Kimi provider uses the Settings key or `KIMI_API_KEY` for chat and tool generation.

## Execution boundary

Hold host-command detection.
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
The idle type-checker probe exceeds 1250 seconds on CI runners.
Corpus replay slices run compiled with `SCUZZ_FUZZ_ENGINE=compiled`.
Measure changes that affect compile time and parity.
Standard kits follow when an ordinary program or the OS needs them.
Ranked work: [`gaps.md`](gaps.md).

Do not start FFI, a registry, plugins, provider SDKs, a remote generator service, Tailscale or external relay tunnels, peer-to-peer sync, model training, physical-device packaging, or `*.scuzz_tune`.
Keep one pinned llama.cpp release and one model format.
Use Metal on Apple Silicon and Vulkan on Linux when a supported GPU is available.
Fall back to CPU inference when the platform backend or GPU is unavailable.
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
| Evaluator and emitted behavior differ | Shared witness replay. Preserve parity failures |
| Structural dumps imply pixel fidelity | Label the view as recorded structure |
