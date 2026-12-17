"""Structured GitHub Actions Job Summary generator for Engine CI.

Supports two subcommands:
- `build`: summarizes the Windows Build & Tests job from build/logs/validation/results.json,
  JUnit XML files, build-identity.json, and ci-preflight.json (safe if any file is missing).
- `workflow`: summarizes all Engine CI jobs, clearly distinguishing intentional docs-only skips,
  upstream-blocked skips, cancellations, failures, and successes.
"""

from __future__ import annotations

import argparse
import json
import sys
import xml.etree.ElementTree as ElementTree
from pathlib import Path


def _read_json(path: Path) -> dict | None:
    if not path.is_file():
        return None
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else None
    except (OSError, json.JSONDecodeError):
        return None


def _parse_junit(path: Path) -> dict | None:
    if not path.is_file():
        return None
    try:
        root = ElementTree.parse(path).getroot()
    except (OSError, ElementTree.ParseError):
        return None
    suite = root if root.tag == "testsuite" else root.find("testsuite")
    if suite is None:
        return None
    total = int(suite.attrib.get("tests", "0"))
    failures = int(suite.attrib.get("failures", "0")) + int(suite.attrib.get("errors", "0"))
    skipped = int(suite.attrib.get("skipped", "0"))
    failed_cases: list[str] = []
    case_statuses: dict[str, str] = {}
    for case in suite.findall(".//testcase"):
        name = case.attrib.get("name", "<unnamed>")
        if case.find("failure") is not None or case.find("error") is not None:
            failed_cases.append(name)
            case_statuses[name] = "failed"
        elif case.find("skipped") is not None:
            case_statuses[name] = "skipped"
        else:
            case_statuses[name] = "passed"
    return {
        "total": total,
        "passed": max(0, total - failures - skipped),
        "failures": failures,
        "skipped": skipped,
        "failed_cases": failed_cases,
        "case_statuses": case_statuses,
    }


def _fmt_duration(seconds: float | int | None) -> str:
    if seconds is None:
        return "N/A"
    secs = int(round(float(seconds)))
    mins, rem = divmod(secs, 60)
    return f"{mins}m {rem:02d}s" if mins else f"{rem}s"


def _failure_reason(command: dict) -> str:
    return command.get("reason") or f"exit {command.get('child_exit')}"


def render_build_summary(
    *,
    commit_sha: str,
    build_root: Path,
    cache_hit: str,
    artifact_id: str,
) -> str:
    results = _read_json(build_root / "logs" / "validation" / "results.json")
    preflight = _read_json(build_root / "logs" / "ci-preflight.json")
    id_debug = _read_json(build_root / "identity" / "Debug" / "build-identity.json")
    id_rel = _read_json(build_root / "identity" / "RelWithDebInfo" / "build-identity.json")
    junit_debug = _parse_junit(build_root / "logs" / "validation" / "ctest-Debug.xml")
    junit_rel = _parse_junit(build_root / "logs" / "validation" / "ctest-RelWithDebInfo.xml")

    cmd_by_id = {c["id"]: c for c in (results or {}).get("commands", []) if isinstance(c, dict) and "id" in c}
    lines: list[str] = [
        "## Windows Build & Tests Summary",
        "",
        f"- **Commit**: `{commit_sha}`",
        f"- **vcpkg Cache Hit**: `{cache_hit or 'unknown'}`",
        f"- **Evidence Artifact ID**: `{artifact_id or 'none'}`",
        "- **GPU Tests**: Excluded in cloud CPU runner (`--no-gpu`; no GPU result in this run)",
    ]
    if id_debug or id_rel:
        dbg_id = (id_debug or {}).get("build_id", "N/A")[:12]
        rel_id = (id_rel or {}).get("build_id", "N/A")[:12]
        lines.append(f"- **Build IDs**: Debug `{dbg_id}` / RelWithDebInfo `{rel_id}`")
    if preflight and isinstance(preflight.get("checks"), list):
        tc_summary = ", ".join(
            f"{item.get('name')}={item.get('actual', 'missing')}"
            for item in preflight["checks"]
            if item.get("name") in {"msvc_toolset", "cmake_version", "windows_sdk"}
        )
        if tc_summary:
            lines.append(f"- **Toolchain**: `{tc_summary}`")

    lines.extend([
        "",
        "| Check | Debug | RelWithDebInfo |",
        "| --- | --- | --- |",
    ])

    def _command_cell(c: dict | None) -> str:
        if not c:
            return "not run"
        status = "PASS" if c.get("passed") else f"FAIL ({_failure_reason(c)})"
        return f"{status} ({_fmt_duration(c.get('elapsed_seconds'))})"

    def _build_cell(cfg: str) -> str:
        return _command_cell(cmd_by_id.get(f"clcmd-{cfg}") or cmd_by_id.get(f"build-{cfg}"))

    def _warn_cell(cfg: str) -> str:
        c = cmd_by_id.get(f"clcmd-{cfg}") or cmd_by_id.get(f"build-{cfg}")
        if not c:
            return "N/A"
        detail = c.get("detail")
        counts = detail.get("counts") if isinstance(detail, dict) else None
        if isinstance(counts, dict) and ("warnings" in counts or "errors" in counts):
            return f"{counts.get('warnings', 0)} warn / {counts.get('errors', 0)} err"
        return "unknown (see log)"

    def _test_cell(junit: dict | None) -> str:
        if not junit:
            return "not run"
        return f"{junit['passed']}/{junit['total']} passed ({junit['failures']} failed, {junit['skipped']} skipped)"

    def _case_status(junit: dict | None, case_name: str) -> str:
        if not junit:
            return "not run"
        status = junit.get("case_statuses", {}).get(case_name)
        if status == "passed":
            return "PASS"
        if status == "failed":
            return "FAIL"
        if status == "skipped":
            return "SKIP"
        return "MISSING"

    lines.append(f"| Build | {_build_cell('Debug')} | {_build_cell('RelWithDebInfo')} |")
    lines.append(f"| Compiler Diagnostics | {_warn_cell('Debug')} | {_warn_cell('RelWithDebInfo')} |")
    lines.append(f"| CTest Inventory | {_command_cell(cmd_by_id.get('inventory-Debug'))} | {_command_cell(cmd_by_id.get('inventory-RelWithDebInfo'))} |")
    lines.append(f"| CPU Tests | {_test_cell(junit_debug)} | {_test_cell(junit_rel)} |")
    lines.append(f"| Shader Pipeline | {_case_status(junit_debug, 'shader-build-pipeline')} | {_case_status(junit_rel, 'shader-build-pipeline')} |")
    lines.append(f"| Public Headers | {_case_status(junit_debug, 'public-headers')} | {_case_status(junit_rel, 'public-headers')} |")

    failed_cmds = [c for c in (results or {}).get("commands", []) if not c.get("passed")]
    if failed_cmds:
        lines.extend(["", "### Failed Commands", ""])
        for c in failed_cmds:
            lines.append(f"- `{c.get('id')}`: `{_failure_reason(c)}` (log: `{c.get('log', 'N/A')}`)")

    all_failed_cases = []
    for cfg, junit in (("Debug", junit_debug), ("RelWithDebInfo", junit_rel)):
        if junit and junit["failed_cases"]:
            all_failed_cases.extend(f"`{cfg}`: `{name}`" for name in junit["failed_cases"])
    if all_failed_cases:
        lines.extend(["", "### Failed CTest Cases", ""])
        for item in all_failed_cases:
            lines.append(f"- {item}")

    if results is None:
        lines.extend([
            "",
            "> Note: `build/logs/validation/results.json` was not produced (the build stopped before completing the command table).",
        ])
    return "\n".join(lines) + "\n"


def _intentional_skip(event, quality, validation, requested, reason):
    return (event in {"push", "pull_request"} and quality == validation == "success"
            and requested == "false" and bool(reason.strip()))


def render_workflow_summary(
    *,
    commit_sha: str,
    event_name: str,
    code_quality: str,
    project_validation: str,
    windows_build: str,
    build_requested: str,
    skip_reason: str,
    cache_hit: str,
    artifact_id: str,
) -> str:
    def _windows_note() -> str:
        if windows_build == "skipped":
            if _intentional_skip(event_name, code_quality, project_validation, build_requested, skip_reason):
                return f"Intentional skip: {skip_reason or 'docs-only change'}"
            return "Not executed: blocked by upstream job failure or cancellation"
        if windows_build == "cancelled":
            return "Cancelled before completion"
        return f"vcpkg cache hit: `{cache_hit or 'unknown'}`, artifact ID: `{artifact_id or 'none'}`"

    lines = [
        "## Engine CI Summary",
        "",
        f"- **Commit**: `{commit_sha}`",
        f"- **Event**: `{event_name}`",
        "",
        "| Job | Status | Notes |",
        "| --- | --- | --- |",
        f"| Code Quality | `{code_quality}` | Formatting, relative include normalization & architecture rules |",
        f"| Project Validation | `{project_validation}` | Docs, OpenSpec, project integrity & Python unit tests |",
        f"| Windows Build & Tests | `{windows_build}` | {_windows_note()} |",
    ]
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="mode", required=True)

    b = sub.add_parser("build")
    b.add_argument("--commit", default="")
    b.add_argument("--build-root", type=Path, default=Path("build"))
    b.add_argument("--cache-hit", default="")
    b.add_argument("--artifact-id", default="")
    b.add_argument("--output", type=Path, required=True)

    w = sub.add_parser("workflow")
    w.add_argument("--commit", default="")
    w.add_argument("--event", default="")
    w.add_argument("--code-quality", required=True)
    w.add_argument("--project-validation", required=True)
    w.add_argument("--windows-build", required=True)
    w.add_argument("--build-requested", default="true")
    w.add_argument("--skip-reason", default="")
    w.add_argument("--cache-hit", default="")
    w.add_argument("--artifact-id", default="")
    w.add_argument("--output", type=Path, required=True)

    args = parser.parse_args(argv)
    if args.mode == "build":
        text = render_build_summary(
            commit_sha=args.commit,
            build_root=args.build_root,
            cache_hit=args.cache_hit,
            artifact_id=args.artifact_id,
        )
    else:
        text = render_workflow_summary(
            commit_sha=args.commit,
            event_name=args.event,
            code_quality=args.code_quality,
            project_validation=args.project_validation,
            windows_build=args.windows_build,
            build_requested=args.build_requested,
            skip_reason=args.skip_reason,
            cache_hit=args.cache_hit,
            artifact_id=args.artifact_id,
        )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("a", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    if args.mode == "workflow":
        if args.windows_build == "skipped":
            return int(not _intentional_skip(args.event, args.code_quality, args.project_validation,
                                             args.build_requested, args.skip_reason))
        return int(not (args.code_quality == args.project_validation == args.windows_build == "success"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
