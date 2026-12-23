# Next slice

Apply widget polish on the shared paint path.
Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.

## Goal

Paint Scuzz Style widgets on the shared path.
Use the layered theme, Inter Variable, and vector icons.
Then refresh the OS and Studio.

## Work

1. Apply hover, button variants, and ease-out on the shared paint path.
2. Keep Headless as a peer runtime.
3. Keep structural dumps.

## Proof

Rebuild the product CLI with `./scripts/bootstrap.sh`.
Run Headless checks for the changed paint path.
Confirm that `examples/os` still runs on Headless.

## Later slices

1. Refresh `examples/os` and `examples/studio` after the widgets paint.
2. Unify OS chat and tools. Keep more than one saved tool.

Host-command detection stays later.
Device sync stays later.
