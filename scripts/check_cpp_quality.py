"""Check changed first-party C++ lines against the repository's mechanical rules."""

import argparse
import posixpath
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys


SOURCE_ROOTS = {"engine", "editor", "tests", "tools"}
CPP_EXTENSIONS = {".h", ".hpp", ".cpp", ".cc", ".cxx"}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
HUNK = re.compile(r"^@@ .* \+(\d+)(?:,(\d+))? @@")
GPU_WAIT = re.compile(r"\bvk(?:Device|Queue)WaitIdle\s*\(")
VULKAN_HEADERS = re.compile(r"^(?:vulkan/|volk\.h$|vk_mem_alloc\.h$)")
FORBIDDEN_LAYER_INCLUDES = {
    "core": (
        ("platform/", "assets/", "scene/", "rhi/", "render/", "runtime/"),
        "core must not depend on higher engine modules",
    ),
    "platform": (
        ("rhi/", "render/", "runtime/"),
        "platform must not depend on rhi, render, or runtime",
    ),
    "assets": (
        ("rhi/", "render/", "runtime/"),
        "assets must not depend on rhi, render, or runtime",
    ),
    "scene": (
        ("rhi/", "render/", "runtime/"),
        "scene must not depend on rhi, render, or runtime",
    ),
    "rhi": (
        ("render/", "runtime/"),
        "rhi must not reverse-depend on render or runtime",
    ),
    "render": (
        ("runtime/",),
        "render must not reverse-depend on runtime",
    ),
}
FORBIDDEN_EDITOR_INCLUDES = {
    "rhi/Device.h": "editor must not directly include rhi/Device.h",
    "render/graph/RenderGraph.h": "editor must not directly include render/graph/RenderGraph.h",
}


CPP_TOKEN = re.compile(
    r'(?P<raw>R"(?P<delimiter>[^\s()\\]{0,16})\(.*?\)(?P=delimiter)")'
    r'|(?P<quoted>"(?:\\.|[^"\\\n])*"|\x27(?:\\.|[^\x27\\\n])*\x27)'
    r'|//(?:\\\n|[^\n])*|/\*.*?(?:\*/|\Z)',
    re.DOTALL,
)


def mask_non_code(source, *, keep_quotes=False):
    def mask(match):
        if keep_quotes and match.group("quoted"):
            return match[0]
        return re.sub(r"[^\n]", " ", match[0])

    return CPP_TOKEN.sub(mask, source)


def git(*args, cwd=None):
    return subprocess.check_output(["git", *args], cwd=cwd).decode("utf-8")


def _normalized_include_targets(source_path: PurePosixPath, raw_target: str):
    target = raw_target.replace("\\", "/")
    candidates = [
        posixpath.normpath(target),
        posixpath.normpath(posixpath.join(str(source_path.parent), target)),
    ]
    expanded = []
    for candidate in candidates:
        if candidate not in expanded:
            expanded.append(candidate)
        layout = PurePosixPath(candidate).parts
        # Map relative paths like engine/<mod>/include/<mod>/Foo.h -> <mod>/Foo.h
        if len(layout) >= 4 and layout[0] == "engine" and layout[2] == "include":
            logical = "/".join(layout[3:])
            if logical and logical not in expanded:
                expanded.append(logical)
        # Also map engine/<mod>/src/... -> <mod>/... for layer direction checks
        if len(layout) >= 3 and layout[0] == "engine":
            mod_prefix = f"{layout[1]}/"
            if mod_prefix not in expanded:
                expanded.append(mod_prefix)
    return candidates, expanded


def check_source(name, lines, changed):
    path = PurePosixPath(name)
    parts = path.parts
    module = parts[1] if len(parts) >= 3 and parts[0] == "engine" else None
    source = "\n".join(lines)
    directives = mask_non_code(source, keep_quotes=True).split("\n")
    code_lines = mask_non_code(source).split("\n")
    for number in sorted(changed):
        if not 1 <= number <= len(code_lines):
            continue
        include = INCLUDE.match(directives[number - 1])
        if include:
            candidates, expanded = _normalized_include_targets(path, include[1])
            for candidate in candidates:
                layout = PurePosixPath(candidate).parts
                if (len(layout) >= 4 and layout[0] == "engine"
                        and layout[1] != module and layout[2] == "src"):
                    yield number, "error", "include the other module's public header"
                    break
            if module in {"core", "render"} and any(
                VULKAN_HEADERS.match(c) or PurePosixPath(c).name in {"volk.h", "vk_mem_alloc.h"}
                or "vulkan" in PurePosixPath(c).parts[:-1]
                for c in expanded
            ):
                yield number, "error", f"{module} must not include Vulkan headers"
            if module in FORBIDDEN_LAYER_INCLUDES:
                prefixes, message = FORBIDDEN_LAYER_INCLUDES[module]
                if any(c.startswith(prefixes) for c in expanded):
                    yield number, "error", message
            if parts and parts[0] == "editor":
                for c in expanded:
                    if c in FORBIDDEN_EDITOR_INCLUDES:
                        yield number, "error", FORBIDDEN_EDITOR_INCLUDES[c]
                        break
        code = code_lines[number - 1]
        if path.suffix in {".h", ".hpp"} and re.match(r"^\s*using\s+namespace\b", code):
            yield number, "error", "avoid using namespace in a header"
        if module and GPU_WAIT.search(code):
            yield number, "notice", "review this GPU-wide or queue-wide wait for frame-loop stalls"


def parse_diff_changed_lines(patch: str):
    changed = set()
    ranges = []
    for line in patch.splitlines():
        match = HUNK.match(line)
        if match:
            start, count = int(match[1]), int(match[2] or 1)
            if count:
                changed.update(range(start, start + count))
                ranges.append(f"--lines={start}:{start + count - 1}")
    return changed, ranges


def collect_targets(base: str | None, worktree: bool, cwd: Path | None = None):
    """Collect (relative_path, changed_lines_or_None, clang_format_ranges) tuples."""
    root = cwd if cwd is not None else Path(".")
    targets = []
    seen = set()
    if worktree:
        diff_base = base if base else "HEAD"
        tracked = git("diff", "--name-only", "--diff-filter=ACMRT", "-z", diff_base, "--", cwd=cwd)
        for name in filter(None, tracked.split("\0")):
            path = PurePosixPath(name)
            if path.parts[0] not in SOURCE_ROOTS or path.suffix not in CPP_EXTENSIONS:
                continue
            full = root / name
            if not full.is_file() or full.is_symlink():
                continue
            patch = git("diff", "--unified=0", "--no-ext-diff", diff_base, "--", name, cwd=cwd)
            changed, ranges = parse_diff_changed_lines(patch)
            if changed:
                targets.append((name, changed, ranges))
                seen.add(name)
        untracked = git(
            "ls-files", "--others", "--exclude-standard", "-z", "--", *sorted(SOURCE_ROOTS), cwd=cwd
        )
        for name in filter(None, untracked.split("\0")):
            if name in seen:
                continue
            path = PurePosixPath(name)
            if path.parts[0] not in SOURCE_ROOTS or path.suffix not in CPP_EXTENSIONS:
                continue
            full = root / name
            if not full.is_file() or full.is_symlink():
                continue
            line_count = len(full.read_text(encoding="utf-8-sig").splitlines())
            if line_count > 0:
                targets.append((name, set(range(1, line_count + 1)), [f"--lines=1:{line_count}"]))
        return targets

    assert base is not None
    if base == "0" * 40:
        base = subprocess.check_output(
            ["git", "hash-object", "-w", "-t", "tree", "--stdin"], input=b"", cwd=cwd
        ).decode().strip()
    files = git("diff", "--name-only", "--diff-filter=ACMRT", "-z", base, "HEAD", "--", cwd=cwd)
    for name in filter(None, files.split("\0")):
        path = PurePosixPath(name)
        if path.parts[0] not in SOURCE_ROOTS or path.suffix not in CPP_EXTENSIONS:
            continue
        full = root / name
        if not full.is_file() or full.is_symlink():
            continue
        patch = git("diff", "--unified=0", "--no-ext-diff", base, "HEAD", "--", name, cwd=cwd)
        changed, ranges = parse_diff_changed_lines(patch)
        if changed:
            targets.append((name, changed, ranges))
    return targets


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", nargs="?", help="Git base commit. Use HEAD^ for the last commit.")
    parser.add_argument(
        "--worktree",
        action="store_true",
        help="Check tracked working-tree modifications and untracked first-party C++ sources.",
    )
    parser.add_argument(
        "--no-format",
        action="store_true",
        help="Skip clang-format checks and run only source/layering rules.",
    )
    args = parser.parse_args(argv)
    if not args.worktree and not args.base:
        parser.error("either a git base commit or --worktree is required")
    targets = collect_targets(args.base, args.worktree)
    failures = 0
    checked = 0
    for name, changed, ranges in targets:
        checked += 1
        if not args.no_format:
            result = subprocess.run(
                ["clang-format", "--style=file", "--dry-run", "--Werror", *ranges, name],
                check=False,
            )
            failures += result.returncode != 0
        for number, severity, message in check_source(
                name, Path(name).read_text(encoding="utf-8-sig").splitlines(), changed):
            print(f"{name}:{number}: {severity}: {message}")
            failures += severity == "error"
    print(f"C++ quality checked {checked} file(s), {failures} failing check(s)")
    return int(failures != 0)


if __name__ == "__main__":
    sys.exit(main())
