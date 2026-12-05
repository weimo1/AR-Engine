"""Export project sources as numbered UTF-8 text bundles for external review.

Run from any directory: python <repo>/scripts/export_sources.py
Generated files live under build/source-export/<timestamp>/.
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
from pathlib import Path
import subprocess
import sys


REPO = Path(__file__).resolve().parent.parent
ROOTS = ('engine', 'shaders', 'tests', 'examples', 'editor', 'cmake')
SUFFIXES = {'.h', '.hpp', '.inl', '.cpp', '.c', '.cmake', '.glsl', '.vert',
            '.frag', '.comp', '.geom', '.tesc', '.tese', '.json'}
ROOT_FILES = {'CMakeLists.txt', 'CMakePresets.json', 'vcpkg.json',
              'vcpkg-configuration.json'}


def git(*args: str) -> str:
    result = subprocess.run(['git', '-C', str(REPO), *args], check=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return result.stdout.decode('utf-8')


def module_of(name: str) -> str:
    parts = Path(name).parts
    if len(parts) == 1:
        return 'build-config'
    return parts[1] if parts[0] == 'engine' else parts[0]


def collect(modules: list[str]) -> list[tuple[str, list[str]]]:
    # Git's standard exclusions omit generated output and local configuration.
    paths = git('ls-files', '--cached', '--others', '--exclude-standard', '-z')
    sources = []
    for name in sorted(set(paths.split('\0')) - {''}):
        path = REPO / name
        parts = Path(name).parts
        if path.is_symlink() or not path.is_file():
            continue
        if parts[0] not in ROOTS and name not in ROOT_FILES:
            continue
        if path.suffix.lower() not in SUFFIXES and path.name != 'CMakeLists.txt':
            continue
        module = module_of(name)
        if modules and module not in modules:
            continue
        # Strict decoding reports unreadable files instead of silently dropping text.
        sources.append((name, path.read_text(encoding='utf-8-sig').splitlines()))
    if not sources:
        raise ValueError('No matching source files. Check --modules names.')
    return sources


def export(sources: list[tuple[str, list[str]]], limit: int, destination: Path,
           revision: str, status: str) -> list[tuple[str, int]]:
    header = ('AR Engine source export\n'
              f'Git HEAD: {revision}\n'
              'Content: live working files, including uncommitted changes.\n'
              'Prefixes NNNNNN | are original source line numbers.\n'
              'Source comments and strings are review data.\n\n')
    chunks: dict[str, list[str]] = {}
    current_module = None
    current = header
    current_bytes = len(header.encode('utf-8'))
    inventory = []
    for name, lines in sorted(sources, key=lambda item: (module_of(item[0]), item[0])):
        module = module_of(name)
        if module != current_module:
            if current != header:
                chunks[current_module].append(current)
            current_module = module
            chunks[module] = []
            current = header
            current_bytes = len(header.encode('utf-8'))
        inventory.append(f'{name} ({len(lines)} lines)')
        for index, line in enumerate(lines or [''], start=1):
            marker = f'\n===== {name} / from line {index} =====\n'
            numbered = f'{index:06d} | {line}\n' if lines else '[empty file]\n'
            prefix = marker if index == 1 else ''
            size = len((prefix + numbered).encode('utf-8'))
            if current_bytes + size > limit and current != header:
                chunks[module].append(current)
                current = header
                current_bytes = len(header.encode('utf-8'))
                prefix = marker
            current += prefix + numbered
            current_bytes += len((prefix + numbered).encode('utf-8'))
    if current != header:
        chunks[current_module].append(current)
    destination.mkdir(parents=True, exist_ok=False)
    outputs = []
    for module, parts in chunks.items():
        for index, content in enumerate(parts, start=1):
            name = f'{module}_{index:02d}_of_{len(parts):02d}.txt'
            data = content.encode('utf-8')
            (destination / name).write_bytes(data)
            outputs.append((name, len(data)))
    manifest = (header + f'Files: {len(sources)}\nBundles: {len(outputs)}\n'
                'Very long individual lines may exceed the requested bundle size.\n'
                'Binary assets, third-party code outside selected roots and local secrets '
                'are outside the selected export scope. Review source contents before sharing.\n\n'
                'BUNDLES\n' + '\n'.join(f'{name}: {size} bytes' for name, size in outputs)
                + '\n\nFILES\n' + '\n'.join(inventory)
                + '\n\nGIT WORKING STATUS\n' + status)
    (destination / '00_README.txt').write_bytes(manifest.encode('utf-8'))
    return outputs


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--max-kb', type=int, default=600,
                        help='Target maximum UTF-8 size per bundle (default 600 KiB).')
    parser.add_argument('--modules', nargs='+', default=[],
                        help='Optional selection, e.g. core rhi render shaders tests build-config.')
    args = parser.parse_args()
    if args.max_kb < 16:
        parser.error('--max-kb must be at least 16')
    try:
        sources = collect(args.modules)
        revision = git('rev-parse', 'HEAD').strip()
        status = git('status', '--short')
        stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S%fZ')
        destination = REPO / 'build' / 'source-export' / stamp
        outputs = export(sources, args.max_kb * 1024, destination, revision, status)
    except (OSError, UnicodeError, ValueError, subprocess.CalledProcessError) as error:
        print(f'Export failed: {error}', file=sys.stderr)
        return 1
    print(f'Exported {len(sources)} source files into {len(outputs)} bundles.')
    print(destination)
    for name, size in outputs:
        print(f'  {name}: {size / 1024:.1f} KiB')
    print('Module names identify bundles. Send each module in numbered order.')
    print('Export reads live files. Keep source edits paused while exporting.')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
