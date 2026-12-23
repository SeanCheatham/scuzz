# Next slice

Clean dead repository paths.
Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.

## Goal

Remove dead `crates/cli`, dead `crates/compiler`, empty `src/`, and leftover doc sprawl.
Keep the product compiler in `examples/compiler` and the product CLI in `examples/cli`.

## Work

1. Delete dead `crates/cli`, dead `crates/compiler`, and empty `src/`.
2. Remove leftover doc sprawl that does not match the tree.
3. Update remaining docs so they match the tree.

## Proof

Rebuild the product CLI with `./scripts/bootstrap.sh`.
Run `./scripts/ci.sh pr`.
Confirm that the product compiler and CLI still check.

## Later slices

1. Apply the layered UI language on the shared paint path.
2. Unify OS chat and tools. Keep more than one saved tool.

Host-command detection stays later.
Device sync stays later.
