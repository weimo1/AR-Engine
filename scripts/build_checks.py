"""Build and test the project using a configured command table.

The table is schema-checked and executed by scripts/validation/build_validation.py for local runs and CI.
Paths use ${REPO}, ${OUT}, ${VCPKG_ROOT} and ${DEPS}; ${OUT} defaults to
<repo>/build. Observed exit codes and timings go to <output>/logs/validation/results.json.
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import re
import subprocess
import sys
import time
from collections import deque
from pathlib import Path
from threading import Condition, Thread

sys.path.insert(0, str(Path(__file__).resolve().parent))
from validation import build_validation as p0
from validation.build_budget import BuildBudget


def _write_console(message: str) -> None:
    # Never take the Python stdout buffer lock from a potentially stalled writer.
    # The interpreter flushes that same lock during shutdown.
    if os.name == "nt" and sys.stdout.isatty():
        import msvcrt
        handle = ctypes.c_void_p(msvcrt.get_osfhandle(sys.stdout.fileno()))
        line = message + "\r\n"
        written = ctypes.c_ulong()
        ctypes.windll.kernel32.WriteConsoleW(handle, line, len(line.encode("utf-16-le")) // 2,
                                             ctypes.byref(written), None)
    else:
        os.write(sys.stdout.fileno(), (message + "\n").encode("utf-8", "replace"))


class Progress:
    """Bound console latency. The per-command logs and results remain authoritative."""

    def __init__(self, write=_write_console):
        self.write = write
        self.messages = deque(maxlen=64)
        self.ready = Condition()
        self.writer = Thread(target=self._consume, daemon=True)

    def __enter__(self):
        self.writer.start()
        return self

    def __call__(self, message):
        with self.ready:
            self.messages.append(message)
            self.ready.notify()

    def _consume(self):
        while True:
            with self.ready:
                self.ready.wait_for(lambda: self.messages)
                message = self.messages.popleft()
            if message is None:
                return
            try:
                self.write(message)
            except (OSError, ValueError, AttributeError):
                return

    def __exit__(self, *exc):
        self(None)
        self.writer.join(timeout=0.25)


def resume_tests(table: dict, config: str) -> None:
    """Revalidate the current build on both sides of a complete CTest rerun."""
    commands = {c["id"]: c for c in table["commands"]}
    verify = commands[f"verify-inputs-{config}"]
    tests = commands[f"ctest-{config}"]
    argv = tests["argv"].copy()
    argv[argv.index("--output-junit") + 1] = (
        f"${{OUT}}/logs/validation/resume-{config}/ctest-{config}.xml")
    table["commands"] = [
        dict(verify, id=f"verify-before-{config}", depends_on=[]),
        dict(commands[f"inventory-{config}"], depends_on=[f"verify-before-{config}"]),
        dict(tests, argv=argv),
        verify,
    ]


def build_commands(table: dict) -> list[str]:
    commands = {command['id']: command for command in table['commands']}
    # The clean compiler-log commands are alternate builds, not prerequisites.
    pending = [name for name, command in commands.items()
               if command['parser_id'] == 'msbuild-log' and '--build' in command['argv']]
    if not pending:
        raise ValueError('No build commands declared in the command table')
    selected = set()
    while pending:
        name = pending.pop()
        if name not in selected:
            selected.add(name)
            pending.extend(commands[name]['depends_on'])
    return [name for name in commands if name in selected]


# Focused profiles select complete test binaries. Inventory still validates every
# registered name and GPU label, even when the other executables have not been built.
AREAS = {
    "editor": (("ar_app_tests",), ("editor-", "app-", "sample-editor-workbench")),
    "render": (("ar_render_tests",), ("render-", "shader-build", "shader-reflect-")),
    "shaders": (("ar_engine_shaders",), ("shader-build", "shader-reflect-")),
    "core": (("ar_core_tests",), ("core-", "report-")),
    "assets": (("ar_assets_tests",), ("assets-", "scene-")),
    "platform": (("ar_platform_tests",), ("platform-",)),
    "rhi": (("ar_rhi_tests",), ("rhi-", "shader-shared-")),
    "runtime": (("ar_runtime_tests",), (
        "runtime-", "rhi-descriptor-heap-scene-layout", "rhi-overlay-texture-registry",
        "sample-resize", "sample-camera-view-update", "sample-static-scene-heap-",
        "sample-directional-shadow-parity", "sample-free-camera-shadows",
        "sample-debug-views-and-overlay", "sample-four-config-benchmark-parity",
        "sample-offscreen-viewport-parity", "sample-skybox-and-pbr-parity",
        "sample-transparency-mode-switch-parity", "sample-runtime-")),
}


def changed_areas(root: Path) -> list[str]:
    """Local iteration heuristic only. Shared/build changes use the broad Debug suite."""
    try:
        paths = set()
        for args in (("diff", "--no-renames", "--name-only", "HEAD"),
                     ("ls-files", "--others", "--exclude-standard")):
            paths.update(subprocess.check_output(
                ["git", *args, "-z"], cwd=root, stderr=subprocess.DEVNULL).decode().split("\0"))
    except (OSError, subprocess.CalledProcessError, UnicodeError):
        return []
    selected = set()
    for path in paths:
        if not path or path.startswith(("docs/", "openspec/", "test-output/", ".vscode/")) or path.endswith(".md"):
            continue
        parts = path.split("/")
        area = parts[1] if len(parts) > 2 and parts[0] in ("engine", "tests") else parts[0]
        area = {"triangle": "editor", "scene": "assets", "shaders": "render"}.get(area, area)
        if (area not in AREAS or path.endswith(("CMakeLists.txt", ".cmake", ".py"))
                or "/include/" in path or path.startswith(("tests/triangle/check_", "shaders/shared/"))):
            return []
        selected.add(area)
    return sorted(selected)


def incremental(table: dict, debug_only: bool, areas: list[str]) -> None:
    commands = []
    targets = sorted({t for area in areas for t in AREAS[area][0]})
    prefixes = tuple(prefix for area in areas for prefix in AREAS[area][1])
    # Two rhi-* integration cases are linked into ar_runtime_tests.
    runtime_only = AREAS["runtime"][1] if "runtime" not in areas else ()
    for command in table["commands"]:
        name = command["id"]
        if name.startswith("clcmd-") or (debug_only and name.endswith("-RelWithDebInfo")):
            continue
        command["depends_on"] = [dep.replace("clcmd-", "build-") for dep in command["depends_on"]]
        if targets and command["parser_id"] == "msbuild-log":
            command["argv"].extend(["--target", *targets])
        if prefixes and command["parser_id"] == "ctest-junit":
            names = [case for case in command["expected_cases"] if case.startswith(prefixes) and not case.startswith(runtime_only)]
            if not names:
                raise ValueError("No runnable cases for the selected area and GPU policy")
            command["expected_cases"] = names
            command["argv"].extend(["-R", "^(" + "|".join(map(re.escape, names)) + ")$"])
        commands.append(command)
    table["commands"] = commands


def use_clean_builds(table: dict) -> None:
    # The clean compiler-log build also produces the binaries consumed by CTest.
    commands = table['commands']
    clean_builds = {dependency for command in commands
                    if command['parser_id'] == 'msbuild-cl'
                    for dependency in command['depends_on']}
    incremental_builds = {command['id']: command['depends_on'] for command in commands
                          if command['id'] in clean_builds and command['parser_id'] == 'msbuild-log'}
    for command in commands:
        if command['parser_id'] == 'msbuild-cl':
            command['depends_on'] = [prerequisite for dependency in command['depends_on']
                                     for prerequisite in incremental_builds.get(dependency, [dependency])]
    referenced = {dependency for command in commands for dependency in command['depends_on']}
    table['commands'] = [command for command in commands
                         if command['id'] not in incremental_builds or command['id'] in referenced]


def without_gpu(table: dict) -> None:
    """Leave out the cases labelled `gpu` on a machine with no Vulkan loader or device."""
    for command in table['commands']:
        if command['parser_id'] == 'ctest-junit':
            skipped = set(command.get('gpu_cases', []))
            command['argv'] = [*command['argv'], '-LE', 'gpu']
            command['expected_cases'] = [name for name in command['expected_cases']
                                         if name not in skipped]


def load_local_paths(repo_root: Path) -> None:
    """Take VCPKG_ROOT / AR_P0_DEPS from the ignored CMakeUserPresets.json when unset."""
    presets = repo_root / 'CMakeUserPresets.json'
    if not presets.is_file():
        return
    for preset in json.loads(presets.read_text(encoding='utf-8')).get('configurePresets', []):
        for key, value in preset.get('environment', {}).items():
            os.environ.setdefault(key, value)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Default: incremental Debug + RelWithDebInfo and all tests.")
    parser.add_argument("--manifest", default=None,
                        help="command table path (default: <repo>/workflow/build-checks.json)")
    parser.add_argument("--output-root", default=None,
                        help="root for ${OUT} (default: <repo>/build)")
    mode = parser.add_mutually_exclusive_group()

    mode.add_argument("--full", action="store_true", help="clean rebuild both configurations and run the full suite")
    mode.add_argument("--dev", nargs="?", const="auto", choices=["auto", *AREAS],
                      help="incremental Debug for one area or infer from local changes (fallback: --fast)")
    mode.add_argument("--render", dest="dev", action="store_const", const="render",
                      help="alias for --dev render")
    parser.add_argument("--plan", action="store_true", help="show selected steps without building or testing")
    mode.add_argument('--phase', choices=('build', 'test'), help='incremental builds only, or clean builds and required tests')
    mode.add_argument('--fast', action='store_true',
                      help='inner loop: incremental Debug build and CTest only')
    mode.add_argument("--resume", choices=("Debug", "RelWithDebInfo"),
                      help="verify inputs and rerun one configuration's tests without building")
    mode.add_argument("--only", nargs="+", default=None, help="run only the named command ids")
    parser.add_argument('--test-file', action='append', type=Path, default=[],
                        help='validate a source path under tests/; does not filter the required suite')
    parser.add_argument('--no-gpu', action='store_true',
                        help='skip the CTest cases labelled gpu (no Vulkan loader or device here)')
    parser.add_argument('--performance', action='store_true',
                        help='normal build priority and up to 8 workers (default balanced: up to 4)')
    parser.add_argument('--jobs', type=int, default=None,
                        help='lower the automatic compiler worker limit')
    parser.add_argument('--test-jobs', type=int, default=None,
                        help='upper limit on CTest jobs (default cap 2 or 8 with --no-gpu)')
    args = parser.parse_args(argv)
    if args.phase == 'test' and not args.test_file:
        parser.error('--phase test requires at least one --test-file')
    if args.test_file and args.phase != 'test':
        parser.error('--test-file is only used with --phase test')

    repo_root = Path(__file__).resolve().parent.parent
    table_path = Path(args.manifest) if args.manifest else repo_root / "workflow" / "build-checks.json"
    output_root = Path(args.output_root).resolve() if args.output_root else repo_root / "build"

    if args.resume and args.manifest:
        parser.error('--resume requires the project command table')
    if args.plan:
        return execute(args, repo_root, table_path, output_root, print)
    with Progress() as report:
        return execute(args, repo_root, table_path, output_root, report)


def _run_scope(args) -> str:
    if args.resume:
        return f"tests-only-{args.resume}"
    if args.dev:
        return "dev-" + args.dev
    if args.fast:
        return "fast"
    if args.phase == "build":
        return "build-only"
    if args.only:
        return "only"
    return "full" if args.full or args.phase == "test" else "incremental"


def execute(args, repo_root, table_path, output_root, report):
    started = time.monotonic()
    load_local_paths(repo_root)
    scope = _run_scope(args)
    if args.no_gpu:
        scope += "-no-gpu"
    entered_run_table = False
    try:
        tests_root = (repo_root / 'tests').resolve()
        for name in args.test_file:
            path = (repo_root / name).resolve()
            if not path.is_relative_to(tests_root) or not path.is_file():
                raise ValueError(f'Test file missing or outside tests/: {name}')
        table = p0.load_table(table_path)
        if args.resume:
            resume_tests(table, args.resume)
        elif args.full or args.phase == 'test':
            use_clean_builds(table)
        if args.no_gpu:
            without_gpu(table)
        budget = BuildBudget(args.jobs, args.test_jobs, args.no_gpu, performance=args.performance,
                             report=report)
        only = build_commands(table) if args.phase == 'build' else args.only
        if not (args.resume or args.full or args.phase or args.only):
            areas = changed_areas(repo_root) if args.dev == "auto" else ([args.dev] if args.dev else [])
            incremental(table, bool(args.fast or args.dev), areas)
            if args.dev or args.fast:
                for command in table["commands"]:
                    if command["parser_id"] == "ctest-junit":
                        argv = command["argv"]
                        argv[argv.index("--output-junit") + 1] = (
                            f"${{OUT}}/logs/validation/{scope}/ctest-Debug.xml")
            if args.dev:
                report("[dev] " + (", ".join(areas) or "shared/unknown changes: all Debug tests"))
        if args.phase == 'test' and not any(
            command['parser_id'] == 'ctest-junit' and command['required'] and command['expected_cases']
            for command in table['commands']
        ):
            raise ValueError('No required CTest cases declared in the command table')
        report(f"[scope] {scope}")
        if args.plan:
            if only:
                unknown = set(only) - {command["id"] for command in table["commands"]}
                if unknown:
                    raise ValueError(f"Unknown commands: {sorted(unknown)}")
                only = set(only) | {dep for c in table["commands"] if c["id"] in only
                                    for dep in c["depends_on"] if dep.startswith("inventory-")}
            for command in table["commands"]:
                if only and command["id"] not in only:
                    continue
                suffix = ""
                if command["parser_id"] == "ctest-junit":
                    suffix = f" ({len(command['expected_cases'])} tests)"
                elif "--target" in command["argv"]:
                    suffix = " " + " ".join(command["argv"][command["argv"].index("--target") + 1:])
                report(command["id"] + suffix)
            return 0
        entered_run_table = True
        results = p0.run_table(table, repo_root, output_root, p0.sanitized_environment(), only,
                               budget=budget, report=report, resume=args.resume, scope=scope)
    except KeyboardInterrupt:
        report("[interrupted] See the active command log before resuming tests.")
        return 130
    except (p0.TableError, ValueError, OSError) as error:
        if not entered_run_table and not args.plan:
            p0.record_preflight_failure(output_root, str(error), scope=scope, resume=args.resume)
        report(f"build_checks: {error}")
        return 1

    report(f"[passed] {len(results['commands'])} steps in {time.monotonic() - started:.1f}s"
           f" -> {results['results_path']}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
