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
# Use the common Git dir so linked worktrees (where .git is a file) still work.
# Do not use `git rev-parse --git-path hooks` — that follows core.hooksPath.
git_common="$(git -C "$root" rev-parse --git-common-dir)"
[[ "$git_common" == /* ]] || git_common="$root/$git_common"
git_hooks="$git_common/hooks"
agent_hooks_root="${CURSOR_AGENT_HOOKS_ROOT:-$HOME/.cursor/agent-hooks}"

if [[ ! -d "$githooks" ]]; then
  echo "ensure-githooks-chain: missing $githooks" >&2
  exit 1
fi

# Prefer simple so a wrong upstream cannot silently update origin/main.
git config --local push.default simple

# Cursor names wrapper dirs from the absolute repo path. Prefer an existing
# matching dir under agent-hooks (authoritative); otherwise use unpadded
# base64url so '+'/'/' cannot split the path.
b64_std="$(printf '%s' "$root" | base64 | tr -d '\n=')"
b64_url="$(printf '%s' "$root" | base64 | tr -d '\n=' | tr '+/' '-_')"

cursor_dir_owned_by_this_repo() {
  local dir="$1" orig=""
  [[ -d "$dir" ]] || return 1
  if [[ -f "$dir/.cursor-original-hooks-path" ]]; then
    orig="$(tr -d '\n' <"$dir/.cursor-original-hooks-path")"
    # Only absolute markers for THIS checkout; relative ".githooks" is ambiguous
    # across repos and must not select a foreign wrapper.
    [[ "$orig" == "$githooks" ]] || return 1
  fi
  return 0
}

resolve_cursor_dir() {
  local current abs candidate

  # 1) Encoded dirs for THIS absolute root first (exact identity).
  for candidate in "$agent_hooks_root/$b64_url" "$agent_hooks_root/$b64_std"; do
    if [[ -d "$candidate" ]]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done

  # 2) Current hooksPath only if it is under agent-hooks AND owned by this repo.
  current="$(git config --local --get core.hooksPath || true)"
  if [[ -n "$current" ]]; then
    abs="$current"
    [[ "$current" == /* ]] || abs="$root/$current"
    if [[ "$abs" == "$agent_hooks_root"/* && -d "$abs" ]] && cursor_dir_owned_by_this_repo "$abs"; then
      printf '%s\n' "$abs"
      return 0
    fi
  fi

  # 3) Scan only for an absolute original-hooks marker matching this checkout.
  if [[ -d "$agent_hooks_root" ]]; then
    for candidate in "$agent_hooks_root"/*; do
      [[ -d "$candidate" ]] || continue
      if cursor_dir_owned_by_this_repo "$candidate"; then
        printf '%s\n' "$candidate"
        return 0
      fi
    done
  fi

  # Expected location if Cursor creates it later (url-safe, single path segment).
  printf '%s\n' "$agent_hooks_root/$b64_url"
}

cursor_dir="$(resolve_cursor_dir)"

install_git_hooks_wrappers() {
  mkdir -p "$git_hooks"
  local hook dest tmp hook_q
  for hook in pre-push commit-msg; do
    if [[ ! -x "$githooks/$hook" ]]; then
      continue
    fi
    dest="$git_hooks/$hook"
    # Write via temp + mv so we never follow a symlink into .githooks and
    # overwrite the versioned hook (which would create an infinite exec loop).
    tmp="$(mktemp "$git_hooks/.${hook}.ensure.XXXXXX")"
    # Quote the absolute path so odd characters in the checkout path cannot
    # break or expand inside the generated wrapper.
    printf -v hook_q '%q' "$githooks/$hook"
    cat >"$tmp" <<EOF
#!/usr/bin/env bash
# Thin wrapper: keep .githooks reachable if Cursor restores original path to .git/hooks.
set -euo pipefail
exec ${hook_q} "\$@"
EOF
    chmod +x "$tmp"
    mv -f "$tmp" "$dest"
  done
}

# Explicit status checks: when called from `if`, bash disables errexit for the
# function body, so mid-heal write/symlink failures must return non-zero.
heal_cursor_agent_hooks() {
  if [[ ! -d "$cursor_dir" ]]; then
    return 1
  fi

  # Refuse to retarget a foreign checkout's wrapper (linked worktree / shared config).
  if [[ -f "$cursor_dir/.cursor-original-hooks-path" ]]; then
    local orig
    orig="$(tr -d '\n' <"$cursor_dir/.cursor-original-hooks-path")"
    if [[ -n "$orig" && "$orig" != "$githooks" ]]; then
      echo "ensure-githooks-chain: refusing to heal foreign cursor dir $cursor_dir (original=$orig)" >&2
      return 1
    fi
  fi

  if ! printf '%s\n' "$githooks" >"$cursor_dir/.cursor-original-hooks-path"; then
    echo "ensure-githooks-chain: failed to write $cursor_dir/.cursor-original-hooks-path" >&2
    return 1
  fi

  if [[ ! -x "$cursor_dir/.dispatcher" ]]; then
    echo "ensure-githooks-chain: $cursor_dir exists but .dispatcher missing" >&2
    return 1
  fi

  # Cursor only installs commit-msg / prepare-commit-msg symlinks. Without a
  # pre-push entry, git never invokes the dispatcher for pushes.
  local hook
  for hook in pre-push commit-msg prepare-commit-msg; do
    if ! ln -sfn .dispatcher "$cursor_dir/$hook"; then
      echo "ensure-githooks-chain: failed to link $cursor_dir/$hook" >&2
      return 1
    fi
  done
  return 0
}

cursor_wrapper_usable() {
  local abs="$1"
  # Git ignores non-executable hooks; require +x on both dispatcher and pre-push.
  [[ -x "$abs/.dispatcher" && -x "$abs/pre-push" ]]
}

hooks_path_needs_githooks_fallback() {
  local p="${1:-}" abs
  [[ -z "$p" ]] && return 0
  [[ "$p" == "$git_hooks" || "$p" == "$git_common/hooks" ]] && return 0
  abs="$p"
  [[ "$p" == /* ]] || abs="$root/$p"
  if [[ "$abs" == "$cursor_dir" || "$abs" == "$agent_hooks_root"/* ]]; then
    if cursor_wrapper_usable "$abs" && cursor_dir_owned_by_this_repo "$abs"; then
      return 1
    fi
    return 0
  fi
  return 1
}

install_git_hooks_wrappers

current_hooks_path="$(git config --local --get core.hooksPath || true)"

if heal_cursor_agent_hooks; then
  # Point at the healed Cursor dir when unset, still on .githooks, or when the
  # current hooksPath is a broken/incomplete/foreign agent-hooks location.
  if [[ -z "$current_hooks_path" || "$current_hooks_path" == ".githooks" || "$current_hooks_path" == "$githooks" ]] \
    || hooks_path_needs_githooks_fallback "$current_hooks_path"; then
    git config --local core.hooksPath "$cursor_dir"
  fi
elif hooks_path_needs_githooks_fallback "$current_hooks_path"; then
  # Relative .githooks resolves per work tree — safe with shared worktree config.
  git config --local core.hooksPath .githooks
fi

echo "ensure-githooks-chain: push.default=$(git config --local --get push.default)"
echo "ensure-githooks-chain: core.hooksPath=$(git config --get core.hooksPath)"
if [[ -f "$cursor_dir/.cursor-original-hooks-path" ]]; then
  echo "ensure-githooks-chain: cursor original=$(tr -d '\n' <"$cursor_dir/.cursor-original-hooks-path")"
  echo "ensure-githooks-chain: cursor pre-push=$(readlink -f "$cursor_dir/pre-push" 2>/dev/null || ls -l "$cursor_dir/pre-push")"
fi
echo "ensure-githooks-chain: git hooks dir=$git_hooks"
echo "ensure-githooks-chain: .git/hooks wrappers: $(ls "$git_hooks/pre-push" "$git_hooks/commit-msg" 2>/dev/null | xargs -n1 basename | paste -sd' ' -)"
