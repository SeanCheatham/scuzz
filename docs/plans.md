# Next slice

Cut the formal-verification experiment.
Keep `scuzz fuzz` as the default application check.

## Goal

Remove the current formal-verification experiment from the product tree.
Keep solver tools out of the default host setup.
Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.

## Work

1. Delete `examples/proof`, the solver scripts, and the formal-verification host notes.
2. Remove formal-verification checks from CI.
3. Update `scuzz docs` and the remaining docs so they match the tree.

## Proof

Rebuild the product CLI with `./scripts/bootstrap.sh`.
Run `./scripts/ci.sh pr`.
Confirm that a missing proof package does not block `scuzz fuzz`.

## Later slices

1. Remove dead `crates/cli`, dead `crates/compiler`, empty `src/`, and leftover doc sprawl.
2. Apply the layered UI language on the shared paint path.
3. Unify OS chat and tools. Keep more than one saved tool.

Host-command detection stays later.
Device sync stays later.
