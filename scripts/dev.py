"""Daily build shortcuts: incremental, clean rebuild, fresh tree, shaders only, clean.

Not a gate: output streams to the console and nothing is written to logs/validation.
Configure reuses the identity/configure commands from workflow/build-checks.json, so the
build trees stay identical to what scripts/build_checks.py produces.

  python scripts/dev.py build   [-c debug|release|all] [--test] [--no-gpu]   incremental
  python scripts/dev.py rebuild [-c ...] [--test]                            clean-first, full recompile
  python scripts/dev.py fresh   [-c ...] [--test]                            delete tree, configure, build
  python scripts/dev.py shaders [-c ...]                                     rebuild changed GLSL variants
  python scripts/dev.py clean   [-c ...]                                     delete build/<config>
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import time
from pathlib import Path

from validation import build_identity as build_id_mod
from validation import build_validation as p0
from build_checks import load_local_paths
from validation.build_budget import BuildBudget

REPO = Path(__file__).resolve().parent.parent
OUT = REPO / 'build'
CONFIGS = {'debug': ['Debug'], 'release': ['RelWithDebInfo'], 'all': ['Debug', 'RelWithDebInfo']}
SHADER_TARGET = 'ar_engine_shaders'


def run(argv: list[str], env: dict[str, str], *, priority: int = 0) -> None:
    print(f'\n> {" ".join(argv)}', flush=True)
    if subprocess.run(argv, cwd=REPO, env=env, creationflags=priority).returncode != 0:
        raise SystemExit(f'dev: failed: {argv[0]} {argv[1] if len(argv) > 1 else ""}')


def configure(config: str, env: dict[str, str]) -> None:
    """Identity sidecar + CMake configure, taken from the gate's command table."""
    table = p0.load_table(REPO / 'workflow' / 'build-checks.json')
    values = p0.substitutions(REPO, OUT, env)
    commands = {command['id']: command for command in table['commands']}
    ids = [f'identity-{config}', f'configure-{config}']
    if not (OUT / 'metadata' / 'toolchain.json').is_file():
        ids.insert(0, 'toolchain-record')
    if not (OUT / 'metadata' / 'dependencies.json').is_file():
        ids.insert(1 if ids[0] == 'toolchain-record' else 0, 'dependencies-record')
    for command_id in ids:
        run([p0.expand(part, values) for part in commands[command_id]['argv']], env)


def stale_tree(config: str) -> bool:
    """True when the cache was generated for another source path (e.g. the repo was moved)."""
    cache = OUT / config / 'CMakeCache.txt'
    for line in cache.read_text(encoding='utf-8', errors='replace').splitlines():
        if line.startswith('CMAKE_HOME_DIRECTORY:INTERNAL='):
            return Path(line.split('=', 1)[1]).as_posix().lower() != REPO.as_posix().lower()
    return True


def build(config: str, env: dict[str, str], budget: BuildBudget, *extra: str) -> None:
    if (OUT / config / 'CMakeCache.txt').is_file() and stale_tree(config):
        print(f'\nbuild/{config} was configured for another source path; regenerating it', flush=True)
        remove(OUT / config)
        build_id_mod.remove_completion_receipt(OUT, config)
    if not (OUT / config / 'CMakeCache.txt').is_file() or '--target' not in extra:
        configure(config, env)
    child_env = env.copy()
    argv = ['cmake', '--build', str(OUT / config), '--config', config, *extra]
    targets = build_id_mod.extract_build_targets(argv)
    clean_first = '--clean-first' in argv
    build_id_mod.invalidate_completion_receipt(
        OUT, config, status='in_progress', reason='dev.py build',
        targets=targets, clean_first=clean_first,
    )
    try:
        run(budget.build(argv, child_env), child_env, priority=budget.priority)
    except KeyboardInterrupt:
        build_id_mod.invalidate_completion_receipt(
            OUT, config, status='interrupted', reason='dev.py interrupted',
            targets=targets, clean_first=clean_first,
        )
        raise
    except BaseException:
        build_id_mod.invalidate_completion_receipt(
            OUT, config, status='failed', reason='dev.py failed',
            targets=targets, clean_first=clean_first,
        )
        raise
    build_id_mod.record_completion_receipt(
        OUT, config, complete_build=(len(targets) == 0),
        clean_first=clean_first, targets=targets, command_id='dev.py',
    )


def test(config: str, env: dict[str, str], budget: BuildBudget) -> None:
    argv = ['ctest', '--test-dir', str(OUT / config), '-C', config, '--output-on-failure']
    run(budget.test(argv + (['-LE', 'gpu'] if budget.no_gpu else [])), env)


def remove(path: Path) -> None:
    if path.exists():
        print(f'\n> remove {path}', flush=True)
        shutil.rmtree(path)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('action', choices=('build', 'rebuild', 'fresh', 'shaders', 'clean'))
    parser.add_argument('-c', '--config', choices=tuple(CONFIGS), default='debug')
    parser.add_argument('--performance', action='store_true',
                        help='normal build priority and up to 8 workers (default balanced: up to 4)')
    parser.add_argument('-j', '--jobs', type=int, help='lower the automatic compiler worker limit')
    parser.add_argument('--test', action='store_true', help='run CTest after building')
    parser.add_argument('--no-gpu', action='store_true', help='with --test, skip cases labelled gpu')
    args = parser.parse_args(argv)

    load_local_paths(REPO)
    env = p0.sanitized_environment()
    started = time.monotonic()
    try:
        budget = BuildBudget(jobs=args.jobs, no_gpu=args.no_gpu, test_jobs=1, performance=args.performance)
        for config in CONFIGS[args.config]:
            print(f'\n==== {args.action} {config} ====', flush=True)
            if args.action == 'clean':
                remove(OUT / config)
                build_id_mod.remove_completion_receipt(OUT, config)
                continue
            if args.action == 'shaders':
                build(config, env, budget, '--target', SHADER_TARGET)
                continue
            if args.action == 'fresh':
                remove(OUT / config)
                build_id_mod.remove_completion_receipt(OUT, config)
            extra = ['--clean-first'] if args.action == 'rebuild' else []
            if args.action == 'build' and not args.test:
                extra = ['--target', 'ar_engine']
            build(config, env, budget, *extra)
            if args.test:
                test(config, env, budget)
    except (p0.TableError, OSError, ValueError) as error:
        print(f'dev: {error}', file=sys.stderr)
        return 1
    print(f'\n==== done in {time.monotonic() - started:.0f}s ====')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
