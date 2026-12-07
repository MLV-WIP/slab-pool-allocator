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
# Shared across worktrees is intentional.
git config --local push.default simple

# Normalize Git boolean config values (true/yes/on/1 vs false/no/off/0).
git_bool() {
  local v
  v="$(printf '%s' "${1:-}" | tr '[:upper:]' '[:lower:]')"
  case "$v" in
    true|yes|on|1) return 0 ;;
    false|no|off|0|'') return 1 ;;
    *) return 2 ;;
  esac
}

# Prefer worktree-scoped hooksPath so linked worktrees do not retarget each other.
# Enabling extensions.worktreeConfig can break linked/bare worktrees if shared
# core.bare / core.worktree remain in the common config — migrate or refuse.
enable_worktree_config() {
  local cur bare_raw wtval bare_state need_migrate=0
  local git_dir wt_cfg

  cur="$(git config --local --get extensions.worktreeConfig 2>/dev/null || true)"
  bare_raw="$(git config --local --get core.bare 2>/dev/null || true)"
  wtval="$(git config --local --get core.worktree 2>/dev/null || true)"

  bare_state=""
  if [[ -n "$bare_raw" ]]; then
    if git_bool "$bare_raw"; then
      bare_state=true
    else
      case $? in
        1) bare_state=false ;;
        *)
          echo "ensure-githooks-chain: unrecognized core.bare value '$bare_raw'" >&2
          return 1
          ;;
      esac
    fi
  fi

  # Migrate whenever shared bare/worktree still sit in common/local config —
  # including when worktreeConfig was already enabled by an older run.
  if [[ -n "$bare_state" || -n "$wtval" ]]; then
    need_migrate=1
  fi

  if [[ "$need_migrate" -eq 1 ]]; then
    git_dir="$(git -C "$root" rev-parse --git-dir)"
    [[ "$git_dir" == /* ]] || git_dir="$root/$git_dir"
    if [[ "$git_dir" == */worktrees/* ]]; then
      echo "ensure-githooks-chain: refusing to migrate shared core.bare/core.worktree from a linked worktree" >&2
      return 1
    fi

    if git_bool "${cur:-false}" 2>/dev/null || [[ "$cur" == "true" ]]; then
      # Extension already on: write via --worktree (safe escaping), then unset shared.
      if [[ -n "$bare_state" ]]; then
        if ! git config --worktree core.bare "$bare_state"; then
          echo "ensure-githooks-chain: failed to write worktree core.bare" >&2
          return 1
        fi
      fi
      if [[ -n "$wtval" ]]; then
        if ! git config --worktree core.worktree "$wtval"; then
          echo "ensure-githooks-chain: failed to write worktree core.worktree" >&2
          return 1
        fi
      fi
      if [[ -n "$bare_state" ]]; then
        if ! git config --local --unset-all core.bare; then
          echo "ensure-githooks-chain: failed to unset shared core.bare after worktree migrate" >&2
          return 1
        fi
      fi
      if [[ -n "$wtval" ]]; then
        if ! git config --local --unset-all core.worktree; then
          echo "ensure-githooks-chain: failed to unset shared core.worktree after worktree migrate" >&2
          return 1
        fi
      fi
      return 0
    fi

    # Extension off: write into config.worktree with git config --file (escaping),
    # enable the extension, then remove shared keys. Never unset before enable.
    wt_cfg="$git_common/config.worktree"
    touch "$wt_cfg"
    if [[ -n "$bare_state" ]]; then
      if ! git config --file "$wt_cfg" core.bare "$bare_state"; then
        echo "ensure-githooks-chain: failed to stage core.bare into config.worktree" >&2
        return 1
      fi
    fi
    if [[ -n "$wtval" ]]; then
      if ! git config --file "$wt_cfg" core.worktree "$wtval"; then
        echo "ensure-githooks-chain: failed to stage core.worktree into config.worktree" >&2
        return 1
      fi
    fi
    if ! git config --local extensions.worktreeConfig true; then
      echo "ensure-githooks-chain: failed to enable extensions.worktreeConfig" >&2
      return 1
    fi
    if [[ -n "$bare_state" ]]; then
      if ! git config --local --unset-all core.bare; then
        echo "ensure-githooks-chain: failed to unset shared core.bare after enabling worktreeConfig" >&2
        return 1
      fi
    fi
    if [[ -n "$wtval" ]]; then
      if ! git config --local --unset-all core.worktree; then
        echo "ensure-githooks-chain: failed to unset shared core.worktree after enabling worktreeConfig" >&2
        return 1
      fi
    fi
    return 0
  fi

  if git_bool "${cur:-false}" 2>/dev/null || [[ "$cur" == "true" ]]; then
    return 0
  fi
  if ! git config --local extensions.worktreeConfig true; then
    echo "ensure-githooks-chain: failed to enable extensions.worktreeConfig" >&2
    return 1
  fi
}

get_configured_hooks_path() {
  # Worktree/local overrides first; then effective value (global/system) so a
  # foreign hook manager inherited from ~/.gitconfig is not treated as empty.
  git config --worktree --get core.hooksPath 2>/dev/null \
    || git config --local --get core.hooksPath 2>/dev/null \
    || git config --get core.hooksPath 2>/dev/null \
    || true
}

set_configured_hooks_path() {
  local value="$1"
  if enable_worktree_config; then
    # Worktree override only. Do NOT unset shared/local hooksPath — sibling
    # linked worktrees may still inherit that Cursor wiring as a fallback.
    git config --worktree core.hooksPath "$value"
  else
    git config --local core.hooksPath "$value"
  fi
}

abs_path_from_repo() {
  local p="$1"
  [[ -n "$p" ]] || { printf '\n'; return 0; }
  if [[ "$p" == /* ]]; then
    printf '%s\n' "$p"
  else
    printf '%s\n' "$root/$p"
  fi
}

# Cursor names wrapper dirs from the absolute repo path. Prefer an existing
# matching dir under agent-hooks (authoritative); otherwise use unpadded
# base64url so '+'/'/' cannot split the path.
b64_std="$(printf '%s' "$root" | base64 | tr -d '\n=')"
b64_url="$(printf '%s' "$root" | base64 | tr -d '\n=' | tr '+/' '-_')"

is_this_repo_encoded_dir() {
  local dir="$1"
  [[ "$dir" == "$agent_hooks_root/$b64_url" || "$dir" == "$agent_hooks_root/$b64_std" ]]
}

# Marker must exist. Absolute $githooks always matches. Relative ".githooks"
# (and prior .git/hooks) only match when dir is THIS checkout's encoded wrapper.
cursor_dir_owned_by_this_repo() {
  local dir="$1" orig=""
  [[ -d "$dir" ]] || return 1
  [[ -f "$dir/.cursor-original-hooks-path" ]] || return 1
  orig="$(tr -d '\n' <"$dir/.cursor-original-hooks-path")"
  [[ "$orig" == "$githooks" ]] && return 0
  if is_this_repo_encoded_dir "$dir"; then
    case "$orig" in
      .githooks|.git/hooks|"$git_hooks"|"$root/.git/hooks") return 0 ;;
    esac
  fi
  return 1
}

resolve_cursor_dir() {
  local current abs candidate

  # 1) Encoded dirs for THIS absolute root first (path identity alone).
  for candidate in "$agent_hooks_root/$b64_url" "$agent_hooks_root/$b64_std"; do
    if [[ -d "$candidate" ]]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done

  # 2) Current hooksPath only if under agent-hooks AND marker-owned by this repo.
  current="$(get_configured_hooks_path)"
  if [[ -n "$current" ]]; then
    abs="$(abs_path_from_repo "$current")"
    if [[ "$abs" == "$agent_hooks_root"/* && -d "$abs" ]] && cursor_dir_owned_by_this_repo "$abs"; then
      printf '%s\n' "$abs"
      return 0
    fi
  fi

  # 3) Scan requires a matching marker (never markerless dirs).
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

# Marker identifying wrappers owned by this script (do not clobber foreign hooks).
ENSURE_WRAPPER_MARKER='# @ensure-githooks-chain'

is_ensure_wrapper() {
  local f="$1"
  [[ -f "$f" && ! -L "$f" ]] || return 1
  grep -qF "$ENSURE_WRAPPER_MARKER" "$f" && return 0
  # Older versions of this script's wrappers (before the marker existed).
  grep -qE 'ensure-githooks-chain wrapper|Thin wrapper: (exec this worktree|keep \.githooks reachable)|Chain preserved common-dir hook' "$f" && return 0
  grep -qF '.githooks/$hook_name' "$f" && grep -qF 'git rev-parse --show-toplevel' "$f" && return 0
  return 1
}

file_inode_id() {
  local f="$1"
  if stat -c '%d:%i' "$f" >/dev/null 2>&1; then
    stat -c '%d:%i' "$f"
  else
    stat -f '%d:%i' "$f"
  fi
}

# True when link ultimately refers to this repo's .githooks/$hook.
# Prefer inode identity (symlink-safe, no GNU realpath -m). Also accept
# exact logical path matches so a dangling-but-intended link is not treated
# as foreign and later chained (double-run) or followed by cp.
symlink_targets_our_githooks() {
  local link="$1" hook="$2" target expected="$githooks/$hook"
  [[ -L "$link" ]] || return 1
  target="$(readlink "$link")" || return 1

  [[ "$target" == "$expected" ]] && return 0
  [[ "$target" == ".githooks/$hook" || "$target" == "$root/.githooks/$hook" ]] && return 0

  if [[ -e "$link" && -e "$expected" ]]; then
    [[ "$(file_inode_id "$link")" == "$(file_inode_id "$expected")" ]] && return 0
  fi

  # Relative target from the link's directory.
  if [[ "$target" != /* ]]; then
    local joined
    joined="$(cd "$(dirname "$link")" && pwd)/$target"
    [[ "$joined" == "$expected" ]] && return 0
    if [[ -e "$joined" && -e "$expected" ]]; then
      [[ "$(file_inode_id "$joined")" == "$(file_inode_id "$expected")" ]] && return 0
    fi
  fi
  return 1
}

# Replace $prior without following an existing prior symlink (cp -a would).
replace_prior_with() {
  local src="$1" preserve_symlink="${2:-0}"
  rm -f "$prior"
  if [[ "$preserve_symlink" == "1" ]]; then
    cp -P "$src" "$prior"
  else
    cp -a "$src" "$prior"
  fi
}

install_git_hooks_wrappers() {
  mkdir -p "$git_hooks"
  local hook dest tmp prior
  for hook in pre-push commit-msg; do
    if [[ ! -x "$githooks/$hook" ]]; then
      continue
    fi
    dest="$git_hooks/$hook"
    prior="$git_hooks/${hook}.ensure-prior"

    # Drop priors that are actually our own wrappers (broken nested re-runs).
    if [[ -e "$prior" ]]; then
      if is_ensure_wrapper "$prior"; then
        rm -f "$prior"
      elif [[ -L "$prior" ]] && symlink_targets_our_githooks "$prior" "$hook"; then
        rm -f "$prior"
      fi
    fi

    if [[ -L "$dest" ]]; then
      if symlink_targets_our_githooks "$dest" "$hook"; then
        # Link into this repo's .githooks — safe to discard (would recurse).
        rm -f "$dest"
      else
        # Foreign symlink: preserve as prior without resolving/changing target.
        replace_prior_with "$dest" 1
        rm -f "$dest"
      fi
    elif [[ -f "$dest" ]] && ! is_ensure_wrapper "$dest"; then
      if [[ -x "$dest" ]]; then
        # Executable foreign hook: preserve mode exactly; chain later.
        replace_prior_with "$dest" 0
      else
        # Disabled foreign hook: clear any stale executable prior so we do not
        # keep running the previous implementation after this replacement.
        rm -f "$prior"
      fi
    fi
    # If dest is already our wrapper, leave any existing foreign .ensure-prior intact.

    # Write via temp + mv so we never follow a symlink into .githooks.
    # Resolve the invoking worktree at runtime (no embedded installer path).
    # Chain: optional preserved prior, then this worktree's .githooks/$hook.
    tmp="$(mktemp "$git_hooks/.${hook}.ensure.XXXXXX")"
    cat >"$tmp" <<'EOF'
#!/usr/bin/env bash
# @ensure-githooks-chain
# Chain preserved common-dir hook (if any), then this worktree's .githooks.
set -euo pipefail
hook_name="$(basename "$0")"
hooks_dir="$(cd "$(dirname "$0")" && pwd)"
prior="$hooks_dir/${hook_name}.ensure-prior"

HOOK_STDIN=""
if [[ "$hook_name" == "pre-push" ]]; then
  HOOK_STDIN="$(cat || true)"
fi

run_hook() {
  if [[ "$hook_name" == "pre-push" ]]; then
    # Here-string: prior hooks that close stdin early must not SIGPIPE us under pipefail.
    "$@" <<<"$HOOK_STDIN"
  else
    "$@"
  fi
}

# Only chain an executable prior (disabled hooks stay disabled).
if [[ -x "$prior" ]]; then
  run_hook "$prior" "$@"
fi

wt="$(git rev-parse --show-toplevel 2>/dev/null)" || {
  echo "ensure-githooks-chain wrapper: cannot resolve worktree root" >&2
  exit 1
}
target="$wt/.githooks/$hook_name"
if [[ ! -x "$target" ]]; then
  echo "ensure-githooks-chain wrapper: missing executable $target" >&2
  exit 1
fi
run_hook "$target" "$@"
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

  # Refuse to retarget a foreign checkout's wrapper.
  # Our encoded dir may still carry Cursor's relative ".githooks" (or .git/hooks)
  # marker from before healing — that is healable, not foreign.
  if [[ -f "$cursor_dir/.cursor-original-hooks-path" ]]; then
    local orig
    orig="$(tr -d '\n' <"$cursor_dir/.cursor-original-hooks-path")"
    if [[ -n "$orig" ]]; then
      if is_this_repo_encoded_dir "$cursor_dir"; then
        case "$orig" in
          "$githooks"|".githooks"|".git/hooks"|"$git_hooks"|"$root/.git/hooks") ;;
          *)
            echo "ensure-githooks-chain: refusing to heal foreign marker on encoded dir (original=$orig)" >&2
            return 1
            ;;
        esac
      elif [[ "$orig" != "$githooks" ]]; then
        echo "ensure-githooks-chain: refusing to heal foreign cursor dir $cursor_dir (original=$orig)" >&2
        return 1
      fi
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

is_agent_hooks_path() {
  local abs
  abs="$(abs_path_from_repo "${1:-}")"
  [[ -n "$abs" && "$abs" == "$agent_hooks_root"/* ]]
}

install_git_hooks_wrappers

current_hooks_path="$(get_configured_hooks_path)"

if heal_cursor_agent_hooks; then
  # This worktree should use the healed Cursor wrapper (worktree-scoped).
  set_configured_hooks_path "$cursor_dir"
else
  # Heal failed: fall back to .githooks whenever the active path is empty,
  # the Git hooks dir, .githooks, or any Cursor agent-hooks location — even if
  # .dispatcher + pre-push already exist (unrepaired / foreign chain).
  # Inherited global/system hooksPath is visible via get_configured_hooks_path,
  # so a foreign manager is left alone (not treated as empty).
  if [[ -z "$current_hooks_path" \
     || "$current_hooks_path" == ".githooks" \
     || "$current_hooks_path" == "$githooks" \
     || "$current_hooks_path" == "$git_hooks" \
     || "$current_hooks_path" == ".git/hooks" \
     || "$current_hooks_path" == "$cursor_dir" ]] \
    || is_agent_hooks_path "$current_hooks_path"; then
    set_configured_hooks_path .githooks
  fi
fi

echo "ensure-githooks-chain: push.default=$(git config --local --get push.default)"
echo "ensure-githooks-chain: core.hooksPath=$(git config --get core.hooksPath)"
echo "ensure-githooks-chain: hooksPath scope worktree=$(git config --worktree --get core.hooksPath 2>/dev/null || echo '(none)') local=$(git config --local --get core.hooksPath 2>/dev/null || echo '(none)')"
if [[ -f "$cursor_dir/.cursor-original-hooks-path" ]]; then
  echo "ensure-githooks-chain: cursor original=$(tr -d '\n' <"$cursor_dir/.cursor-original-hooks-path")"
  echo "ensure-githooks-chain: cursor pre-push=$(readlink -f "$cursor_dir/pre-push" 2>/dev/null || ls -l "$cursor_dir/pre-push")"
fi
echo "ensure-githooks-chain: git hooks dir=$git_hooks"
echo "ensure-githooks-chain: .git/hooks wrappers: $(ls "$git_hooks/pre-push" "$git_hooks/commit-msg" 2>/dev/null | xargs -n1 basename | paste -sd' ' -)"
