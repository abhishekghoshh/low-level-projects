# PROMPT.md — reusable bootstrap template for a new workspace project

> Origin: this file was instantiated for `c/raft` (C23 Raft consensus engine). Copy it into a new `<language>/<project>/` directory, replace the bracketed project specifics, and follow section 9 of the workspace `AGENTS.md` (canonical rules) plus the per-language sections below. Delete this banner when instantiating.

## The project (fill in)

- **Name / one-liner:** [e.g. `raft` — C23 implementation of the Raft consensus protocol (Ongaro & Ousterhout) as a transport/storage-agnostic engine library]
- **Reference / inspiration:** [paper, RFC, or existing project the design follows]
- **Deliverable:** [library / CLI binary / server — and for ports: parity contract with the reference, e.g. "module-for-module port, byte-identical formats"]

## Non-negotiable structure

```text
<project>/
├── Makefile            # ONLY build description for C (`make` alone must work); wraps native tooling elsewhere
├── README.md           # TOC ONLY: title + linked list of docs/*.md
├── docs/               # 00-architecture.md first, then numbered topics; features/known-issues last
├── PROMPT.md           # this template, instantiated
├── .gitignore          # /build/ + scratch outputs
├── include/<project>.h # PUBLIC contract (C) / library surface (Rust lib.rs) / packages (Go)
├── src/                # one module per concern; entry point = wiring ONLY
│   ├── core/           # generic/reusable framework code (where the language layout calls for it)
│   └── <business>/     # domain-specific policy
├── tests/              # unit (one binary/test per module) + integration vs the real binary
└── build/              # gitignored artifacts
```

## Standing rules (summary — AGENTS.md is canonical)

1. Split by responsibility, never a monolith; entry point wires and registers only. Tests link everything except the entry point, so modules stay testable in isolation.
2. No third-party packages for the core mechanism the project exists to teach — build it from scratch; for supporting needs use the language's official package. The project's purpose decides the boundary.
3. Document everything: doc comment on every function/struct/header explaining *why*; docs cover signatures+internals, theory before pseudocode, contributor onboarding, test commands, build/release per platform (Windows/macOS/Linux incl. Ubuntu/Alpine), and a syscall/library inventory where relevant.
4. Tests are part of done: unit + integration all green, negative paths first-class, counts reported honestly. Known-answer vectors machine-verified, never hand-copied.
5. Determinism where it matters: byte-compare old vs new output before merging internal changes; format changes bump version constants loudly.
6. Errors are values with cleaned paths: partial outputs removed, resources freed on every path, no panics/aborts on user input.
7. Docs: one unwrapped line per paragraph/list item, never hard-wrapped; Mermaid diagrams; links verified.
8. Latest stable language version always (C23, current Go, current Rust edition) — pins updated everywhere when upgrading.

## Build & test ladder (adapt paths; all green before "done")

```sh
make clean && make        # zero warnings
make test-unit            # per-module unit binaries
make test                 # quick end-to-end smoke/round-trip
make test-full            # full integration vs the real binary
make stress-san           # ASan/UBSan stress/corruption harness (C)
make san vg perf-bin      # diagnostic variants — never mixed
```

## Docs topic order (adapt names/numbers, keep the sequence)

architecture → theory/spec → data structures → algorithm/protocol walkthrough → function reference → compilation & execution → example commands/API → test cases → memory/performance diagnostics → contributing → known issues (+ features last where the workspace does so).

## Project-specific decisions (fill in per project)

- [ ] Core-mechanism boundary: what is hand-built vs official package, and why (section 3 of AGENTS.md test).
- [ ] Wire/file-format parity requirements (ports) or determinism requirements (single impl).
- [ ] Concurrency/shutdown model; threading contract for callers.
- [ ] Known deliberate deviations from the reference, with rationale (feeds docs/09-known-issues.md).
