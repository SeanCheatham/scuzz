# Next slice

Apply the layered UI language on the shared paint path.
Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.

## Goal

Paint Scuzz Style as the default UI language.
Start with `sk_capi` primitives.
Then apply theme, fonts, and icons.
Then apply widgets.
Then refresh the OS and Studio.

## Work

1. Add the shared `sk_capi` primitives for rounded controls, hairline borders, shadows, hover, and gradients.
2. Apply theme, fonts, and vector icons on that paint path.
3. Apply the widgets to the same paint path.
4. Refresh `examples/os` and `examples/studio` after the widgets paint.

## Proof

Rebuild the product CLI with `./scripts/bootstrap.sh`.
Run Headless checks for the changed paint path.
Confirm that `examples/os` still runs on Headless.

## Later slices

1. Unify OS chat and tools. Keep more than one saved tool.

Host-command detection stays later.
Device sync stays later.
