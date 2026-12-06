#!/usr/bin/env bash
# Heal local git hook wiring so repo .githooks still run when Cursor agent-hooks
# rewrites core.hooksPath. Safe to re-run. Does not commit or push.
set -euo pipefail

# Resolve the repo from this script's path so invocation cwd cannot retarget
# another checkout (important under the mlv-wip umbrella).
script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$script_dir/.." && pwd)"
if ! git -C "$root" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  echo "ensure-githooks-chain: $root is not a git work tree" >&2
  exit 1
fi
cd "$root"

githooks="$root/.githooks"
git_hooks="$root/.git/hooks"
agent_hooks_root="${CURSOR_AGENT_HOOKS_ROOT:-$HOME/.cursor/agent-hooks}"

if [[ ! -d "$githooks" ]]; then
  echo "ensure-githooks-chain: missing $githooks" >&2
  exit 1
fi

# Prefer simple so a wrong upstream cannot silently update origin/main.
git config --local push.default simple

# Cursor names the wrapper dir as unpadded base64 of the absolute repo path.
b64="$(printf '%s' "$root" | base64 | tr -d '\n=' )"
cursor_dir="$agent_hooks_root/$b64"

install_git_hooks_wrappers() {
  mkdir -p "$git_hooks"
  for hook in pre-push commit-msg; do
    if [[ ! -x "$githooks/$hook" ]]; then
      continue
    fi
    cat >"$git_hooks/$hook" <<EOF
#!/usr/bin/env bash
# Thin wrapper: keep .githooks reachable if Cursor restores original path to .git/hooks.
set -euo pipefail
exec "$githooks/$hook" "\$@"
EOF
    chmod +x "$git_hooks/$hook"
  done
}

heal_cursor_agent_hooks() {
  if [[ ! -d "$cursor_dir" ]]; then
    return 1
  fi

  # Point Cursor's "original" chain at the repo's versioned hooks.
  printf '%s\n' "$githooks" >"$cursor_dir/.cursor-original-hooks-path"

  if [[ ! -x "$cursor_dir/.dispatcher" ]]; then
    echo "ensure-githooks-chain: $cursor_dir exists but .dispatcher missing" >&2
    return 1
  fi

  # Cursor only installs commit-msg / prepare-commit-msg symlinks. Without a
  # pre-push entry, git never invokes the dispatcher for pushes.
  for hook in pre-push commit-msg prepare-commit-msg; do
    ln -sfn .dispatcher "$cursor_dir/$hook"
  done
  return 0
}

install_git_hooks_wrappers

current_hooks_path="$(git config --local --get core.hooksPath || true)"

if heal_cursor_agent_hooks; then
  # Keep Cursor as hooksPath when its wrapper dir exists; chain into .githooks.
  if [[ -z "$current_hooks_path" || "$current_hooks_path" == ".githooks" || "$current_hooks_path" == "$githooks" ]]; then
    git config --local core.hooksPath "$cursor_dir"
  fi
  # If Cursor already owns hooksPath, leave the absolute path as-is.
elif [[ -z "$current_hooks_path" || "$current_hooks_path" == "$git_hooks" ]]; then
  git config --local core.hooksPath .githooks
fi

echo "ensure-githooks-chain: push.default=$(git config --local --get push.default)"
echo "ensure-githooks-chain: core.hooksPath=$(git config --get core.hooksPath)"
if [[ -f "$cursor_dir/.cursor-original-hooks-path" ]]; then
  echo "ensure-githooks-chain: cursor original=$(cat "$cursor_dir/.cursor-original-hooks-path")"
  echo "ensure-githooks-chain: cursor pre-push=$(readlink -f "$cursor_dir/pre-push" 2>/dev/null || ls -l "$cursor_dir/pre-push")"
fi
echo "ensure-githooks-chain: .git/hooks wrappers: $(ls "$git_hooks/pre-push" "$git_hooks/commit-msg" 2>/dev/null | xargs -n1 basename | paste -sd' ' -)"
