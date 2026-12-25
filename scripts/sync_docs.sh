#!/usr/bin/env bash
# sync_docs.sh — keep the root MkDocs site in sync with per-project docs.
#
# The real documentation lives in each project's own docs/ directory
# (c/<proj>/docs, golang/<proj>/docs, rust/<proj>/docs) — the single
# source of truth. The root docs/ directory contains ONLY symlinks
# into those directories (plus index.md), so MkDocs can publish one
# aggregated site without ever
# duplicating content.
#
# Run this after creating a new project, renaming one, or adding /
# removing / renaming a doc file under any **/docs directory. It will:
#
#   1. Discover every project: any immediate subdirectory of c/,
#      golang/, or rust/ that contains a docs/ directory.
#   2. Create or repair the root docs/<lang>-<project> symlink for
#      each discovered project (relative target ../<lang>/<project>/docs).
#      Remove stale symlinks whose project no longer exists (only
#      symlinks in root docs/ are ever removed — real files and the
#      stylesheets/ + javascripts/ asset dirs are never touched).
#   3. Regenerate the `nav:` block in mkdocs.yml from the discovered
#      projects and their *.md files (labels taken from each file's
#      first H1; filename order — docs are NN-<topic>.md numbered
#      files, so 00-architecture.md naturally sorts first).
#      Everything outside the nav block is left untouched.
#   4. Verify every symlink resolves.
#
# Usage:  ./scripts/sync_docs.sh [--check] [--dry-run]
#   --check    report only; exit 1 if symlinks/nav are out of sync
#   --dry-run  print what would change without changing anything
#
# Requires: bash 3.2+ (macOS-compatible: no associative arrays),
# standard utilities (ln, readlink, grep, sed, sort, awk), macOS/Linux.
# No Python or MkDocs needed for syncing (run `mkdocs build` separately
# to publish). NOTE: --check/--dry-run must not mutate anything; check
# mode delegates to dry-run logic when run from the skill.

set -eu
# pipefail is bash 4+; enable it when available (3.2 ignores gracefully)
set -o pipefail 2>/dev/null || true

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DOCS_DIR="${REPO_ROOT}/docs"
MKDOCS_YML="${REPO_ROOT}/mkdocs.yml"
LANGS="c golang rust"

CHECK_ONLY=0
DRY_RUN=0
for arg in "$@"; do
  case "$arg" in
    --check)   CHECK_ONLY=1 ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help) sed -n '2,33p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown argument: $arg (try --help)" >&2; exit 2 ;;
  esac
done
# --check implies no mutation: behave like --dry-run for writes.
if [ "$CHECK_ONLY" -eq 1 ]; then DRY_RUN=1; fi

say()  { printf '%s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }

# run CMD... — execute unless dry-run (still print the command).
run() {
  if [ "$DRY_RUN" -eq 1 ]; then
    printf '[dry-run] %s\n' "$*"
  else
    "$@"
  fi
}

# Language display label (bash 3.2: no associative arrays).
lang_label() {
  case "$1" in
    c)      echo "C" ;;
    golang) echo "Go" ;;
    rust)   echo "Rust" ;;
    *)      echo "$1" ;;
  esac
}

# Project display label for the nav.
project_label() {
  case "$1" in
    http11_server) echo "HTTP/1.1 Server" ;;
    huffzip)       echo "HuffZip" ;;
    *)             echo "$1" | sed 's/_/ /g' ;;
  esac
}

# ---------------------------------------------------------------------------
# 1. Discover projects: newline-separated "lang/project" lines.
# ---------------------------------------------------------------------------
PROJECTS=""
for lang in $LANGS; do
  lang_dir="${REPO_ROOT}/${lang}"
  [ -d "$lang_dir" ] || continue
  for proj_dir in "$lang_dir"/*/; do
    [ -d "$proj_dir" ] || continue
    # basename without trailing slash
    proj="$(basename "$proj_dir")"
    [ -d "${proj_dir}docs" ] || continue
    PROJECTS="${PROJECTS}${lang}/${proj}
"
  done
done
# Trim trailing newline handling by counting lines.
PROJECT_COUNT="$(printf '%s' "$PROJECTS" | grep -c . || true)"

if [ "$PROJECT_COUNT" -eq 0 ]; then
  echo "error: no projects with a docs/ directory found under c/, golang/, rust/" >&2
  exit 1
fi

say "Discovered ${PROJECT_COUNT} project(s):"
printf '%s' "$PROJECTS" | while IFS= read -r p; do
  [ -n "$p" ] || continue
  lang="${p%%/*}"; proj="${p##*/}"
  say "  ${p}  ->  docs/${lang}-${proj} (../${p}/docs)"
done

# Helpers over the PROJECTS list.
link_name_for() { echo "${1%%/*}-${1##*/}"; }
PROJECT_LINKS=""
printf '%s' "$PROJECTS" | while IFS= read -r p; do
  [ -n "$p" ] || continue
  printf '%s\n' "$(link_name_for "$p")"
done > "${TMPDIR:-/tmp}/sync_docs_links.$$"
[ -s "${TMPDIR:-/tmp}/sync_docs_links.$$" ] && PROJECT_LINKS="$(cat "${TMPDIR:-/tmp}/sync_docs_links.$$")"
rm -f "${TMPDIR:-/tmp}/sync_docs_links.$$"
is_discovered_link() {
  # $1 = basename; succeeds iff it equals a discovered project's link name.
  # Exact whole-line match (grep -x) — no pattern/substring surprises.
  printf '%s\n' "$PROJECT_LINKS" | grep -qxF "$1"
}

# H1 title of a markdown file (first "# ..." line), fallback: filename stem.
# Matches the committed mkdocs.yml label style: "Architecture (comprehensive)"
# is shortened to "Architecture", and a leading numeric prefix ("3. ") is
# stripped. Everything else is kept verbatim (incl. parentheticals).
h1_of() {
  local f="$1" title
  title="$(grep -m1 '^# ' "$f" 2>/dev/null | sed 's/^# //; s/[[:space:]]*$//')"
  if [ -z "$title" ]; then
    title="$(basename "$f" .md)"
  else
    title="$(printf '%s' "$title" | sed 's/^[0-9][0-9]*\. //; s/ (comprehensive)$//')"
  fi
  title="$(printf '%s' "$title" | sed 's/\\/\\\\/g; s/"/\\"/g')"
  printf '%s' "$title"
}

# ---------------------------------------------------------------------------
# 2. Sync root docs/ symlinks (create / repair / remove stale)
# ---------------------------------------------------------------------------
[ -d "$DOCS_DIR" ] || run mkdir -p "$DOCS_DIR"

changes=0
printf '%s' "$PROJECTS" | while IFS= read -r p; do
  [ -n "$p" ] || continue
  name="$(link_name_for "$p")"
  target="../${p}/docs"
  link="${DOCS_DIR}/${name}"

  if [ -L "$link" ]; then
    current="$(readlink "$link")"
    if [ "$current" = "$target" ]; then
      continue
    fi
    say "fix:    docs/${name} -> ${current}  (expected ${target})"
    run ln -sfn "$target" "$link"
    # count via a marker file (subshells can't mutate parent vars)
    printf 'x\n' >> "${TMPDIR:-/tmp}/sync_docs_changes.$$"
  elif [ -e "$link" ]; then
    warn "docs/${name} exists and is NOT a symlink — leaving it alone (resolve manually)"
  else
    say "create: docs/${name} -> ${target}"
    run ln -s "$target" "$link"
    printf 'x\n' >> "${TMPDIR:-/tmp}/sync_docs_changes.$$"
  fi
done
CHG_FILE="${TMPDIR:-/tmp}/sync_docs_changes.$$"
if [ -f "$CHG_FILE" ]; then changes="$(grep -c . "$CHG_FILE" || true)"; rm -f "$CHG_FILE"; fi

# Remove stale symlinks in root docs/ (symlinks only; real files and
# asset dirs are never touched).
for entry in "$DOCS_DIR"/*; do
  [ -e "$entry" ] || [ -L "$entry" ] || continue
  [ -L "$entry" ] || continue
  base="$(basename "$entry")"
  if ! is_discovered_link "$base"; then
    say "remove: docs/${base} (stale symlink -> $(readlink "$entry"))"
    run rm -f "$entry"
    changes=$((changes + 1))
  fi
done

# ---------------------------------------------------------------------------
# 3. Regenerate the nav: block in mkdocs.yml
# ---------------------------------------------------------------------------
build_nav_block() {
  printf 'nav:\n'
  printf '  - Home: index.md\n'
  for lang in $LANGS; do
    # does this language have any discovered project?
    lang_has=0
    printf '%s' "$PROJECTS" | while IFS= read -r p; do
      case "$p" in "${lang}/"*) printf 'yes\n' >> "${TMPDIR:-/tmp}/sync_docs_langfound.$$" ;; esac
    done
    if [ -f "${TMPDIR:-/tmp}/sync_docs_langfound.$$" ]; then lang_has=1; rm -f "${TMPDIR:-/tmp}/sync_docs_langfound.$$"; fi
    [ "$lang_has" -eq 1 ] || continue

    printf '\n'
    printf '  - %s:\n' "$(lang_label "$lang")"
    printf '%s' "$PROJECTS" | while IFS= read -r p; do
      case "$p" in
        "${lang}/"*) ;;
        *) continue ;;
      esac
      proj="${p##*/}"
      label="$(project_label "$proj")"
      name="$(link_name_for "$p")"
      docs_path="${REPO_ROOT}/${p}/docs"

      printf '    - %s:\n' "$label"
      # All *.md in filename order (glob is already sorted); docs are
      # NN-<topic>.md numbered files, so 00-architecture.md comes first.
      for f in "${docs_path}"/*.md; do
        [ -e "$f" ] || continue
        printf '      - "%s": %s/%s\n' "$(h1_of "$f")" "$name" "$(basename "$f")"
      done
    done
  done
}

generate_mkdocs() {
  # Emit: everything before "nav:", the fresh nav block, then
  # everything after the old nav block. The old nav ends at the next
  # TOP-LEVEL key: a non-blank line starting at column 0 that is not
  # itself a nav entry. Nav entries are indented or start with "- ";
  # the "theme:" line starts at column 0 and does not start with "- ",
  # so it terminates the block (the previous version checked for a
  # leading space and swallowed the whole theme/plugins tail).
  local out="$1" in_nav=0 line first_char
  while IFS= read -r line || [ -n "$line" ]; do
    if [ "$in_nav" -eq 0 ]; then
      if [ "$line" = "nav:" ]; then
        in_nav=1
        build_nav_block >> "$out"
        continue
      fi
      printf '%s\n' "$line" >> "$out"
    elif [ "$in_nav" -eq 1 ]; then
      # Inside old nav: skip until the next top-level key.
      if [ -z "$(printf '%s' "$line" | tr -d '[:space:]')" ]; then
        continue  # blank line inside nav block
      fi
      first_char="$(printf '%s' "$line" | cut -c1)"
      case "$first_char" in
        ' '|'-') continue ;;   # indented entry, or top-level "- ..." entry
        *)
          in_nav=2
          printf '%s\n' "$line" >> "$out"
          ;;
      esac
    else
      printf '%s\n' "$line" >> "$out"
    fi
  done < "$MKDOCS_YML"
  [ "$in_nav" -ne 0 ] || { echo "error: no 'nav:' block found in mkdocs.yml" >&2; return 1; }
}

if [ ! -f "$MKDOCS_YML" ]; then
  echo "error: mkdocs.yml not found at ${MKDOCS_YML}" >&2
  exit 1
fi

TMP_YML="$(mktemp "${TMPDIR:-/tmp}/mkdocs-sync.XXXXXX")"
trap 'rm -f "$TMP_YML"' EXIT INT TERM

generate_mkdocs "$TMP_YML"

nav_changed=0
if ! cmp -s "$MKDOCS_YML" "$TMP_YML"; then
  nav_changed=1
  say "nav:    mkdocs.yml nav block is out of date:"
  diff -u "$MKDOCS_YML" "$TMP_YML" | grep -E '^[+-]' | grep -vE '^(\+\+\+|---)' | sed 's/^/        /' || true
fi

# ---------------------------------------------------------------------------
# 4. Verify symlinks (skipped in dry-run/check: links not written)
# ---------------------------------------------------------------------------
if [ "$DRY_RUN" -eq 1 ]; then
  say "dry-run: skipping filesystem verification (links not written)"
else
  verify_fails=0
  printf '%s' "$PROJECTS" | while IFS= read -r p; do
    [ -n "$p" ] || continue
    name="$(link_name_for "$p")"; target="../${p}/docs"; link="${DOCS_DIR}/${name}"
    if [ ! -L "$link" ]; then
      warn "docs/${name} is missing or not a symlink"; printf 'x\n' >> "${TMPDIR:-/tmp}/sync_docs_verify.$$"; continue
    fi
    if [ "$(readlink "$link")" != "$target" ]; then
      warn "docs/${name} points to $(readlink "$link"), expected ${target}"; printf 'x\n' >> "${TMPDIR:-/tmp}/sync_docs_verify.$$"; continue
    fi
    if [ ! -d "$link" ]; then
      warn "docs/${name} does not resolve to a directory"; printf 'x\n' >> "${TMPDIR:-/tmp}/sync_docs_verify.$$"; continue
    fi
  done
  if [ -f "${TMPDIR:-/tmp}/sync_docs_verify.$$" ]; then
    verify_fails="$(grep -c . "${TMPDIR:-/tmp}/sync_docs_verify.$$" || true)"
    rm -f "${TMPDIR:-/tmp}/sync_docs_verify.$$"
  fi
  if [ "$verify_fails" -gt 0 ]; then
    echo "error: verification failed (see warnings above)" >&2
    exit 1
  fi
fi

# ---------------------------------------------------------------------------
# Apply / report
# ---------------------------------------------------------------------------
if [ "$DRY_RUN" -eq 1 ]; then
  if [ "$changes" -gt 0 ] || [ "$nav_changed" -eq 1 ]; then
    MSG="would apply ${changes} symlink change(s)"
    [ "$nav_changed" -eq 1 ] && MSG="${MSG} and nav update"
    say "dry-run: ${MSG} — nothing written"
  else
    say "dry-run: everything already in sync — nothing to do"
  fi
  if [ "$CHECK_ONLY" -eq 1 ] && { [ "$changes" -gt 0 ] || [ "$nav_changed" -eq 1 ]; }; then
    echo "OUT OF SYNC: run ./scripts/sync_docs.sh to fix" >&2
    exit 1
  fi
  [ "$CHECK_ONLY" -eq 1 ] && say "OK: docs/ symlinks and mkdocs.yml nav are in sync (${PROJECT_COUNT} projects)"
  exit 0
fi

if [ "$nav_changed" -eq 1 ]; then
  cp "$TMP_YML" "$MKDOCS_YML"
  say "nav:    mkdocs.yml updated"
else
  say "nav:    mkdocs.yml already up to date"
fi

if [ "$changes" -eq 0 ] && [ "$nav_changed" -eq 0 ]; then
  say "OK: everything already in sync (${PROJECT_COUNT} projects, nothing changed)"
else
  if [ "$nav_changed" -eq 1 ]; then NAVMSG=updated; else NAVMSG=unchanged; fi
  say "Done: ${changes} symlink change(s), nav ${NAVMSG}. Run 'mkdocs build' to publish."
fi
