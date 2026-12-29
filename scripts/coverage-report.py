#!/usr/bin/env python3
"""Aggregate GCC 16 gcov JSON v2 coverage across all .gcda files in a build dir."""

from __future__ import annotations

import argparse
import json
import os
import platform
import subprocess
import sys
from collections import defaultdict
from pathlib import Path


def compress_ranges(lines: list[int]) -> str:
    if not lines:
        return "-"
    lines = sorted(lines)
    ranges: list[str] = []
    start = prev = lines[0]
    for ln in lines[1:]:
        if ln == prev + 1:
            prev = ln
            continue
        ranges.append(str(start) if start == prev else f"{start}-{prev}")
        start = prev = ln
    ranges.append(str(start) if start == prev else f"{start}-{prev}")
    return ", ".join(ranges)


def main() -> int:
    parser = argparse.ArgumentParser(description="Report Gruagach gcov coverage")
    parser.add_argument("--build-dir", required=True, help="CMake coverage build directory")
    parser.add_argument("--repo-root", required=True, help="Repository root directory")
    parser.add_argument("--gcov", default="gcov", help="gcov binary (e.g. gcov-16)")
    parser.add_argument("--min-line-cov", type=float, default=0.0, help="Fail if total line coverage is below this %%")
    parser.add_argument("--json-out", default="", help="Optional path to write JSON summary")
    args = parser.parse_args()

    build_dir = Path(args.build_dir).resolve()
    repo_root = Path(args.repo_root).resolve()

    gcda_files = sorted(build_dir.rglob("*.gcda"))
    if not gcda_files:
        print(f"ERROR: No .gcda files found under {build_dir}", file=sys.stderr)
        return 1

    # Maps repo-relative file path -> line_no -> max hit count
    line_hits: dict[str, dict[int, int]] = defaultdict(dict)
    # Maps repo-relative file path -> (line_no, branch_idx) -> hit (bool)
    branch_hits: dict[str, dict[tuple[int, int], bool]] = defaultdict(dict)
    # Maps repo-relative file path -> func_name -> hit (bool)
    func_hits: dict[str, dict[str, bool]] = defaultdict(dict)

    allowed_prefixes = ("src/", "include/gruagach/")

    for gcda in gcda_files:
        proc = subprocess.run(
            [args.gcov, "--json-format", "--branch-probabilities", "--stdout", str(gcda)],
            cwd=str(build_dir),
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            print(f"WARNING: {args.gcov} failed for {gcda}: {proc.stderr.strip()}", file=sys.stderr)
            continue

        for raw_line in proc.stdout.splitlines():
            raw_line = raw_line.strip()
            if not raw_line:
                continue
            data = json.loads(raw_line)
            for fobj in data.get("files", []):
                raw_path = fobj["file"].replace("\\", "/")
                fpath = Path(raw_path)
                if not fpath.is_absolute():
                    fpath = (build_dir / fpath).resolve()
                else:
                    fpath = fpath.resolve()

                try:
                    rel = fpath.relative_to(repo_root).as_posix()
                except ValueError:
                    continue

                if not rel.startswith(allowed_prefixes):
                    continue

                lh = line_hits[rel]
                bh = branch_hits[rel]
                fh = func_hits[rel]

                for fn in fobj.get("functions", []):
                    fname = fn.get("demangled_name") or fn.get("name", "")
                    if fname:
                        fh[fname] = fh.get(fname, False) or (fn.get("execution_count", 0) > 0)

                for line in fobj.get("lines", []):
                    lno = int(line["line_number"])
                    cnt = int(line.get("count", 0))
                    lh[lno] = lh.get(lno, 0) + cnt

                    for bidx, br in enumerate(line.get("branches", [])):
                        key = (lno, bidx)
                        bh[key] = bh.get(key, False) or (int(br.get("count", 0)) > 0)

    if not line_hits:
        print("ERROR: No Gruagach source/header coverage records extracted.", file=sys.stderr)
        return 1

    print(f"\n=== Gruagach Coverage Summary ({platform.system()} {platform.machine()}) ===")
    header = f"{'File':<42} {'Lines':>14} {'Line%':>7} {'Branch%':>8} {'Func%':>7}  Uncovered lines"
    print(header)
    print("-" * len(header))

    total_lines = total_lines_hit = 0
    total_branches = total_branches_hit = 0
    total_funcs = total_funcs_hit = 0

    file_reports = []
    for rel in sorted(line_hits.keys()):
        lh = line_hits[rel]
        bh = branch_hits[rel]
        fh = func_hits[rel]

        n_lines = len(lh)
        n_lines_hit = sum(1 for c in lh.values() if c > 0)
        uncovered = [ln for ln, c in lh.items() if c == 0]

        n_branches = len(bh)
        n_branches_hit = sum(1 for h in bh.values() if h)

        n_funcs = len(fh)
        n_funcs_hit = sum(1 for h in fh.values() if h)

        total_lines += n_lines
        total_lines_hit += n_lines_hit
        total_branches += n_branches
        total_branches_hit += n_branches_hit
        total_funcs += n_funcs
        total_funcs_hit += n_funcs_hit

        lpct = (100.0 * n_lines_hit / n_lines) if n_lines else 100.0
        bpct = (100.0 * n_branches_hit / n_branches) if n_branches else 100.0
        fpct = (100.0 * n_funcs_hit / n_funcs) if n_funcs else 100.0

        print(
            f"{rel:<42} {n_lines_hit:>6}/{n_lines:<7} {lpct:>6.1f}% "
            f"{bpct:>7.1f}% {fpct:>6.1f}%  {compress_ranges(uncovered)}"
        )

        file_reports.append(
            {
                "file": rel,
                "lines_hit": n_lines_hit,
                "lines_total": n_lines,
                "line_pct": round(lpct, 2),
                "branches_hit": n_branches_hit,
                "branches_total": n_branches,
                "branch_pct": round(bpct, 2),
                "funcs_hit": n_funcs_hit,
                "funcs_total": n_funcs,
                "func_pct": round(fpct, 2),
                "uncovered_lines": sorted(uncovered),
            }
        )

    print("-" * len(header))
    tlpct = (100.0 * total_lines_hit / total_lines) if total_lines else 100.0
    tbpct = (100.0 * total_branches_hit / total_branches) if total_branches else 100.0
    tfpct = (100.0 * total_funcs_hit / total_funcs) if total_funcs else 100.0
    print(
        f"{'TOTAL':<42} {total_lines_hit:>6}/{total_lines:<7} {tlpct:>6.1f}% "
        f"{tbpct:>7.1f}% {tfpct:>6.1f}%"
    )

    summary = {
        "os": platform.system(),
        "arch": platform.machine(),
        "gcda_count": len(gcda_files),
        "totals": {
            "lines_hit": total_lines_hit,
            "lines_total": total_lines,
            "line_pct": round(tlpct, 2),
            "branches_hit": total_branches_hit,
            "branches_total": total_branches,
            "branch_pct": round(tbpct, 2),
            "funcs_hit": total_funcs_hit,
            "funcs_total": total_funcs,
            "func_pct": round(tfpct, 2),
        },
        "files": file_reports,
    }

    if args.json_out:
        out_path = Path(args.json_out)
        if not out_path.is_absolute():
            out_path = repo_root / out_path
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(summary, indent=2) + "\n")
        print(f"Wrote coverage JSON to {out_path}")

    if args.min_line_cov > 0.0 and tlpct < args.min_line_cov:
        print(
            f"FAIL: Total line coverage {tlpct:.2f}% is below threshold {args.min_line_cov:.2f}%",
            file=sys.stderr,
        )
        return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
