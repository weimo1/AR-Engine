"""Check changed first-party C++ lines against the repository's mechanical rules."""

import argparse
import json
import posixpath
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys


REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_RULES_PATH = REPO_ROOT / "workflow" / "architecture-rules.json"
SOURCE_ROOTS = {"engine", "editor", "tests", "tools"}
CPP_EXTENSIONS = {".h", ".hpp", ".cpp", ".cc", ".cxx"}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
HUNK = re.compile(r"^@@ .* \+(\d+)(?:,(\d+))? @@")
GPU_WAIT = re.compile(r"\bvk(?:Device|Queue)WaitIdle\s*\(")
VULKAN_HEADERS = re.compile(r"^(?:vulkan/|volk\.h$|vk_mem_alloc\.h$)")


def load_rules(path: Path = DEFAULT_RULES_PATH) -> dict:
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("schema_version") != 1:
        raise ValueError("unsupported architecture rules schema")
    graph = data.get("module_allowed_dependencies")
    if not isinstance(graph, dict) or not graph:
        raise ValueError("architecture rules need an engine dependency graph")
    lists = {**graph, **{key: data.get(key) for key in (
        "public_header_forbidden_third_party", "retired_aggregate_headers", "vulkan_forbidden_modules")}}
    passes = data.get("pass_autonomy")
    if not isinstance(passes, dict) or not isinstance(data.get("editor_forbidden_includes"), dict):
        raise ValueError("missing pass or editor architecture rules")
    for key in ("effect_pass_directories", "forbidden_includes"):
        lists[key] = passes.get(key)
    for key, values in lists.items():
        if not isinstance(values, list) or not all(isinstance(v, str) and v for v in values):
            raise ValueError(f"{key} must be a list of nonempty strings")
    if set(data["vulkan_forbidden_modules"]) - set(graph):
        raise ValueError("unknown module in vulkan_forbidden_modules")
    validate_rules_acyclic(graph)
    return data


def validate_rules_acyclic(graph: dict[str, list[str]]) -> None:
    visiting: set[str] = set()
    visited: set[str] = set()

    def dfs(node: str) -> None:
        if node in visiting:
            raise ValueError(f"cyclic module dependency rule involving '{node}'")
        if node in visited:
            return
        visiting.add(node)
        for dep in graph.get(node, []):
            if dep not in graph:
                raise ValueError(f"module '{node}' references unknown dependency '{dep}'")
            dfs(dep)
        visiting.remove(node)
        visited.add(node)

    for module in graph:
        dfs(module)


DEFAULT_RULES = load_rules()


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


def check_source(name, lines, changed, rules=None):
    rules = DEFAULT_RULES if rules is None else rules
    allowed_deps = rules["module_allowed_dependencies"]
    all_modules = set(allowed_deps)
    vulkan_forbidden = set(rules["vulkan_forbidden_modules"])
    pub_3p_forbidden = tuple(rules["public_header_forbidden_third_party"])
    editor_forbidden = rules["editor_forbidden_includes"]
    pass_cfg = rules["pass_autonomy"]
    effect_pass_dirs = tuple(pass_cfg["effect_pass_directories"])
    pass_forbidden = set(pass_cfg["forbidden_includes"])
    retired_headers = set(rules["retired_aggregate_headers"])

    path = PurePosixPath(name)
    posix_name = path.as_posix()
    parts = path.parts
    module = parts[1] if len(parts) >= 3 and parts[0] == "engine" else None
    is_public_header = (
        module is not None and len(parts) >= 4 and parts[2] == "include" and path.suffix in {".h", ".hpp"}
    )
    is_effect_pass = any(posix_name.startswith(prefix) for prefix in effect_pass_dirs)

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
            if is_public_header and any(
                len(PurePosixPath(c).parts) >= 4
                and PurePosixPath(c).parts[0] == "engine"
                and PurePosixPath(c).parts[2] == "src"
                for c in candidates
            ):
                yield number, "error", "public header must not include private src header"
            if is_public_header and any(
                c.startswith(fp) if fp.endswith("/") else (c == fp or PurePosixPath(c).name == fp)
                for c in expanded
                for fp in pub_3p_forbidden
            ):
                yield number, "error", "public header must not leak third-party implementation headers"
            if module in vulkan_forbidden and any(
                VULKAN_HEADERS.match(c) or PurePosixPath(c).name in {"volk.h", "vk_mem_alloc.h"}
                or "vulkan" in PurePosixPath(c).parts[:-1]
                for c in expanded
            ):
                yield number, "error", f"{module} must not include Vulkan headers"
            if module in allowed_deps:
                disallowed = tuple(f"{m}/" for m in sorted(all_modules - {module} - set(allowed_deps[module])))
                if disallowed and any(c.startswith(disallowed) for c in expanded):
                    yield number, "error", f"{module} must not depend on disallowed engine module"
            if parts and parts[0] == "editor":
                for c in expanded:
                    if c in editor_forbidden:
                        yield number, "error", editor_forbidden[c]
                        break
            if is_effect_pass and any(c in pass_forbidden for c in expanded):
                yield number, "error", "effect pass must not directly include low-level RHI device/queue/swapchain headers"
            if any(c in retired_headers for c in expanded):
                yield number, "error", "retired aggregate header must not be reintroduced"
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
