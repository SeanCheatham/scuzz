# Next slice

Refresh `examples/os` and `examples/studio` as the visual reference.
Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.

## Goal

Paint the OS and Studio with the shared widget chrome.
Keep Headless as a peer runtime.
Keep structural dumps.

## Work

1. Refresh `examples/os` and `examples/studio` after the widgets paint.
2. Keep Headless as a peer runtime.
3. Keep structural dumps.

## Proof

Rebuild the product CLI with `./scripts/bootstrap.sh`.
Run Headless checks for the OS and Studio.
Confirm that `examples/os` still runs on Headless.

## Later slices

1. Unify OS chat and tools. Keep more than one saved tool.

Host-command detection stays later.
Device sync stays later.
