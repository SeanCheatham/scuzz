# Guidance for coding agents

## Where things live

| Doc | Purpose |
| --- | --- |
| [`HUMANS.md`](HUMANS.md) | Human source of truth for product intent. Agents read it. Agents never edit it. |
| [`docs/philosophy.md`](docs/philosophy.md) | Product intent, design locks, language direction, and OS direction |
| [`docs/vision.md`](docs/vision.md) | Open work, the OS arc, and risks |
| [`docs/gaps.md`](docs/gaps.md) | Unknowns and known gaps, ranked by risk |
| `docs/plans.md` | Next short-term slice only, while a slice is in progress. Delete the file when the slice is done. Do not keep history. |
| [`docs/optimization.md`](docs/optimization.md) | Later empirical pre-optimization (`*.scuzz_tune`). Not current work. |
| [`docs/compatibility.md`](docs/compatibility.md) | Keep or cut vs Scala and effect libraries. Platforms. Toolchain. |
| `scuzz docs start` | App author path from install to run |
| [`docs/developer-environment.md`](docs/developer-environment.md) | Checkout host setup |
| `scuzz docs manifest` | Package manifest schema |
| [`README.md`](README.md) | Product pitch, install, one language example |
| [`VERSION`](VERSION) | Product version (`scuzz -V`). Cut a release with the GitHub `release` workflow. |

If a decision changes, edit `philosophy.md`. If the next-step order changes, edit `vision.md`. Keep both aligned with `HUMANS.md`.

## Keep the codebase small

Scuzz is a language, an OS application, a runtime, UI, and tooling. Keep a small subset. Ship vertical slices. The OS generates Scuzz with the user. A local model is the default generator. Do not add a second language. The chat window is `examples/os`. A sent message asks the pinned local model for a reply. Do not download model weights from the chat. The Tools screen creates one checked local tool session. A real local-model session passed. A live session restores the accepted tool and its Store data. Hold host-command detection. The peer network stays later. See `philosophy.md`.

- **No extra docs.** Do not add README, GUIDE, or ARCHITECTURE files per crate for completeness. A stub crate may have a short README that states its role. Put other docs in `docs/` or in code comments. Update existing files. Do not add sibling files.
- **No early abstraction.** Write one clear implementation for one caller. Add a seam only when a second backend needs it (Headless vs Desktop).
- **No ecosystem theater.** Do not add Maven, JVM, cats, or ZIO compatibility layers. Do not add unused dependency graphs. Do not copy Scala Native structure for familiarity.
- **Forwards only.** Do not keep backwards compatibility, migration shims, or legacy paths. Delete and rewrite call sites. Do not keep dual APIs.
- **Vertical slice over scaffolding.** Prefer a working hello or Counter path to empty module trees and placeholder APIs.
- **Headless first for UI.** Do not add Desktop-only UI behavior. Headless is a peer runtime. See `philosophy.md`.
- **One compiler.** The toolchain is Scuzz (`examples/cli`). Language proof is `examples/` that exercise the kernel. Product version lives in `VERSION`. Bootstrap fetches the newest GitHub `v*` release. See `philosophy.md`.
- **No agent- or tool-specific references.** Keep CI, docs, and code owned by the project. Do not tie them to a coding agent, a branch naming scheme, or a vendor workflow.
- **No history in the tree.** Write docs and comments in present tense. Do not keep phase diaries, landed changelogs, or references to removed paths.

## Writing

Write all docs, README files, and comments in ASD-STE100 Simplified Technical English.

- Use short sentences. Put one idea in each sentence.
- Use simple present tense. Use active voice. Use imperative for instructions.
- Do not use slang, filler, or history.
- Do not add files for completeness.

## Default workflow

1. Read `HUMANS.md` for product intent. Do not edit it.
2. Read `docs/philosophy.md` for locks, language direction, and the OS. Read `docs/vision.md` for open work and risks.
3. Add the smallest slice that proves the behavior (a test or `examples/` when it applies).
4. Update `philosophy.md` or `vision.md`. If `compatibility.md` owns the topic, update that file instead. App author prose lives in `scuzz docs`.

## Host checks

Read [`docs/developer-environment.md`](docs/developer-environment.md) for host packages, link settings, and proof commands.
Use `make` and `clang`. Rebuild the product CLI with `./scripts/bootstrap.sh`.
Use Headless for the default UI path. It needs no display server.
Do not start persistent application daemons.
Run CI slices with `./scripts/ci.sh`. The slices match `.github/workflows/ci.yml`.
