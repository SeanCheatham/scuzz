# Next slice: one local tool session

## Result

A user describes one small UI tool in `examples/os`.
The pinned local model generates one `src/Main.scuzz` file.
Scuzz repairs and checks the source.
The OS writes a candidate package under `.scuzz/os/tools/<id>/`.
A finite Headless run must paint the tool before the user can open it.
The user can try the tool on Desktop, accept it, reject it, or request one change.
A revision starts from the accepted source.
A failed generation, repair, check, or run preserves the accepted tool.

Local is the only tool generator in this slice.
Kimi remains available for chat.
The session owns at most one local inference process and one tool process.
The chat does not download model weights.

## Implementation

- [x] **Share the local inference owner.**
  Extract the setup in `Generate.chatReply` so chat and tool requests use the same `Generate.Process`.
  Reuse `holdChat`, `ready`, and `post`.
  Keep the pinned model catalog, cache checks, resource limits, and cancellation.
  Do not start a second inference process.

- [x] **Add one tool-generation path.**
  Add `examples/os/src/Tool.scuzz`.
  Pass the user request and a small valid starter through the existing `Repair.editTool` protocol.
  Return one JSON object with `summary` and `source`.
  Use `Repair.finish`, `Repair.report`, and the existing four-repair limit.
  Keep the request and response inside the existing model context and output limits.
  Add the `repair` path dependency to `examples/os/scuzz.toml`.

- [x] **Store candidates safely.**
  Give each candidate a generated identifier.
  Write only `scuzz.toml` and `src/Main.scuzz` beneath `.scuzz/os/tools/<id>/`.
  Use a fixed UI manifest with Desktop as the user runtime.
  Use Headless overrides for checks.
  Reject invalid source before package writes.
  Keep the accepted package unchanged until a replacement passes every gate.

- [x] **Run and own the tool.**
  Resolve the CLI through `SCUZZ`, then `SCUZZ_HOME/bin/scuzz`, then `scuzz` on PATH.
  Quote the executable and candidate paths.
  Run `scuzz check <candidate>` and a finite Headless `scuzz run --target headless --exec "" <candidate>`.
  Capture diagnostics and apply explicit deadlines.
  Enable Open only after both commands pass.
  Open spawns the tool on the host Desktop runtime.
  Close, session exit, and replacement stop and collect the owned child.
  A launch or runtime failure preserves the accepted package.

- [x] **Add explicit session controls.**
  Add Create tool, Open, Accept, Reject, Close, and Revise tool states.
  Create uses the current draft as the tool request.
  Revise uses the current draft and the accepted source.
  Show the summary, current state, and bounded diagnostics.
  Show the existing model-download instruction when the local model is absent.
  Keep ordinary chat behavior separate from these actions.

## Proof

- [x] Add canned valid, invalid, and repaired tool replies.
  Extend `examples/os/chat.scuzz_verify` and its corpus for creation, failed creation, acceptance, rejection, revision, and preservation of the accepted tool.
  Keep live model and subprocess execution outside hermetic UI probes.

- [x] Run the focused checks:
  `scuzz run examples/repair`
  `scuzz check examples/os`
  `scuzz fuzz --iterations 0 examples/os`
  `SCUZZ_OS_TOOL_PROOF=1 scuzz run --target headless --exec "" examples/os`
  The live proof checks and runs a generated fixture on Headless.

- [x] Run one real local-model session.
  Create a small habit tracker.
  Open it and add one item.
  Request one visible behavior change.
  Record elapsed time, repair count, generation failures, acceptance, and whether the revised tool remains useful.
  Record model, backend, and device identities.

- [x] Update `AGENTS.md`, `philosophy.md`, `compatibility.md`, `gaps.md`, `vision.md`, and the manual to match shipped behavior.
- [x] Rebuild with `./scripts/bootstrap.sh`.
- [ ] Run the required CI slices.
  macOS ARM64 stops at the `examples/shaping` pointer replay with status 133. The delayed-evidence fuzz control also rejects immediately instead of reaching its expected deadline. The causes are not confirmed.
  Remove this plan when the complete session passes.

## Later work

Tool data migration, multiple tools, shared data, host-command detection, and peer networking stay later.
