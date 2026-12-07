#!/usr/bin/env bash
# Heal local git hook wiring so repo .githooks still run when Cursor agent-hooks
# rewrites core.hooksPath. Safe to re-run. Does not commit or push.
set -euo pipefail

# Drop inherited GIT_* so we cannot retarget another repo or inject config that
# hides a foreign hooksPath (GIT_CONFIG_COUNT/KEY_*/VALUE_*/PARAMETERS, etc.).
# Portable (Bash 3.2): do not rely on ${!GIT_@}.
_git_vars="$(env | sed -n 's/^\(GIT_[^=]*\)=.*/\1/p' || true)"
for _g in $_git_vars; do
  unset "$_g" || true
done
unset _g _git_vars

# Resolve the repo from this script's path so invocation cwd cannot retarget
# another checkout (important under the mlv-wip umbrella). Clear CDPATH so a
# relative cd cannot pick another scripts/ directory.
script_dir="$(CDPATH= cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Logical root for Cursor encoded-dir naming; physical for identity checks.
root="$(CDPATH= cd "$script_dir/.." && pwd)"
root_physical="$(CDPATH= cd "$script_dir/.." && pwd -P)"
if ! git -C "$root" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  echo "ensure-githooks-chain: $root is not a git work tree" >&2
  exit 1
fi
toplevel="$(git -C "$root" rev-parse --show-toplevel 2>/dev/null || true)"
if [[ -z "$toplevel" ]]; then
  echo "ensure-githooks-chain: refusing nested/unpacked copy (no show-toplevel; root='$root')" >&2
  exit 1
fi
toplevel_physical="$(CDPATH= cd "$toplevel" && pwd -P)"
if [[ "$toplevel_physical" != "$root_physical" ]]; then
  echo "ensure-githooks-chain: refusing nested/unpacked copy (toplevel='$toplevel' root='$root')" >&2
  exit 1
fi
CDPATH= cd "$root"

githooks="$root/.githooks"
# Use the common Git dir so linked worktrees (where .git is a file) still work.
# Do not use `git rev-parse --git-path hooks` — that follows core.hooksPath.
git_common="$(git -C "$root" rev-parse --git-common-dir)"
[[ "$git_common" == /* ]] || git_common="$root/$git_common"
git_dir="$(git -C "$root" rev-parse --git-dir)"
[[ "$git_dir" == /* ]] || git_dir="$root/$git_dir"
git_hooks="$git_common/hooks"
agent_hooks_root="${CURSOR_AGENT_HOOKS_ROOT:-$HOME/.cursor/agent-hooks}"
common_config="$git_common/config"

if [[ ! -d "$githooks" ]]; then
  echo "ensure-githooks-chain: missing $githooks" >&2
  exit 1
fi

# Required repo hooks must be executable; silent skip leaves main-push unprotected.
for _req in pre-push commit-msg; do
  if [[ ! -x "$githooks/$_req" ]]; then
    echo "ensure-githooks-chain: required repo hook not executable: $githooks/$_req" >&2
    exit 1
  fi
done

# Normalize Git boolean config values (true/yes/on/1 vs false/no/off/0/empty).
git_bool() {
  local v
  v="$(printf '%s' "${1:-}" | tr '[:upper:]' '[:lower:]')"
  case "$v" in
    true|yes|on|1) return 0 ;;
    false|no|off|0|'') return 1 ;;
    *) return 2 ;;
  esac
}

# Linked worktree: git-dir differs from common-dir (not a path-name false positive).
is_linked_worktree() {
  [[ "$git_dir" != "$git_common" ]]
}

# Read a key from local/common config only (never global/system/worktree-effective).
# Returns 0 if present (even when value is empty), 1 if absent.
# Refuses include-sourced keys that --local --unset-all cannot remove.
get_local_config() {
  local key="$1" out origin origin_path origin_resolved
  if ! out="$(git config --local --get "$key" 2>/dev/null)"; then
    return 1
  fi
  origin="$(git config --local --show-origin --get "$key" 2>/dev/null | head -1 | cut -f1)"
  origin_path="${origin#file:}"
  # Git often prints relative file:.git/config — normalize against $root.
  if [[ "$origin_path" != /* ]]; then
    origin_path="$root/$origin_path"
  fi
  origin_resolved="$(CDPATH= cd "$(dirname "$origin_path")" 2>/dev/null && pwd)/$(basename "$origin_path")"
  case "$origin_resolved" in
    "$common_config"|"$git_dir/config"|"$git_common/config")
      printf '%s' "$out"
      return 0
      ;;
    *)
      echo "ensure-githooks-chain: refusing: $key comes from include/non-local file '$origin_path' (cannot safely unset)" >&2
      return 2
      ;;
  esac
}

# Wipe dormant layout keys from config.worktree before enabling the extension
# (that file is ignored until extensions.worktreeConfig is true).
# Also clear dormant core.hooksPath — enabling the extension would otherwise
# revive a stale hooksPath before we write the intended value.
clear_dormant_worktree_layout_keys() {
  local wt_cfg="$git_common/config.worktree"
  [[ -f "$wt_cfg" ]] || return 0
  git config --file "$wt_cfg" --unset-all core.bare 2>/dev/null || true
  git config --file "$wt_cfg" --unset-all core.worktree 2>/dev/null || true
  git config --file "$wt_cfg" --unset-all core.hooksPath 2>/dev/null || true
  return 0
}

# Prefer worktree-scoped hooksPath so linked worktrees do not retarget each other.
# Only migrate true-like core.bare and any shared core.worktree from local/common.
# Explicit core.bare=false / empty stays put. Never treat global/system/worktree
# effective values as shared.
enable_worktree_config() {
  local cur bare_raw="" wtval="" bare_present=0 wt_present=0 bare_true=0 need_migrate=0
  local wt_cfg rc

  cur="$(git config --local --get extensions.worktreeConfig 2>/dev/null || true)"

  rc=0
  bare_raw="$(get_local_config core.bare)" || rc=$?
  if [[ "$rc" -eq 0 ]]; then
    bare_present=1
  elif [[ "$rc" -eq 2 ]]; then
    return 1
  fi

  rc=0
  wtval="$(get_local_config core.worktree)" || rc=$?
  if [[ "$rc" -eq 0 ]]; then
    wt_present=1
  elif [[ "$rc" -eq 2 ]]; then
    return 1
  fi

  if [[ "$bare_present" -eq 1 ]]; then
    if git_bool "$bare_raw"; then
      bare_true=1
    else
      case $? in
        1) ;; # false-like / empty: do not migrate or unset
        *)
          echo "ensure-githooks-chain: unrecognized core.bare value '$bare_raw'" >&2
          return 1
          ;;
      esac
    fi
  fi

  if [[ "$bare_true" -eq 1 || "$wt_present" -eq 1 ]]; then
    need_migrate=1
  fi

  if [[ "$need_migrate" -eq 1 ]]; then
    if is_linked_worktree; then
      echo "ensure-githooks-chain: refusing to migrate shared core.bare/core.worktree from a linked worktree; run from the primary worktree" >&2
      return 1
    fi

    if git_bool "${cur:-false}" || [[ "$cur" == "true" ]]; then
      # Extension already on: worktree keys are live — copy shared only when absent.
      if [[ "$bare_true" -eq 1 ]]; then
        if ! git config --worktree --get core.bare >/dev/null 2>&1; then
          if ! git config --worktree core.bare true; then
            echo "ensure-githooks-chain: failed to write worktree core.bare" >&2
            return 1
          fi
        fi
        if git config --local --get core.bare >/dev/null 2>&1; then
          if ! git config --local --unset-all core.bare; then
            echo "ensure-githooks-chain: failed to unset shared core.bare after worktree migrate" >&2
            return 1
          fi
        fi
      fi
      if [[ "$wt_present" -eq 1 ]]; then
        if ! git config --worktree --get core.worktree >/dev/null 2>&1; then
          if ! git config --worktree core.worktree "$wtval"; then
            echo "ensure-githooks-chain: failed to write worktree core.worktree" >&2
            return 1
          fi
        fi
        if git config --local --get core.worktree >/dev/null 2>&1; then
          if ! git config --local --unset-all core.worktree; then
            echo "ensure-githooks-chain: failed to unset shared core.worktree after worktree migrate" >&2
            return 1
          fi
        fi
      fi
      return 0
    fi

    # Extension off: clear dormant layout keys, stage live shared values, enable,
    # then unset shared. Never leave stale config.worktree as the only source.
    clear_dormant_worktree_layout_keys
    wt_cfg="$git_common/config.worktree"
    touch "$wt_cfg"
    if [[ "$bare_true" -eq 1 ]]; then
      if ! git config --file "$wt_cfg" core.bare true; then
        echo "ensure-githooks-chain: failed to stage core.bare into config.worktree" >&2
        return 1
      fi
    fi
    if [[ "$wt_present" -eq 1 ]]; then
      if ! git config --file "$wt_cfg" core.worktree "$wtval"; then
        echo "ensure-githooks-chain: failed to stage core.worktree into config.worktree" >&2
        return 1
      fi
    fi
    if ! git config --local extensions.worktreeConfig true; then
      echo "ensure-githooks-chain: failed to enable extensions.worktreeConfig" >&2
      return 1
    fi
    if [[ "$bare_true" -eq 1 ]] && git config --local --get core.bare >/dev/null 2>&1; then
      if ! git config --local --unset-all core.bare; then
        echo "ensure-githooks-chain: failed to unset shared core.bare after enabling worktreeConfig" >&2
        return 1
      fi
    fi
    if [[ "$wt_present" -eq 1 ]] && git config --local --get core.worktree >/dev/null 2>&1; then
      if ! git config --local --unset-all core.worktree; then
        echo "ensure-githooks-chain: failed to unset shared core.worktree after enabling worktreeConfig" >&2
        return 1
      fi
    fi
    return 0
  fi

  if git_bool "${cur:-false}" || [[ "$cur" == "true" ]]; then
    return 0
  fi
  # Enabling with no migration: still clear dormant layout keys first.
  clear_dormant_worktree_layout_keys
  if ! git config --local extensions.worktreeConfig true; then
    echo "ensure-githooks-chain: failed to enable extensions.worktreeConfig" >&2
    return 1
  fi
}

# Effective hooksPath (includes + precedence). --path expands ~.
get_configured_hooks_path() {
  git config --get --path core.hooksPath 2>/dev/null || true
}

abs_path_from_repo() {
  local p="$1"
  [[ -n "$p" ]] || { printf '\n'; return 0; }
  if [[ "$p" == ~* ]]; then
    p="${p/#\~/$HOME}"
  fi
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

# Marker must exist. Absolute $githooks is checkout-specific. Shared $git_hooks
# / relative markers only count inside THIS checkout's encoded Cursor dir.
cursor_dir_owned_by_this_repo() {
  local dir="$1" orig=""
  [[ -d "$dir" ]] || return 1
  [[ -f "$dir/.cursor-original-hooks-path" ]] || return 1
  orig="$(tr -d '\n' <"$dir/.cursor-original-hooks-path")"
  [[ "$orig" == "$githooks" ]] && return 0
  if is_this_repo_encoded_dir "$dir"; then
    case "$orig" in
      .githooks|.git/hooks|"$git_hooks"|"$root/.git/hooks"|"$githooks") return 0 ;;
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

  # 3) Scan requires encoded-dir ownership (never adopt a sibling via shared marker).
  if [[ -d "$agent_hooks_root" ]]; then
    for candidate in "$agent_hooks_root"/*; do
      [[ -d "$candidate" ]] || continue
      is_this_repo_encoded_dir "$candidate" || continue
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

# True when the active hooksPath is one we are allowed to replace/heal.
# Foreign agent-hooks dirs (other checkouts) are NOT eligible.
hooks_path_eligible_for_repair() {
  local p="${1:-}" abs
  [[ -z "$p" \
    || "$p" == ".githooks" \
    || "$p" == "$githooks" \
    || "$p" == "$git_hooks" \
    || "$p" == ".git/hooks" \
    || "$p" == "$cursor_dir" ]] && return 0
  abs="$(abs_path_from_repo "$p")"
  is_this_repo_encoded_dir "$abs" && return 0
  return 1
}

set_configured_hooks_path() {
  local value="$1"
  if ! enable_worktree_config; then
    echo "ensure-githooks-chain: refusing to write shared core.hooksPath after worktreeConfig migrate/enable failed" >&2
    return 1
  fi
  # Worktree override only. Do NOT unset shared/local hooksPath — sibling
  # linked worktrees may still inherit that Cursor wiring as a fallback.
  # Explicit status: callers may wrap us in `if` (errexit off in function body).
  if ! git config --worktree core.hooksPath "$value"; then
    echo "ensure-githooks-chain: failed to set worktree core.hooksPath=$value" >&2
    return 1
  fi
}

# Marker identifying wrappers owned by this script (do not clobber foreign hooks).
ENSURE_WRAPPER_MARKER='# @ensure-githooks-chain'

is_ensure_wrapper() {
  local f="$1"
  [[ -f "$f" && ! -L "$f" ]] || return 1
  # Require our explicit marker or known ensure-wrapper banner — do not match
  # arbitrary scripts that merely mention .githooks/$hook_name.
  grep -qF "$ENSURE_WRAPPER_MARKER" "$f" && return 0
  grep -qE 'ensure-githooks-chain wrapper|Thin wrapper: (exec this worktree|keep \.githooks reachable)|Chain preserved common-dir hook' "$f" && return 0
  return 1
}

# Dereference symlinks so own-hook aliases compare equal to .githooks/$hook.
file_inode_id() {
  local f="$1"
  if stat -L -c '%d:%i' "$f" >/dev/null 2>&1; then
    stat -L -c '%d:%i' "$f"
  elif stat -c '%d:%i' -L "$f" >/dev/null 2>&1; then
    stat -c '%d:%i' -L "$f"
  else
    # BSD/macOS
    stat -L -f '%d:%i' "$f"
  fi
}

same_file() {
  local a="$1" b="$2"
  [[ -e "$a" && -e "$b" ]] || return 1
  [[ "$(file_inode_id "$a")" == "$(file_inode_id "$b")" ]]
}

same_regular_content() {
  local a="$1" b="$2"
  [[ -f "$a" && ! -L "$a" && -f "$b" && ! -L "$b" ]] || return 1
  cmp -s "$a" "$b"
}

# True when path exists as a filesystem entry (including dangling symlink).
path_exists() {
  [[ -e "$1" || -L "$1" ]]
}

# True when link ultimately refers to this repo's .githooks/$hook.
symlink_targets_our_githooks() {
  local link="$1" hook="$2" target expected="$githooks/$hook" joined
  [[ -L "$link" ]] || return 1
  target="$(readlink "$link")" || return 1

  [[ "$target" == "$expected" ]] && return 0
  [[ "$target" == "$root/.githooks/$hook" ]] && return 0

  if [[ "$target" != /* ]]; then
    joined="$(CDPATH= cd "$(dirname "$link")" && pwd)/$target"
  else
    joined="$target"
  fi
  if same_file "$joined" "$expected" || same_file "$link" "$expected"; then
    return 0
  fi
  return 1
}

# Replace $prior without following an existing prior symlink (cp -a would).
# mktemp creates a regular file — remove it first so cp -P can write a symlink.
replace_prior_with() {
  local src="$1" preserve_symlink="${2:-0}" tmp
  tmp="$(mktemp "$git_hooks/.${hook}.prior.XXXXXX")" || return 1
  rm -f "$tmp"
  if [[ "$preserve_symlink" == "1" ]]; then
    if ! cp -P "$src" "$tmp"; then
      rm -f "$tmp"
      return 1
    fi
  else
    if ! cp -a "$src" "$tmp"; then
      rm -f "$tmp"
      return 1
    fi
  fi
  # Same-dir mv replaces the destination atomically (file or symlink); do not
  # rm first — that opens a window where the prior is missing.
  if ! mv -f "$tmp" "$prior"; then
    rm -f "$tmp"
    return 1
  fi
}

is_foreign_prior() {
  local f="$1" hook="$2"
  path_exists "$f" || return 1
  is_ensure_wrapper "$f" && return 1
  if [[ -L "$f" ]] && symlink_targets_our_githooks "$f" "$hook"; then
    return 1
  fi
  return 0
}

# Compatible when an existing foreign prior should be kept (not overwritten).
prior_compatible_with_dest() {
  local dest="$1" prior_path="$2"
  same_file "$dest" "$prior_path" && return 0
  same_regular_content "$dest" "$prior_path" && return 0
  return 1
}

# Portable mkdir lock (Bash 3.2 / macOS; no flock / {fd} required).
LOCK_DIR="$git_hooks/.ensure-githooks-chain.lock.d"
acquire_hooks_lock() {
  local i=0 oldpid reread no_pid_streak=0
  mkdir -p "$git_hooks" || return 1
  while ! mkdir "$LOCK_DIR" 2>/dev/null; do
    # Always count attempts (including reclaim retries) so we cannot spin forever.
    i=$((i + 1))
    if [[ "$i" -ge 100 ]]; then
      echo "ensure-githooks-chain: failed to acquire lock $LOCK_DIR" >&2
      return 1
    fi
    if [[ -f "$LOCK_DIR/pid" ]]; then
      no_pid_streak=0
      oldpid="$(tr -d ' \n' <"$LOCK_DIR/pid" 2>/dev/null || true)"
      if [[ -n "$oldpid" ]] && ! kill -0 "$oldpid" 2>/dev/null; then
        # TOCTOU: a new holder may have reclaimed and rewritten pid since kill -0.
        # Only rm if the lock still names the same dead pid.
        reread="$(tr -d ' \n' <"$LOCK_DIR/pid" 2>/dev/null || true)"
        if [[ "$reread" == "$oldpid" ]]; then
          rm -rf "$LOCK_DIR"
          sleep 0.05
          continue
        fi
      fi
    else
      # Missing pid is NOT immediately abandoned: holder does mkdir then writes
      # pid. Wait through a short streak before reclaiming an empty/corrupt dir.
      no_pid_streak=$((no_pid_streak + 1))
      if [[ "$no_pid_streak" -ge 10 ]]; then
        # Re-check absence — a holder may have written pid during the streak.
        if [[ ! -f "$LOCK_DIR/pid" ]]; then
          rm -rf "$LOCK_DIR"
          no_pid_streak=0
          sleep 0.05
          continue
        fi
        no_pid_streak=0
      fi
    fi
    sleep 0.05
  done
  if ! printf '%s\n' "$$" >"$LOCK_DIR/pid"; then
    rm -rf "$LOCK_DIR"
    return 1
  fi
  return 0
}

release_hooks_lock() {
  local cur
  # Only drop a lock we still own (pid == $$). Missing pid means either the
  # mkdir→pid write gap for a live holder, or already released — never rm then.
  # Never `return` here: EXIT/signal traps call this after RETURN may have
  # already unlocked; a top-level `return` in a trap can wipe a failed status.
  if [[ -d "$LOCK_DIR" && -f "$LOCK_DIR/pid" ]]; then
    cur="$(tr -d ' \n' <"$LOCK_DIR/pid" 2>/dev/null || true)"
    if [[ "$cur" == "$$" ]]; then
      rm -rf "$LOCK_DIR"
    fi
  fi
}

# RETURN-trap helper: Bash 3.2 / <4.4 can replace a function's `return 1` with the
# trap command's status; restore the saved rc after unlock.
release_hooks_lock_preserving_status() {
  local rc=$?
  release_hooks_lock
  return "$rc"
}

# EXIT/signal helper: unlock then exit with the intended status. Clear traps
# first so `exit` does not re-enter this handler.
exit_releasing_hooks_lock() {
  local rc=${1:-$?}
  trap - RETURN EXIT INT TERM HUP
  release_hooks_lock
  exit "$rc"
}

# Refuse dangerous common-hooks layouts before writing.
if [[ -L "$git_hooks" ]]; then
  echo "ensure-githooks-chain: refusing layout where $git_hooks is a symlink (would overwrite foreign/shared hooks)" >&2
  exit 1
fi
if same_file "$git_hooks" "$githooks"; then
  echo "ensure-githooks-chain: refusing layout where $git_hooks is the same directory as $githooks (would overwrite versioned hooks)" >&2
  exit 1
fi

install_git_hooks_wrappers() {
  local hook dest tmp prior

  mkdir -p "$git_hooks" || return 1
  acquire_hooks_lock || return 1
  # Release on function return / shell exit (mkdir locks do not auto-drop).
  # RETURN must preserve $? (Bash <4.4 overwrites `return 1` with trap status).
  # EXIT/signals unlock then exit with intended status (no bare `return` in unlock).
  trap 'release_hooks_lock_preserving_status' RETURN
  trap 'exit_releasing_hooks_lock' EXIT
  trap 'exit_releasing_hooks_lock 130' INT
  trap 'exit_releasing_hooks_lock 143' TERM
  trap 'exit_releasing_hooks_lock 129' HUP

  for hook in pre-push commit-msg; do
    dest="$git_hooks/$hook"
    prior="$git_hooks/${hook}.ensure-prior"

    # Refuse directory targets (including symlink-to-directory).
    if [[ -d "$dest" ]]; then
      echo "ensure-githooks-chain: refusing directory target at $dest" >&2
      return 1
    fi

    # Drop priors that are actually our own wrappers (broken nested re-runs).
    if path_exists "$prior"; then
      if is_ensure_wrapper "$prior"; then
        rm -f "$prior"
      elif [[ -L "$prior" ]] && symlink_targets_our_githooks "$prior" "$hook"; then
        rm -f "$prior"
      fi
    fi

    if [[ -L "$dest" ]]; then
      if symlink_targets_our_githooks "$dest" "$hook"; then
        : # Will be replaced atomically by mv below (no early unlink).
      else
        if is_foreign_prior "$prior" "$hook"; then
          if prior_compatible_with_dest "$dest" "$prior"; then
            : # Keep existing prior; install wrapper over dest.
          else
            echo "ensure-githooks-chain: refusing to replace existing foreign prior $prior" >&2
            return 1
          fi
        else
          replace_prior_with "$dest" 1 || {
            echo "ensure-githooks-chain: failed to preserve foreign symlink $dest" >&2
            return 1
          }
        fi
      fi
    elif [[ -f "$dest" ]] && ! is_ensure_wrapper "$dest"; then
      if is_foreign_prior "$prior" "$hook"; then
        if prior_compatible_with_dest "$dest" "$prior"; then
          : # Keep existing prior.
        else
          echo "ensure-githooks-chain: refusing to replace existing foreign prior $prior" >&2
          return 1
        fi
      else
        # Preserve foreign hooks (executable or disabled) with original mode.
        replace_prior_with "$dest" 0 || {
          echo "ensure-githooks-chain: failed to preserve foreign hook $dest" >&2
          return 1
        }
      fi
    fi
    # If dest is already our wrapper, leave any existing foreign .ensure-prior intact.

    # Stage then atomic mv over dest — no unlink gap before replacement.
    tmp="$(mktemp "$git_hooks/.${hook}.ensure.XXXXXX")" || return 1
    # Explicit status: when install is called from `if`, errexit is off here.
    if ! cat >"$tmp" <<'EOF'
#!/usr/bin/env bash
# @ensure-githooks-chain
# Chain preserved common-dir hook (if any), then this worktree's .githooks.
set -euo pipefail
hook_name="$(basename "$0")"
hooks_dir="$(CDPATH= cd "$(dirname "$0")" && pwd)"
prior="$hooks_dir/${hook_name}.ensure-prior"

HOOK_STDIN=""
if [[ "$hook_name" == "pre-push" ]]; then
  HOOK_STDIN="$(cat || true)"
fi

run_hook() {
  if [[ "$hook_name" == "pre-push" ]]; then
    # Empty stdin must be true EOF (not a blank here-string line).
    if [[ -n "$HOOK_STDIN" ]]; then
      "$@" <<<"$HOOK_STDIN"
    else
      "$@" </dev/null
    fi
  else
    "$@"
  fi
}

# Only chain an executable prior (disabled hooks / directories stay out).
# Execute the prior (honor shebang) from the worktree cwd. Private run dir
# named $hook_name preserves basename; sibling helpers are symlinked in so
# dirname "$0" still finds them. Per-invocation dir avoids races.
if [[ -x "$prior" && ! -d "$prior" ]]; then
  prior_abs="$(CDPATH= cd "$(dirname "$prior")" && pwd)/$(basename "$prior")"
  run_dir="$(mktemp -d "$hooks_dir/.ensure-run.XXXXXX")"
  cleanup_run_dir() { rm -rf "$run_dir"; }
  trap cleanup_run_dir EXIT
  # Symlink sibling helpers (not our wrappers / priors / locks).
  for _sib in "$hooks_dir"/*; do
    [[ -e "$_sib" || -L "$_sib" ]] || continue
    _base="$(basename "$_sib")"
    case "$_base" in
      pre-push|commit-msg|*.ensure-prior|.ensure-*|*.lock|.*ensure*) continue ;;
    esac
    ln -s "$_sib" "$run_dir/$_base"
  done
  ln -sfn "$prior_abs" "$run_dir/$hook_name"
  run_hook "$run_dir/$hook_name" "$@"
  cleanup_run_dir
  trap - EXIT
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
    then
      rm -f "$tmp"
      echo "ensure-githooks-chain: failed to write wrapper staging file $tmp" >&2
      return 1
    fi
    chmod +x "$tmp" || {
      rm -f "$tmp"
      return 1
    }
    mv -f "$tmp" "$dest" || {
      rm -f "$tmp"
      return 1
    }
  done

  release_hooks_lock
  trap - RETURN EXIT INT TERM HUP
  return 0
}

# Hook names Git (or documented git-p4) may invoke — we forward these into Cursor.
# Other executables in the common hooks dir (helpers, tooling) are skipped, not
# a heal abort: aborting left wrappers installed while Cursor's marker/chain stayed stale.
is_standard_git_hook_name() {
  case "$1" in
    applypatch-msg|pre-applypatch|post-applypatch|pre-commit|pre-merge-commit|\
    prepare-commit-msg|commit-msg|post-commit|pre-rebase|post-checkout|post-merge|\
    pre-push|pre-receive|update|post-receive|post-update|reference-transaction|\
    push-to-checkout|pre-auto-gc|post-rewrite|sendemail-validate|fsmonitor-watchman|\
    post-index-change|proc-receive|\
    p4-changelist|p4-prepare-changelist|p4-post-changelist|p4-pre-submit)
      return 0
      ;;
    *)
      return 1
      ;;
  esac
}

# True when $cursor_dir/$1 is already a dispatcher link (or absent).
# Assign hook before entry — same-line local init reuses caller's $hook in Bash.
cursor_hook_is_dispatcher_or_absent() {
  local hook
  local entry
  local target
  hook="$1"
  entry="$cursor_dir/$hook"
  [[ -e "$entry" || -L "$entry" ]] || return 0
  [[ -L "$entry" ]] || return 1
  target="$(readlink "$entry")"
  [[ "$target" == ".dispatcher" || "$target" == "$cursor_dir/.dispatcher" ]]
}

# True when a common-dir hook should be forwarded into Cursor (Git would run it).
common_hook_is_active() {
  local f="$1"
  # Must exist and be executable after symlink resolution; dangling/non-exec skip.
  [[ -e "$f" && -x "$f" && ! -d "$f" ]]
}

# Explicit status checks: when called from `if`, bash disables errexit for the
# function body, so mid-heal write/symlink failures must return non-zero.
heal_cursor_agent_hooks() {
  local hook entry base

  if [[ ! -d "$cursor_dir" ]]; then
    return 1
  fi

  # Only heal our encoded dir (never a sibling's).
  if ! is_this_repo_encoded_dir "$cursor_dir"; then
    echo "ensure-githooks-chain: refusing to heal non-encoded cursor dir $cursor_dir" >&2
    return 1
  fi

  # Refuse to retarget a foreign checkout's wrapper.
  if [[ -f "$cursor_dir/.cursor-original-hooks-path" ]]; then
    local orig
    orig="$(tr -d '\n' <"$cursor_dir/.cursor-original-hooks-path")"
    if [[ -n "$orig" ]]; then
      case "$orig" in
        "$githooks"|"$git_hooks"|".githooks"|".git/hooks"|"$root/.git/hooks") ;;
        *)
          echo "ensure-githooks-chain: refusing to heal foreign marker on encoded dir (original=$orig)" >&2
          return 1
          ;;
      esac
    fi
  fi

  if [[ ! -x "$cursor_dir/.dispatcher" ]]; then
    echo "ensure-githooks-chain: $cursor_dir exists but .dispatcher missing" >&2
    return 1
  fi

  # Abort before ANY mutation when a non-dispatcher *standard* git/p4 hook would
  # be clobbered. Sidecars (e.g. commit-msg.cursor.co-author) are skipped.
  # Non-hook executables in common-dir (helpers) are ignored — never abort heal.
  for hook in applypatch-msg pre-applypatch post-applypatch pre-commit pre-merge-commit \
      prepare-commit-msg commit-msg post-commit pre-rebase post-checkout post-merge \
      pre-push pre-receive update post-receive post-update reference-transaction \
      push-to-checkout pre-auto-gc post-rewrite sendemail-validate fsmonitor-watchman \
      post-index-change proc-receive \
      p4-changelist p4-prepare-changelist p4-post-changelist p4-pre-submit; do
    if ! cursor_hook_is_dispatcher_or_absent "$hook"; then
      echo "ensure-githooks-chain: refusing to overwrite non-dispatcher Cursor hook $cursor_dir/$hook" >&2
      return 1
    fi
  done

  # Pre-validate common-dir actives we would forward (standard names only).
  # Unknown/helper names: skip (do not abort — that left wrappers installed while
  # Cursor marker/chain stayed unchanged and dropped *.ensure-prior from the path).
  if [[ -d "$git_hooks" ]]; then
    for entry in "$git_hooks"/*; do
      [[ -e "$entry" || -L "$entry" ]] || continue
      base="$(basename "$entry")"
      case "$base" in
        *.ensure-prior|.ensure-*|*.lock|.*ensure*|*.sample|*.cursor.*) continue ;;
      esac
      common_hook_is_active "$entry" || continue
      is_standard_git_hook_name "$base" || continue
      if ! cursor_hook_is_dispatcher_or_absent "$base"; then
        echo "ensure-githooks-chain: refusing to overwrite non-dispatcher Cursor hook $cursor_dir/$base" >&2
        return 1
      fi
    done
  fi

  # Link only after validation. Re-check before each ln (TOCTOU).
  # Write the marker *after* all links succeed so a mid-heal ln failure does not
  # leave Cursor pointed at new wrappers with a partially updated link set.
  link_cursor_dispatcher() {
    local name="$1"
    if ! is_standard_git_hook_name "$name"; then
      return 0
    fi
    if ! cursor_hook_is_dispatcher_or_absent "$name"; then
      echo "ensure-githooks-chain: refusing to overwrite non-dispatcher Cursor hook $cursor_dir/$name" >&2
      return 1
    fi
    # Explicit status: called from `if !`, so errexit is off in this body.
    if ! ln -sfn .dispatcher "$cursor_dir/$name"; then
      echo "ensure-githooks-chain: failed to link $cursor_dir/$name -> .dispatcher" >&2
      return 1
    fi
  }

  for hook in pre-push commit-msg prepare-commit-msg; do
    if ! link_cursor_dispatcher "$hook"; then
      return 1
    fi
  done
  if [[ -d "$git_hooks" ]]; then
    for entry in "$git_hooks"/*; do
      [[ -e "$entry" || -L "$entry" ]] || continue
      base="$(basename "$entry")"
      case "$base" in
        *.ensure-prior|.ensure-*|*.lock|.*ensure*|*.sample|*.cursor.*) continue ;;
      esac
      common_hook_is_active "$entry" || continue
      is_standard_git_hook_name "$base" || continue
      if ! link_cursor_dispatcher "$base"; then
        return 1
      fi
    done
  fi

  # Point Cursor at the common-dir wrappers so *.ensure-prior still runs.
  if ! printf '%s\n' "$git_hooks" >"$cursor_dir/.cursor-original-hooks-path"; then
    echo "ensure-githooks-chain: failed to write $cursor_dir/.cursor-original-hooks-path" >&2
    return 1
  fi
  return 0
}

# --- main: eligibility before mutating shared hooks ---
current_hooks_path="$(get_configured_hooks_path)"
cursor_dir_exists=0
[[ -d "$cursor_dir" ]] && cursor_dir_exists=1

if ! hooks_path_eligible_for_repair "$current_hooks_path"; then
  echo "ensure-githooks-chain: active hooksPath '$current_hooks_path' is foreign; leaving it unchanged (wrappers not installed)" >&2
  echo "ensure-githooks-chain: push.default=$(git config --local --get push.default 2>/dev/null || echo '(none)')"
  echo "ensure-githooks-chain: core.hooksPath=$(git config --get --path core.hooksPath 2>/dev/null || echo '(none)')"
  exit 1
fi

# Prefer simple so a wrong upstream cannot silently update origin/main.
# Shared across worktrees is intentional. Set only after eligibility so a
# foreign hooksPath refusal does not mutate config.
git config --local push.default simple

# Call directly under set -e (not `if !`) so write failures abort the script.
install_git_hooks_wrappers

if [[ "$cursor_dir_exists" -eq 1 ]]; then
  if ! heal_cursor_agent_hooks; then
    # Cursor dir exists but cannot be healed — do not bypass it via wrappers.
    echo "ensure-githooks-chain: Cursor heal failed; leaving core.hooksPath unchanged" >&2
    exit 1
  fi
  # Outside `if` so set -e applies to hooksPath writes.
  set_configured_hooks_path "$cursor_dir"
else
  # No Cursor dir yet — point at common-dir wrappers (priors still chained).
  set_configured_hooks_path "$git_hooks"
fi

echo "ensure-githooks-chain: push.default=$(git config --local --get push.default)"
echo "ensure-githooks-chain: core.hooksPath=$(git config --get --path core.hooksPath 2>/dev/null || echo '(none)')"
echo "ensure-githooks-chain: hooksPath scope worktree=$(git config --worktree --get core.hooksPath 2>/dev/null || echo '(none)') local=$(git config --local --get core.hooksPath 2>/dev/null || echo '(none)')"
if [[ -f "$cursor_dir/.cursor-original-hooks-path" ]]; then
  echo "ensure-githooks-chain: cursor original=$(tr -d '\n' <"$cursor_dir/.cursor-original-hooks-path")"
  echo "ensure-githooks-chain: cursor pre-push=$(readlink -f "$cursor_dir/pre-push" 2>/dev/null || ls -l "$cursor_dir/pre-push" 2>/dev/null || echo '(none)')"
fi
echo "ensure-githooks-chain: git hooks dir=$git_hooks"
echo "ensure-githooks-chain: .git/hooks wrappers: $(ls "$git_hooks/pre-push" "$git_hooks/commit-msg" 2>/dev/null | xargs -n1 basename | paste -sd' ' -)"
