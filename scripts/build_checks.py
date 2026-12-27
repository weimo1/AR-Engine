"""Build and test the project using a configured command table.

The table is schema-checked and executed by scripts/validation/build_validation.py for local runs and CI.
Paths use ${REPO}, ${OUT}, ${VCPKG_ROOT} and ${DEPS}; ${OUT} defaults to
<repo>/build. Observed exit codes and timings go to <output>/logs/validation/results.json.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from validation import build_validation as p0
from validation.build_budget import BuildBudget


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


def fast_commands(table: dict) -> list[str]:
    """Incremental Debug build and CTest: no clean rebuild, no second configuration."""
    return [command['id'] for command in table['commands']
            if 'RelWithDebInfo' not in command['id']
            and not command['id'].startswith(('clcmd-', 'verify-inputs-'))]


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
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", default=None,
                        help="command table path (default: <repo>/workflow/build-checks.json)")
    parser.add_argument("--output-root", default=None,
                        help="root for ${OUT} (default: <repo>/build)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--phase', choices=('build', 'test'), help='incremental builds only, or clean builds and required tests')
    mode.add_argument('--fast', action='store_true',
                      help='inner loop: incremental Debug build and CTest only')
    mode.add_argument("--only", nargs="+", default=None, help="run only the named command ids")
    parser.add_argument('--test-file', action='append', type=Path, default=[],
                        help='validate a source path under tests/; does not filter the required suite')
    parser.add_argument('--no-gpu', action='store_true',
                        help='skip the CTest cases labelled gpu (no Vulkan loader or device here)')
    parser.add_argument('--jobs', type=int, default=None,
                        help='upper limit on MSVC workers (automatic memory budget, max 8)')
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

    load_local_paths(repo_root)
    try:
        tests_root = (repo_root / 'tests').resolve()
        for name in args.test_file:
            path = (repo_root / name).resolve()
            if not path.is_relative_to(tests_root) or not path.is_file():
                raise ValueError(f'Test file missing or outside tests/: {name}')
        table = p0.load_table(table_path)
        if not (args.fast or args.phase == 'build' or args.only):
            use_clean_builds(table)
        if args.no_gpu:
            without_gpu(table)
        budget = BuildBudget(args.jobs, args.test_jobs, args.no_gpu)
        only = build_commands(table) if args.phase == 'build' else args.only
        if args.fast:
            only = fast_commands(table)
        if args.phase == 'test' and not any(
            command['parser_id'] == 'ctest-junit' and command['required'] and command['expected_cases']
            for command in table['commands']
        ):
            raise ValueError('No required CTest cases declared in the command table')
        results = p0.run_table(table, repo_root, output_root, p0.sanitized_environment(), only, budget=budget)
    except (p0.TableError, ValueError, OSError) as error:
        print(f"build_checks: {error}", file=sys.stderr)
        return 1

    for entry in results["commands"]:
        marker = "ok" if entry["passed"] else "skip"
        print(f"[{marker}] {entry['id']} (exit {entry['child_exit']}, "
              f"{entry['elapsed_seconds']}s) -> {entry['log']}")
    print(f"[results] {results['results_path']}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
