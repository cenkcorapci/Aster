#!/usr/bin/env bash
# Remove leftover agent git worktrees for this repo.
# Prefers in-repo .worktrees/; also clears legacy sibling Aster-wt-* folders.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PARENT="$(dirname "$ROOT")"
REPO_NAME="$(basename "$ROOT")"

cd "$ROOT"

echo "Registered worktrees:"
git worktree list

removed=0
while IFS= read -r line; do
  path="${line%% *}"
  [[ "$path" == "$ROOT" ]] && continue
  case "$path" in
    "$ROOT"/.worktrees/*|"$ROOT"/worktrees/*|"$PARENT"/"$REPO_NAME"-wt-*)
      echo "Removing $path"
      git worktree remove --force "$path" || git worktree remove "$path"
      removed=$((removed + 1))
      ;;
    *)
      echo "Skipping (not agent-owned): $path"
      ;;
  esac
done < <(git worktree list --porcelain | awk '/^worktree /{print $2}')

# Orphan sibling dirs that are no longer registered
shopt -s nullglob
for d in "$PARENT"/"$REPO_NAME"-wt-*; do
  if [[ -d "$d" ]]; then
    echo "Removing orphan directory $d"
    rm -rf "$d"
    removed=$((removed + 1))
  fi
done

git worktree prune
echo "Done. Removed=$removed"
git worktree list
