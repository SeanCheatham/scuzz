# Next slice

Cut the IDE, editor, and proposal-review stack.
Keep the OS chat, the core toolchain, and the generation catalog that the OS uses.

## Goal

Remove the project IDE as a product.
Keep `scuzz lsp`, `scuzz fuzz`, `scuzz diff`, Headless, and hot reload.
Keep `examples/os` able to generate one checked tool with the pinned local model.

## Work

1. Move the generation package that `examples/os` uses out of the editor tree.
   Point `examples/os` and `scuzz models` at that package.
2. Delete `examples/editor`, `examples/ide-mobile`, and `examples/ide-sync`.
3. Remove `scuzz ide`, `scuzz ide serve`, `scuzz ide crank`, and the IDE generation commands.
4. Remove IDE, mobile-review, and proposal-review checks from CI.
5. Update `scuzz docs` so the manual matches the remaining commands.
6. Keep the pairing, bearer-token, and outbox ideas in [`philosophy.md`](philosophy.md#device-sync).
   Do not keep the review deck or the mobile IDE client.

## Proof

Rebuild the product CLI with `./scripts/bootstrap.sh`.
Run `./scripts/ci.sh pr`.
Open `examples/os` on Headless.
Confirm that a missing IDE package does not block the OS chat or `scuzz models`.

## Later slices

1. Cut `examples/proof`, the solver scripts, and the formal-verification host notes.
2. Remove dead `crates/cli`, dead `crates/compiler`, empty `src/`, and leftover doc sprawl.
3. Apply the layered UI language on the shared paint path.
4. Unify OS chat and tools. Keep more than one saved tool.

Host-command detection stays later.
Device sync stays later.
