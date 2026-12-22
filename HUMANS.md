# Human-Written Notes

This file may be read by AI agents, but it must never be written, edited, or removed by AI agents. This file should be treated as a source-of-truth for everything else.

## Project Goals

- Scuzz is an all-in-one programming language and app/OS.
- Language
  - Intended to be written primarily by AI agents.
  - Includes headless mode, hot reload, and debugging tools, with a particular goal of aiding AI agents
  - Includes the compiler and tooling.
  - Heavily-opinionated. One way to do things (when practical). One formatter. One linter. One testing strategy.
  - "Batteries-included"; most use-cases should be supported out-of-the-box with the language and standard library, without a sprawl of ecosystem libraries.
  - Does not embrace classical unit testing or example-based testing. It prefers mutation, fuzzing, property-oriented, simulation, coverage, and determinism instead. These are all built into the language and tooling with first-class support.
    - Assertions are encoded directly in the main codebase. Separate simulation drivers activate various behaviors, and all invariants of the codebase must be satisfied under fuzzing via these drivers.
    - Developers also define temporal verifications in the form of a function `Timeline => Verdict`. Timeline is an algebra into the entire linear history of a fuzzing execution up to some terminal condition. A Verdict indicates if the Timeline is valid or invalid. The function is invoked after fuzzing along some branch of the multiverse.
    - The simulation mechanic should be hermetically sealed. Since all non-determinisms are captured through the effect system, any network effects beyond localhost should be rejected and error accordingly.
    - `scuzz fuzz --iterations <int>` is the primary entrypoint for testing. It runs the fuzzer with coverage and mutation mixed in, until a desired iteration budget is exhausted. Once exhausted, it outputs property evaluation and coverage results.
  - Leans on a strong compiler with rigid guardrails and constraints.
  - Heavily functional-oriented but isn't overly pedantic or academic; pragmatism matters heavily too.
  - Can compile itself.
- OS/App
  - Agentic platform which generates tools and experiences in Scuzz (the language) as-needed for its human user.
  - Initial interface is a chat window, but the interface evolves over time.
  - Tool/experience creation is interactive and collaborative with the user.
  - Primarily intended to be installed on a machine that can run local LLMs.
  - A local LLM is the default for everything. The App can also detect if the host has claude, codex, kimi, grok, agy, etc. installed and use those tools headlessly **where permitted by that provider's terms-of-service**
  - Long-term: P2P networking built-in
    - Main use-case: Users with multiple devices (laptop, phone, etc.) can synchronize them. Data is encrypted and transmitted over the P2P network.
    - Other use-cases:
      - Users can chat with other users
      - Users can share Scuzz programs
      - Users can share certain data
