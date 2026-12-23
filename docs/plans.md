# Next slice

Apply theme, variable font, vector icons, and optical centering.
Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.

## Goal

Paint Scuzz Style on the shared path.
Use the `sk_capi` rounded-rect primitives.
Apply theme, fonts, and icons next.
Then apply widgets.
Then refresh the OS and Studio.

## Work

1. Apply the layered theme on the shared paint path.
2. Use a variable font with real weights.
3. Draw vector icons on the path primitives.
4. Center icons and labels on the optical center.

## Proof

Rebuild the product CLI with `./scripts/bootstrap.sh`.
Run Headless checks for the changed paint path.
Confirm that `examples/os` still runs on Headless.

## Later slices

1. Apply the widgets to the same paint path.
2. Refresh `examples/os` and `examples/studio` after the widgets paint.
3. Unify OS chat and tools. Keep more than one saved tool.

Host-command detection stays later.
Device sync stays later.
