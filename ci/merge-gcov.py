#!/usr/bin/env python3
"""Merge per-binary gcov notes for spa headers into one line-hit summary.

Header-only libraries embed coverage in each TU's .gcda. Running gcov on
tester and demo_tidy_surface would otherwise overwrite the same basenames.
This script:

  1. Runs llvm-cov gcov / gcov per stem from the repo root with -p
  2. Moves the produced *.gcov files into a private subdirectory
  3. Unions hits by source path + line (sum of execution counts)
  4. Prints a spallocator/ summary

Env:
  OBJDIR   object directory containing *.gcda (required)
  STEMS    whitespace-separated binary stems (required)
  ROOT     repo root (default: cwd) — gcov must run here so Source: paths resolve
  FILTER   path substring to keep (default: spallocator/)
  IS_CLANG yes|no (default: auto-detect via llvm-cov)
  LLVM_COV optional path or command name for llvm-cov (from configure /
           config.mk). Consulted only when IS_CLANG is yes — Apple Clang
           often has llvm-cov only via xcrun, which configure records here.
           Ignored for GCC so a stale Clang config.mk cannot force llvm-cov.
  OUT_TXT  optional path for the plain-text report (also printed to stdout)
  OUT_MD   optional path for GitHub-flavored markdown (job summary / artifact)
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path


LINE_RE = re.compile(r"^\s*([^:]+):\s*(\d+):(.*)$")


def resolve_gcov_stem(objdir: Path, stem: str) -> str:
    """Map binary name to the on-disk gcov stem (Clang often uses name-name)."""
    for path in (objdir / f"{stem}.gcda", objdir / f"{stem}-{stem}.gcda"):
        if path.is_file():
            return path.stem
    raise SystemExit(f"no .gcda for stem {stem!r} under {objdir}")


def resolve_gcov_tool(is_clang: bool, root: Path | None = None) -> list[str]:
    """Pick llvm-cov gcov when available; otherwise plain gcov.

    For Clang builds only: prefer LLVM_COV from the environment when set
    (absolute path or bare name from configure / config.mk — needed on Apple
    Clang where llvm-cov is often only reachable via xcrun). Else prefer
    unversioned llvm-cov on PATH (clang-builder). Else pick the highest
    llvm-cov-N on PATH (18…N). Fall back to host gcov for non-Clang /
    missing-llvm environments. Never consult LLVM_COV when is_clang is false.

    Relative LLVM_COV paths are resolved against ``root`` (the same directory
    used as cwd for gcov) and returned as absolute paths so launch matches
    validation even when the Python process cwd differs from ROOT.
    """
    base = (root if root is not None else Path.cwd()).resolve()

    def _absolute_exe(path: str) -> str:
        p = Path(path)
        if not p.is_absolute():
            p = (base / p).resolve()
        else:
            p = p.resolve()
        if not (p.is_file() and os.access(p, os.X_OK)):
            raise SystemExit(f"LLVM_COV={path!r} is not an executable file")
        return str(p)

    if is_clang:
        llvm_cov = os.environ.get("LLVM_COV", "").strip()
        if llvm_cov:
            if os.path.isabs(llvm_cov) or os.sep in llvm_cov:
                return [_absolute_exe(llvm_cov), "gcov"]
            found = shutil.which(llvm_cov)
            if found is None:
                raise SystemExit(f"LLVM_COV={llvm_cov!r} not found on PATH")
            return [str(Path(found).resolve()), "gcov"]

        found = shutil.which("llvm-cov")
        if found is not None:
            return [str(Path(found).resolve()), "gcov"]
        versioned: list[tuple[int, str]] = []
        for directory in os.environ.get("PATH", "").split(os.pathsep):
            if not directory:
                continue
            try:
                entries = os.listdir(directory)
            except OSError:
                continue
            for entry in entries:
                m = re.fullmatch(r"llvm-cov-(\d+)", entry)
                if not m:
                    continue
                path = os.path.join(directory, entry)
                if os.path.isfile(path) and os.access(path, os.X_OK):
                    versioned.append((int(m.group(1)), path))
        if versioned:
            # Sort by version only (stable) so equal versions keep PATH order.
            versioned.sort(key=lambda item: item[0], reverse=True)
            return [str(Path(versioned[0][1]).resolve()), "gcov"]
    # Plain GNU gcov has no "gcov" subcommand (that is llvm-cov only).
    # Use abspath (not resolve) so a gcov→llvm-cov symlink keeps a gcov argv0 /
    # wrapper path; resolve() to llvm-cov would drop gcov mode.
    found_gcov = shutil.which("gcov")
    if found_gcov is not None:
        return [os.path.abspath(found_gcov)]
    raise SystemExit("neither llvm-cov nor gcov found on PATH")


def run_gcov(root: Path, objdir: Path, stem: str, out_dir: Path, is_clang: bool) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    gcov_stem = resolve_gcov_stem(objdir, stem)

    # -p preserves path in the .gcov filename so headers from two TUs don't clash
    # when we later move them. Must run with cwd=root so Source: relative paths open.
    cmd = [*resolve_gcov_tool(is_clang, root=root), "-p", "-o", str(objdir), gcov_stem]
    subprocess.run(
        cmd,
        cwd=root,
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    # Move everything this run produced into out_dir (isolate per stem).
    for gcov in root.glob("*.gcov"):
        dest = out_dir / gcov.name
        if dest.exists():
            dest.unlink()
        gcov.rename(dest)


def parse_gcov_file(path: Path) -> tuple[str, dict[int, int]]:
    """Return (source_path, {line: hits})."""
    source = ""
    hits: dict[int, int] = {}
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = LINE_RE.match(raw)
        if not m:
            continue
        count_s, line_s, rest = m.group(1).strip(), m.group(2), m.group(3)
        line = int(line_s)
        if line == 0:
            if rest.startswith("Source:"):
                source = rest.split(":", 1)[1].strip()
            continue
        if count_s == "-":
            continue
        # ##### = never executed; ===== = never-executed exception-only (GCC).
        # setdefault: later unexecuted template sections must not clobber a hit.
        if count_s in ("#####", "====="):
            hits.setdefault(line, 0)
            continue
        count_s = count_s.rstrip("*")
        try:
            count = int(count_s)
        except ValueError:
            continue
        # Template-instantiation repeats can re-list the same line; take max so
        # an uncovered specialization cannot overwrite a covered aggregate.
        prev = hits.get(line)
        hits[line] = count if prev is None else max(prev, count)
    return source, hits


def normalize_source(source: str, root: Path) -> str:
    """Map a gcov Source: path to a repo-relative POSIX key under root.

    Absolute paths that merely contain the checkout directory name (e.g.
    …/slab-pool-allocator/test/…) must not pass a substring FILTER of
    ``spallocator/``. Outside-root paths keep an absolute key so a traversal
    like ``../spallocator/…`` cannot become a false FILTER hit via lstrip.
    """
    key = source.replace("\\", "/")
    path = Path(key)
    root_res = root.resolve()
    try:
        if not path.is_absolute():
            path = (root_res / path).resolve()
        else:
            path = path.resolve()
    except OSError:
        return key
    try:
        return path.relative_to(root_res).as_posix()
    except ValueError:
        # Outside root — absolute POSIX form (never strip ``../``).
        return path.as_posix()


def merge_dir(
    gcov_dir: Path,
    filter_sub: str,
    merged: dict[str, dict[int, int]],
    root: Path,
) -> None:
    for gcov in gcov_dir.glob("*.gcov"):
        source, hits = parse_gcov_file(gcov)
        if not source or not hits:
            continue
        key = normalize_source(source, root)
        if filter_sub.endswith("/"):
            keep = key == filter_sub[:-1] or key.startswith(filter_sub)
        else:
            keep = key == filter_sub or key.startswith(filter_sub + "/")
        if not keep:
            continue
        bucket = merged.setdefault(key, {})
        for line, count in hits.items():
            bucket[line] = bucket.get(line, 0) + count


def _display_name(source: str) -> str:
    idx = source.rfind("spallocator/")
    if idx >= 0:
        return source[idx:]
    return source


def _format_text(rows: list[tuple[str, int, int, float]], total_hit: int, total_inst: int) -> str:
    width = min(72, max((len(s) for s, _, _, _ in rows), default=10))
    lines = [
        f"{'File':<{width}}  Lines",
        "-" * (width + 18),
    ]
    for source, hit, inst, pct in rows:
        disp = source
        if len(disp) > width:
            disp = "…" + disp[-(width - 1) :]
        lines.append(f"{disp:<{width}}  {hit:4d}/{inst:<4d}  {pct:5.1f}%")
    lines.append("-" * (width + 18))
    pct = (100.0 * total_hit / total_inst) if total_inst else 100.0
    lines.append(f"{'TOTAL':<{width}}  {total_hit:4d}/{total_inst:<4d}  {pct:5.1f}%")
    return "\n".join(lines) + "\n"


def _format_markdown(
    rows: list[tuple[str, int, int, float]], total_hit: int, total_inst: int
) -> str:
    pct = (100.0 * total_hit / total_inst) if total_inst else 100.0
    lines = [
        "## Coverage (`spallocator/`)",
        "",
        f"**Total: {total_hit}/{total_inst} lines ({pct:.1f}%)**",
        "",
        "| File | Hit | Instr | % |",
        "| --- | ---: | ---: | ---: |",
    ]
    for source, hit, inst, file_pct in rows:
        safe = source.replace("|", "\\|")
        lines.append(f"| `{safe}` | {hit} | {inst} | {file_pct:.1f} |")
    lines.append("")
    return "\n".join(lines)


def summarize(merged: dict[str, dict[int, int]]) -> int:
    total_inst = 0
    total_hit = 0
    rows: list[tuple[str, int, int, float]] = []
    for source, lines in sorted(merged.items()):
        inst = len(lines)
        hit = sum(1 for c in lines.values() if c > 0)
        total_inst += inst
        total_hit += hit
        pct = (100.0 * hit / inst) if inst else 100.0
        rows.append((_display_name(source), hit, inst, pct))

    text = _format_text(rows, total_hit, total_inst)
    print(text, end="")

    out_txt = os.environ.get("OUT_TXT", "").strip()
    if out_txt:
        Path(out_txt).write_text(text, encoding="utf-8")

    out_md = os.environ.get("OUT_MD", "").strip()
    if out_md:
        Path(out_md).write_text(
            _format_markdown(rows, total_hit, total_inst), encoding="utf-8"
        )

    return 0 if total_inst > 0 else 1


def main() -> int:
    objdir = Path(os.environ.get("OBJDIR", "")).resolve()
    if not objdir.is_dir():
        print("OBJDIR must be set to the coverage object directory", file=sys.stderr)
        return 2
    stems = os.environ.get("STEMS", "").split()
    if not stems:
        print("STEMS must list coverage binary stems", file=sys.stderr)
        return 2
    root = Path(os.environ.get("ROOT", os.getcwd())).resolve()
    filter_sub = os.environ.get("FILTER", "spallocator/")
    is_clang_env = os.environ.get("IS_CLANG", "").lower()
    if is_clang_env in ("yes", "true", "1"):
        is_clang = True
    elif is_clang_env in ("no", "false", "0"):
        is_clang = False
    else:
        is_clang = shutil.which("llvm-cov") is not None

    # Drop any stale root-level .gcov from a previous interrupted run.
    for stale in root.glob("*.gcov"):
        stale.unlink()

    work = objdir / "_gcov_merge"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)

    merged: dict[str, dict[int, int]] = {}
    for stem in stems:
        out = work / stem
        print(f"  GCOV    {stem}", flush=True)
        run_gcov(root, objdir, stem, out, is_clang=is_clang)
        merge_dir(out, filter_sub, merged, root)

    if not merged:
        print(f"No {filter_sub} coverage lines found after merge", file=sys.stderr)
        return 1
    return summarize(merged)


if __name__ == "__main__":
    sys.exit(main())
