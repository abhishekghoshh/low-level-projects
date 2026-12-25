---
name: sync-docs-links
description: Sync the root MkDocs docs symlinks and nav by running scripts/sync_docs.sh. Use whenever a new project is created, a project/docs directory is renamed or removed, or any **/docs/**/*.md file is added, removed, or renamed under c/, golang/, or rust/ — and whenever the user asks to update/sync doc links, refresh the MkDocs nav, or rebuild the docs site.
argument-hint: "[--check|--dry-run]"
disable-model-invocation: false
---

# Sync Docs Links (MkDocs symlinks + nav)

The root `docs/` directory is an MkDocs `docs_dir` made of **symlinks only**:
`docs/<lang>-<project> -> ../<lang>/<project>/docs` for every project under
`c/`, `golang/`, `rust/` that has a `docs/` directory. The real files live in
each project's own `**/docs/` (single source of truth — never copy content to
the root, never edit through the symlink target's mirror). `mkdocs.yml`'s
`nav:` block mirrors those symlinks. Both are maintained by one script:

```bash
./scripts/sync_docs.sh            # sync symlinks + regenerate nav
./scripts/sync_docs.sh --check    # verify only; exit 1 if out of sync
./scripts/sync_docs.sh --dry-run  # show what would change, write nothing
```

## When to run it (mandatory triggers)

Run the sync **automatically, without asking**, after any of these finish:

1. A new project directory is created under `c/`, `golang/`, or `rust/`
   (especially one with a `docs/` dir), or an existing project is renamed.
2. A `docs/*.md` file is **added, removed, or renamed** in any
   `c/**/docs`, `golang/**/docs`, or `rust/**/docs` (including
   `architecture.md`, which is special: it renders first in its section).
3. An H1 title in any `**/docs/*.md` changes (nav labels come from H1s).
4. The user says any of: "sync/update doc links", "refresh the nav",
   "rebuild docs", "add the new project to the site", "new project docs".

Do **not** run it for edits that only change a doc file's body text — the
symlink already points at the live file, so MkDocs picks the change up on
the next build with no sync needed.

## Procedure

1. Run `./scripts/sync_docs.sh` from the repo root. It discovers projects
   (`<lang>/<project>` dirs containing `docs/`), creates/repairs each
   `docs/<lang>-<project>` symlink, removes stale symlinks whose project
   vanished, regenerates the `nav:` block in `mkdocs.yml` (everything
   outside `nav:` is preserved), and verifies every link resolves.
   Bash 3.2-compatible (macOS `bash` 3.2 — no associative arrays, no
   `set -u` empty-array expansion); do not "modernize" it to bash-4-only
   constructs.
2. If the sync changed anything, re-run `./scripts/sync_docs.sh --check`
   and confirm it prints `OK: ... in sync` with exit 0. If it reports
   drift, fix the cause (missing `docs/` dir? H1 missing? real file where
   a symlink belongs — the script warns and leaves it; resolve manually,
   never overwrite) and sync again.
3. Report the outcome in one line to the user: projects synced, symlinks
   created/removed, nav updated or already current.
4. Only if the user asked to publish/rebuild: run `mkdocs build`
   (install deps from `requirements.txt` in a venv if `mkdocs` is absent;
   never install into the repo). The GitHub Actions workflow
   (`.github/workflows/ci.yml`) already runs `./scripts/sync_docs.sh`
   before `mkdocs gh-deploy`, so a push self-heals drift — but a local
   `--check` pass is still the cheapest commit-time guarantee.

## Edge cases the script already handles (don't re-implement by hand)

- **New project without `docs/`:** skipped silently. Add `docs/` (with at
  least `architecture.md`) and re-run.
- **Stale symlink cleanup:** only symlinks in root `docs/` are ever
  removed; real files (`index.md`) and asset dirs (`stylesheets/`,
  `javascripts/`) are never touched.
- **Real file where a symlink belongs:** warned and left alone.
- **Nav labels:** from each file's first H1, numeric prefixes stripped
  (`3. Function Reference` → `Function Reference`), `Architecture
  (comprehensive)` → `Architecture`. `architecture.md` sorts first in
  every project section; other pages follow filename order.
- **Windows:** symlinks need Developer Mode / `core.symlinks`; note it
  in the report if relevant, don't try to copy files as a workaround.

## Worked example

```text
$ ./scripts/sync_docs.sh --check
Discovered 6 project(s):
  c/http11_server  ->  docs/c-http11_server (../c/http11_server/docs)
  ...
OK: docs/ symlinks and mkdocs.yml nav are in sync (6 projects)
```

After adding `c/my_new_project/docs/architecture.md`:
`./scripts/sync_docs.sh` prints `create: docs/c-my_new_project -> ...`,
updates the C section of the nav, and `--check` passes.
