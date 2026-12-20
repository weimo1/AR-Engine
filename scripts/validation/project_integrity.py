"""Project-level static integrity checks executed under Project Validation (workflow.py ci).

Checks:
1. workflow/architecture-rules.json schema & acyclic dependency graph.
2. Public header 1-to-1 standalone compile probe coverage (reusing tests/check_public_headers.py).
3. shaders/shaders.json completeness (no duplicate IDs, all sources exist, all product shaders registered).
4. CMake source registration (every engine/*/src/**/*.cpp and editor/**/*.cpp appears in its CMakeLists.txt).
5. CI workflow script references (.github/workflows/engine-ci.yml referenced scripts exist).
"""

from __future__ import annotations

import importlib.util
import json
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))
import check_cpp_quality as quality

SHADER_STAGE_SUFFIXES = {".vert", ".frag", ".comp"}
CI_SCRIPT_REF_RE = re.compile(r"(?:\./)?(scripts/[A-Za-z0-9_./-]+\.(?:py|ps1))")


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"failed to load module {name} from {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check_engine_sources(repo_root: Path) -> list[str]:
    """Check all production sources even when only the architecture rules changed."""
    errors = []
    modules = quality.DEFAULT_RULES["module_allowed_dependencies"]
    for base in ("engine", "editor"):
        for source in sorted((repo_root / base).rglob("*")):
            if source.suffix not in quality.CPP_EXTENSIONS or not source.is_file() or source.is_symlink():
                continue
            relative = source.relative_to(repo_root)
            if base == "engine" and len(relative.parts) >= 3 and relative.parts[1] not in modules:
                errors.append(f"{relative.as_posix()}: missing module in architecture-rules.json")
                continue
            lines = source.read_text(encoding="utf-8-sig").splitlines()
            for line, severity, message in quality.check_source(relative.as_posix(), lines, range(1, len(lines) + 1)):
                if severity == "error":
                    errors.append(f"{relative.as_posix()}:{line}: {message}")
    return errors


def check_public_header_probes(repo_root: Path) -> list[str]:
    probe_script = repo_root / "tests" / "check_public_headers.py"
    if not probe_script.is_file():
        return [f"missing public header probe script: {probe_script}"]
    checker = _load_module("ar_check_public_headers", probe_script)
    return list(checker.verify_probe_coverage(repo_root))


def _expand_shader_manifest(data: dict) -> list[dict]:
    compiler_script = REPO_ROOT / "scripts" / "compile_shader.py"
    compiler = _load_module("ar_compile_shader", compiler_script)
    return list(compiler.expand_manifest_entries(data, require_build_fields=False))


def check_shader_manifest(repo_root: Path) -> list[str]:
    errors: list[str] = []
    shader_root = repo_root / "shaders"
    manifest_path = shader_root / "shaders.json"
    if not manifest_path.is_file():
        return [f"missing shader manifest: {manifest_path}"]
    try:
        data = json.loads(manifest_path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        return [f"invalid shaders.json: {exc}"]

    try:
        entries = _expand_shader_manifest(data)
    except ValueError as exc:
        return [f"invalid shaders.json: {exc}"]

    seen_ids: set[str] = set()
    registered_sources: set[str] = set()
    for entry in entries:
        shader_id = entry.get("id", "")
        source = entry.get("source", "")
        if not shader_id:
            errors.append("shader entry missing non-empty id")
            continue
        if shader_id in seen_ids:
            errors.append(f"duplicate shader id in shaders.json: {shader_id}")
        seen_ids.add(shader_id)
        if not source:
            errors.append(f"shader entry '{shader_id}' missing source path")
            continue
        registered_sources.add(source)
        if not (shader_root / source).is_file():
            errors.append(f"shader entry '{shader_id}' references missing source: shaders/{source}")

    for file_path in sorted(shader_root.rglob("*")):
        rel = file_path.relative_to(shader_root)
        if not file_path.is_file():
            continue
        top = rel.parts[0]
        if top == "tests":
            continue
        is_stage_file = file_path.suffix in SHADER_STAGE_SUFFIXES
        is_product_multi_variant = file_path.suffix == ".glsl" and top not in ("common", "shared")
        if not (is_stage_file or is_product_multi_variant):
            continue
        if rel.as_posix() not in registered_sources:
            errors.append(f"unregistered product shader source: shaders/{rel.as_posix()}")
    return errors


def _listed_sources(path: Path) -> set[str]:
    """Read explicit source tokens in the repository's CMake lists, ignoring comments."""
    text = re.sub(r"#\[(=*)\[.*?\]\1\]", "", path.read_text(encoding="utf-8"), flags=re.S)
    tokens = re.findall(r'#[^\n]*|"([^"]*)"|([^#\s();"]+)', text)
    paths = (quoted or bare for quoted, bare in tokens)
    return {token.removeprefix("${CMAKE_CURRENT_SOURCE_DIR}/").removeprefix("./")
            for token in paths if token.endswith(".cpp")}


def check_cmake_sources(repo_root: Path) -> list[str]:
    errors: list[str] = []
    for mod in quality.DEFAULT_RULES["module_allowed_dependencies"]:
        mod_dir = repo_root / "engine" / mod
        cmake_path = mod_dir / "CMakeLists.txt"
        src_dir = mod_dir / "src"
        if not src_dir.is_dir():
            continue
        if not cmake_path.is_file():
            errors.append(f"missing engine/{mod}/CMakeLists.txt")
            continue
        sources = _listed_sources(cmake_path)
        for cpp in sorted(src_dir.rglob("*.cpp")):
            rel = cpp.relative_to(mod_dir).as_posix()
            if rel not in sources:
                errors.append(f"engine/{mod}/{rel} is not listed in engine/{mod}/CMakeLists.txt")

    editor_dir = repo_root / "editor"
    editor_cmake = editor_dir / "CMakeLists.txt"
    if editor_dir.is_dir() and not editor_cmake.is_file():
        errors.append("missing editor/CMakeLists.txt")
    if editor_cmake.is_file():
        sources = _listed_sources(editor_cmake)
        for cpp in sorted(editor_dir.rglob("*.cpp")):
            rel = cpp.relative_to(editor_dir).as_posix()
            if rel not in sources:
                errors.append(f"editor/{rel} is not listed in editor/CMakeLists.txt")
    return errors


def check_ci_workflow(repo_root: Path) -> list[str]:
    errors: list[str] = []
    workflow_path = repo_root / ".github" / "workflows" / "engine-ci.yml"
    if not workflow_path.is_file():
        return [f"missing primary CI workflow: {workflow_path}"]
    text = workflow_path.read_text(encoding="utf-8")
    jobs = set(re.findall(r"^  ([a-z][a-z0-9-]*:)\s*$", text, re.M))
    for required_token in ("code-quality:", "project-validation:", "windows-build-and-tests:", "ci-summary:"):
        if required_token not in jobs:
            errors.append(f"engine-ci.yml missing required job '{required_token.rstrip(':')}'")
    for ref in sorted(set(CI_SCRIPT_REF_RE.findall(text))):
        if not (repo_root / ref).is_file():
            errors.append(f"engine-ci.yml references missing script: {ref}")
    return errors


def run_all(repo_root: Path = REPO_ROOT) -> list[str]:
    errors: list[str] = []
    errors.extend(check_engine_sources(repo_root))
    errors.extend(check_public_header_probes(repo_root))
    errors.extend(check_shader_manifest(repo_root))
    errors.extend(check_cmake_sources(repo_root))
    errors.extend(check_ci_workflow(repo_root))
    return errors


def main() -> int:
    errors = run_all(REPO_ROOT)
    if errors:
        for err in errors:
            print(f"project-integrity: error: {err}", file=sys.stderr)
        return 1
    print("project-integrity: ok (architecture rules, public headers, shaders, CMake sources, CI workflow)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
