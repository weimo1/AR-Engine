"""Declarative GLSL -> SPIR-V shader builder with transitive include tracking and dual identities.

Distinguishes:
  - logical_variant_id: canonical hash of (id, source, stage, entry, target_env, defines, extra_flags)
  - artifact_identity:  canonical hash of (input_fingerprint, spirv_sha256)

Publishes atomically per configuration only after every dirty variant passes both glslc and
spirv-val; any compile or validation failure preserves previously published artifacts and manifest.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import suppress
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import subprocess
import sys

VALID_STAGES = {
    "vertex": "vertex",
    "fragment": "frag",
    "compute": "comp",
}
VALID_TARGET_ENVS = {"vulkan1.3", "vulkan1.4"}
MACRO_NAME_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
MACRO_VALUE_RE = re.compile(r"^[A-Za-z0-9_.-]+$")
SAFE_ID_RE = re.compile(r"^[A-Za-z0-9_.-]+$")
INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*include[ \t]+"([^"\n]+)"', re.M)
BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.S)
LINE_COMMENT_RE = re.compile(r"//[^\n]*")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def canonical_hash(value: object) -> str:
    payload = json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode(
        "utf-8"
    )
    return sha256_bytes(payload)


def within(root: Path, candidate: Path) -> Path:
    resolved = candidate.resolve()
    if not resolved.is_relative_to(root.resolve()):
        raise ValueError(f"path escapes shader root: {candidate}")
    return resolved


def validate_rel_posix(name: str) -> str:
    if (
        not isinstance(name, str)
        or not name
        or "\\" in name
        or ":" in name
        or PurePosixPath(name).is_absolute()
        or any(part in ("", ".", "..") for part in name.split("/"))
    ):
        raise ValueError(f"invalid relative POSIX path: {name!r}")
    return name


def strip_comments_keep_lines(text: str) -> str:
    def _replace_block(match: re.Match[str]) -> str:
        return "\n" * match.group(0).count("\n")

    without_blocks = BLOCK_COMMENT_RE.sub(_replace_block, text)
    return LINE_COMMENT_RE.sub("", without_blocks)


def resolve_include(shader_root: Path, current_file: Path, target: str) -> Path:
    rel = validate_rel_posix(target)
    candidates = [
        current_file.parent / rel,
        shader_root / rel,
        shader_root / "common" / rel,
        shader_root / "shared" / rel,
    ]
    for candidate in candidates:
        resolved = within(shader_root, candidate)
        if resolved.is_file():
            return resolved
    raise ValueError(f"missing #include {target!r} referenced from {current_file}")


def strip_cplusplus_blocks(text: str) -> str:
    """Drop #ifdef __cplusplus / #if defined(__cplusplus) branches so GLSL include tracking
    ignores C++-only headers (e.g. core/Math.h in dual-compiled shaders/shared/*.h)."""
    out_lines: list[str] = []
    # Stack entries: ("cpp_skip" | "cpp_else" | "other")
    stack: list[str] = []
    for line in text.splitlines():
        stripped = line.strip()
        if re.match(r"^#\s*(?:ifdef\s+__cplusplus\b|if\s+defined\s*\(\s*__cplusplus\s*\))", stripped):
            stack.append("cpp_skip")
            out_lines.append("")
            continue
        if re.match(r"^#\s*if(?:def|ndef)?\b", stripped):
            stack.append("other")
            out_lines.append("" if "cpp_skip" in stack else line)
            continue
        if re.match(r"^#\s*else\b", stripped):
            if stack and stack[-1] == "cpp_skip":
                stack[-1] = "cpp_else"
            out_lines.append("" if "cpp_skip" in stack else line)
            continue
        if re.match(r"^#\s*endif\b", stripped):
            if stack:
                stack.pop()
            out_lines.append("" if "cpp_skip" in stack else line)
            continue
        out_lines.append("" if "cpp_skip" in stack else line)
    return "\n".join(out_lines)


class ShaderSources:
    """Read and parse each file once per manifest, including shared variant inputs."""

    def __init__(self, root: Path):
        self.root = root.resolve()
        self.files: dict[Path, tuple[str, list[Path]]] = {}

    def read(self, path: Path) -> tuple[str, list[Path]]:
        if path not in self.files:
            data = path.read_bytes()
            text = strip_cplusplus_blocks(strip_comments_keep_lines(data.decode("utf-8-sig")))
            includes = [resolve_include(self.root, path, m.group(1)) for m in INCLUDE_RE.finditer(text)]
            self.files[path] = (sha256_bytes(data), includes)
        return self.files[path]

    def dependencies(self, source: Path) -> list[dict[str, str]]:
        collected: dict[str, str] = {}
        stack: list[Path] = []

        def visit(path: Path) -> None:
            if path in stack:
                cycle = " -> ".join(p.relative_to(self.root).as_posix() for p in [*stack, path])
                raise ValueError(f"cyclic #include detected: {cycle}")
            key = path.relative_to(self.root).as_posix()
            if key in collected:
                return
            digest, children = self.read(path)
            stack.append(path)
            for child in children:
                visit(child)
            stack.pop()
            if path != source:
                collected[key] = digest

        visit(source)
        return [{"path": key, "sha256": collected[key]} for key in sorted(collected)]


def parse_binding_limits(header_path: Path) -> dict[str, str]:
    text = header_path.read_text(encoding="utf-8")
    img = re.search(r"kSetImageCount\s*=\s*([0-9]+)", text)
    smp = re.search(r"kSetSamplerCount\s*=\s*([0-9]+)", text)
    if not img or not smp:
        raise ValueError(f"missing kSetImageCount/kSetSamplerCount in {header_path}")
    return {
        "AR_SET_IMAGE_COUNT": img.group(1),
        "AR_SET_SAMPLER_COUNT": smp.group(1),
    }


def query_tool_version(tool: str) -> str:
    try:
        res = subprocess.run(
            [tool, "--version"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=15,
        )
    except OSError as exc:
        raise ValueError(f"cannot execute tool {tool}: {exc}") from exc
    output = (res.stdout or res.stderr or "").strip()
    first_line = output.splitlines()[0].strip() if output else ""
    if res.returncode != 0:
        return first_line or f"unknown (exit {res.returncode})"
    return first_line or "unknown"


def normalize_defines(raw_defines: object, global_defines: dict[str, str]) -> dict[str, str]:
    if not isinstance(raw_defines, dict):
        raise ValueError("shader defines must be a JSON object")
    merged: dict[str, str] = {}
    for key, val in global_defines.items():
        merged[key] = val
    for key, raw_val in raw_defines.items():
        if not isinstance(key, str) or not MACRO_NAME_RE.fullmatch(key):
            raise ValueError(f"illegal macro name: {key!r}")
        if isinstance(raw_val, bool):
            str_val = "1" if raw_val else "0"
        elif isinstance(raw_val, int):
            str_val = str(raw_val)
        elif isinstance(raw_val, str) and MACRO_VALUE_RE.fullmatch(raw_val):
            str_val = raw_val
        else:
            raise ValueError(f"illegal macro value for {key}: {raw_val!r}")
        if key in merged and merged[key] != str_val:
            raise ValueError(f"conflicting macro definition for {key}: {merged[key]} vs {str_val}")
        merged[key] = str_val
    return {key: merged[key] for key in sorted(merged)}


def validate_extra_flags(raw_flags: object) -> list[str]:
    if not isinstance(raw_flags, list):
        raise ValueError("extra_flags must be a JSON array")
    flags: list[str] = []
    for flag in raw_flags:
        if not isinstance(flag, str) or not flag.startswith("--target-spv="):
            raise ValueError(f"unsupported extra_flag: {flag!r}")
        flags.append(flag)
    return flags


def merge_raw_defines(group_defines: object, variant_defines: object, context: str) -> dict:
    if not isinstance(group_defines, dict):
        raise ValueError(f"{context}: group defines must be a JSON object")
    if not isinstance(variant_defines, dict):
        raise ValueError(f"{context}: variant defines must be a JSON object")
    merged = dict(group_defines)
    for key, val in variant_defines.items():
        if key in merged:
            raise ValueError(f"{context}: conflicting macro '{key}' in group and variant defines")
        merged[key] = val
    return merged


def expand_manifest_entries(data: object, *, require_build_fields: bool = True) -> list[dict]:
    """Expand standalone 'shaders' and declarative 'variant_groups' into normalized entries."""
    if not isinstance(data, dict):
        raise ValueError("invalid shader manifest schema (expected JSON object)")
    if require_build_fields and data.get("schema_version") != 1:
        raise ValueError("invalid shader manifest schema (expected schema_version == 1)")

    raw_shaders = data.get("shaders", [])
    raw_groups = data.get("variant_groups", [])
    if not isinstance(raw_shaders, list):
        raise ValueError("shader manifest 'shaders' must be a JSON array")
    if not isinstance(raw_groups, list):
        raise ValueError("shader manifest 'variant_groups' must be a JSON array")

    expanded: list[dict] = []
    seen_ids: set[str] = set()

    def add_entry(raw: dict, context: str) -> None:
        shader_id = raw.get("id")
        if not isinstance(shader_id, str) or not SAFE_ID_RE.fullmatch(shader_id) or ".." in shader_id:
            raise ValueError(f"{context}: invalid shader id: {shader_id!r}")
        if shader_id in seen_ids:
            raise ValueError(f"duplicate shader id: {shader_id}")
        seen_ids.add(shader_id)

        source_rel = validate_rel_posix(raw.get("source"))
        stage = raw.get("stage")
        entry = raw.get("entry", "main")
        target_env = raw.get("target_env")
        product = raw.get("product")
        if require_build_fields:
            if stage not in VALID_STAGES:
                raise ValueError(f"invalid stage for {shader_id}: {stage!r}")
            if entry != "main":
                raise ValueError(f"unsupported entry point for {shader_id}: {entry!r}")
            if target_env not in VALID_TARGET_ENVS:
                raise ValueError(f"invalid target_env for {shader_id}: {target_env!r}")
            if not isinstance(product, bool):
                raise ValueError(f"shader {shader_id} requires boolean 'product'")

        expanded.append(
            {
                "id": shader_id,
                "source": source_rel,
                "stage": stage,
                "entry": entry,
                "target_env": target_env,
                "defines": raw.get("defines", {}),
                "extra_flags": raw.get("extra_flags", []),
                "product": product,
            }
        )

    for idx, raw in enumerate(raw_shaders):
        if not isinstance(raw, dict):
            raise ValueError(f"shaders[{idx}] must be a JSON object")
        add_entry(raw, f"shaders[{idx}]")

    for g_idx, group in enumerate(raw_groups):
        if not isinstance(group, dict):
            raise ValueError(f"variant_groups[{g_idx}] must be a JSON object")
        g_name = group.get("name") or f"variant_groups[{g_idx}]"
        variants = group.get("variants")
        if not isinstance(variants, list) or not variants:
            raise ValueError(f"variant group '{g_name}' must declare a non-empty 'variants' array")
        group_source = group.get("source")
        group_stage = group.get("stage")
        group_entry = group.get("entry", "main")
        group_target_env = group.get("target_env")
        group_product = group.get("product")
        group_defines = group.get("defines", {})
        group_flags = validate_extra_flags(group.get("extra_flags", []))

        for v_idx, variant in enumerate(variants):
            if not isinstance(variant, dict):
                raise ValueError(f"variant group '{g_name}' variants[{v_idx}] must be a JSON object")
            v_ctx = f"variant group '{g_name}' variants[{v_idx}]"
            merged_defines = merge_raw_defines(group_defines, variant.get("defines", {}), v_ctx)
            variant_flags = validate_extra_flags(variant.get("extra_flags", []))
            merged_flags = list(dict.fromkeys([*group_flags, *variant_flags]))
            merged_entry = {
                "id": variant.get("id"),
                "source": variant.get("source", group_source),
                "stage": variant.get("stage", group_stage),
                "entry": variant.get("entry", group_entry),
                "target_env": variant.get("target_env", group_target_env),
                "defines": merged_defines,
                "extra_flags": merged_flags,
                "product": variant.get("product", group_product),
            }
            add_entry(merged_entry, v_ctx)

    if not expanded:
        raise ValueError("shader manifest defines zero shaders")
    return expanded


def load_manifest(manifest_path: Path, shader_root: Path, global_defines: dict[str, str]) -> list[dict]:
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    entries = expand_manifest_entries(data)
    specs: list[dict] = []
    sources = ShaderSources(shader_root)
    for raw in entries:
        shader_id = raw["id"]
        source_rel = raw["source"]
        source_path = within(shader_root, shader_root / source_rel)
        if not source_path.is_file():
            raise ValueError(f"missing shader source for {shader_id}: {source_path}")

        stage = raw["stage"]
        entry = raw["entry"]
        target_env = raw["target_env"]
        product = raw["product"]
        defines = normalize_defines(raw["defines"], global_defines)
        extra_flags = validate_extra_flags(raw["extra_flags"])
        includes = sources.dependencies(source_path)
        source_sha256, _ = sources.read(source_path)

        logical_variant_id = canonical_hash(
            {
                "id": shader_id,
                "source": source_rel,
                "stage": stage,
                "entry": entry,
                "target_env": target_env,
                "defines": defines,
                "extra_flags": extra_flags,
            }
        )
        specs.append(
            {
                "id": shader_id,
                "source": source_rel,
                "source_path": source_path,
                "source_sha256": source_sha256,
                "stage": stage,
                "entry": entry,
                "target_env": target_env,
                "defines": defines,
                "extra_flags": extra_flags,
                "product": product,
                "includes": includes,
                "logical_variant_id": logical_variant_id,
            }
        )
    return specs


def compile_one(
    spec: dict,
    *,
    shader_root: Path,
    output_dir: Path,
    profile_flags: list[str],
    glslc: str,
    spirv_val: str,
    reflector: str | None,
    temp_suffix: str,
) -> tuple[Path, str, Path | None, dict | None]:
    tmp_path = output_dir / f"{spec['id']}.{temp_suffix}.tmp.spv"
    tmp_meta = output_dir / f"{spec['id']}.{temp_suffix}.tmp.armeta"
    cmd = [
        glslc,
        f"-fshader-stage={VALID_STAGES[spec['stage']]}",
        f"--target-env={spec['target_env']}",
        *profile_flags,
        *spec["extra_flags"],
        "-I",
        str(shader_root),
        "-I",
        str(shader_root / "common"),
        "-I",
        str(shader_root / "shared"),
        *[f"-D{k}={v}" for k, v in spec["defines"].items()],
        str(spec["source_path"]),
        "-o",
        str(tmp_path),
    ]
    comp = subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
    )
    if comp.returncode != 0:
        with suppress(OSError):
            tmp_path.unlink(missing_ok=True)
        raise RuntimeError(
            f"glslc failed for {spec['id']} ({spec['source']}):\n{comp.stdout}{comp.stderr}".strip()
        )
    val = subprocess.run(
        [spirv_val, "--target-env", spec["target_env"], str(tmp_path)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
    )
    if val.returncode != 0:
        with suppress(OSError):
            tmp_path.unlink(missing_ok=True)
        raise RuntimeError(
            f"spirv-val failed for {spec['id']} ({spec['target_env']}):\n{val.stdout}{val.stderr}".strip()
        )

    meta_info: dict | None = None
    out_meta_tmp: Path | None = None
    if reflector:
        dto_spv_tmp: Path | None = None
        try:
            reflect_cmd = [
                reflector,
                "--spv",
                str(tmp_path),
                "--out-meta",
                str(tmp_meta),
                "--id",
                spec["id"],
            ]
            # In optimized (-O) builds, spirv-opt strips OpName instructions; compile a temporary
            # debug-symbol SPIR-V companion strictly for build-time DTO offset/stride reflection,
            # leaving the shipped -O SPIR-V binary untouched and fully stripped.
            if "-g" not in profile_flags:
                dto_spv_tmp = output_dir / f"{spec['id']}.{temp_suffix}.dto.tmp.spv"
                dto_cmd = [
                    glslc,
                    f"-fshader-stage={VALID_STAGES[spec['stage']]}",
                    f"--target-env={spec['target_env']}",
                    "-g",
                    *spec["extra_flags"],
                    "-I",
                    str(shader_root),
                    "-I",
                    str(shader_root / "common"),
                    "-I",
                    str(shader_root / "shared"),
                    *[f"-D{k}={v}" for k, v in spec["defines"].items()],
                    str(spec["source_path"]),
                    "-o",
                    str(dto_spv_tmp),
                ]
                dto_comp = subprocess.run(
                    dto_cmd,
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=60,
                )
                if dto_comp.returncode != 0:
                    with suppress(OSError):
                        tmp_path.unlink(missing_ok=True)
                    raise RuntimeError(
                        f"glslc(-g dto companion) failed for {spec['id']}:\n"
                        f"{dto_comp.stdout}{dto_comp.stderr}".strip()
                    )
                reflect_cmd.extend(["--dto-spv", str(dto_spv_tmp)])

            ref = subprocess.run(
                reflect_cmd,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=60,
            )
            if ref.returncode != 0:
                with suppress(OSError):
                    tmp_path.unlink(missing_ok=True)
                    tmp_meta.unlink(missing_ok=True)
                raise RuntimeError(
                    f"ar_shader_reflect failed for {spec['id']}:\n{ref.stdout}{ref.stderr}".strip()
                )
            meta_doc = json.loads(tmp_meta.read_text(encoding="utf-8"))
            meta_info = {
                "meta_sha256": sha256_file(tmp_meta),
                "content_hash64": meta_doc.get("content_hash64", ""),
                "interface_hash64": meta_doc.get("interface_hash64", ""),
                "push_constant_bytes": meta_doc.get("push_constant_bytes", 0),
            }
            out_meta_tmp = tmp_meta
        finally:
            if dto_spv_tmp is not None:
                with suppress(OSError):
                    dto_spv_tmp.unlink(missing_ok=True)

    return tmp_path, sha256_file(tmp_path), out_meta_tmp, meta_info


def atomic_write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    try:
        tmp.write_bytes(data)
        os.replace(tmp, path)
    finally:
        with suppress(OSError):
            tmp.unlink(missing_ok=True)


def sync_file_if_changed(src: Path, dst: Path) -> None:
    src_bytes = src.read_bytes()
    if dst.is_file() and dst.read_bytes() == src_bytes:
        return
    atomic_write_bytes(dst, src_bytes)


def build_shaders(args: argparse.Namespace) -> int:
    shader_root = args.shader_root.resolve()
    output_dir = args.output_dir.resolve()
    output_dir.mkdir(parents=True, exist_ok=True)

    global_defines = (
        parse_binding_limits(args.binding_limits.resolve()) if args.binding_limits else {}
    )
    specs = load_manifest(args.manifest.resolve(), shader_root, global_defines)

    profile = "debug" if args.config.lower() == "debug" else "optimized"
    profile_flags = ["-g"] if profile == "debug" else ["-O"]
    glslc_version = query_tool_version(args.glslc)
    spirv_val_version = query_tool_version(args.spirv_val)
    reflector_version = query_tool_version(args.reflector) if args.reflector else ""

    manifest_out_path = output_dir / "shader-manifest.json"
    prev_entries: dict[str, dict] = {}
    if manifest_out_path.is_file():
        with suppress(OSError, json.JSONDecodeError, TypeError):
            prev_data = json.loads(manifest_out_path.read_text(encoding="utf-8"))
            if (
                prev_data.get("schema_version") == 1
                and prev_data.get("configuration") == args.config
                and prev_data.get("profile") == profile
            ):
                for item in prev_data.get("shaders", []):
                    if isinstance(item, dict) and isinstance(item.get("id"), str):
                        prev_entries[item["id"]] = item

    dirty_indices: list[int] = []
    fingerprints: list[str] = []
    reused_hashes: dict[int, tuple[str, dict | None]] = {}
    for idx, spec in enumerate(specs):
        fp = canonical_hash(
            {
                "logical_variant_id": spec["logical_variant_id"],
                "configuration": args.config,
                "profile": profile,
                "profile_flags": profile_flags,
                "glslc_version": glslc_version,
                "spirv_val_version": spirv_val_version,
                "reflector_version": reflector_version,
                "source_sha256": spec["source_sha256"],
                "includes": spec["includes"],
            }
        )
        fingerprints.append(fp)
        spv_path = output_dir / f"{spec['id']}.spv"
        meta_path = output_dir / f"{spec['id']}.armeta"
        prev = prev_entries.get(spec["id"])
        meta_ok = True
        if args.reflector:
            meta_ok = (
                prev is not None
                and meta_path.is_file()
                and sha256_file(meta_path) == prev.get("meta_sha256")
            )
        if (
            prev is not None
            and prev.get("input_fingerprint") == fp
            and spv_path.is_file()
            and sha256_file(spv_path) == prev.get("spirv_sha256")
            and meta_ok
        ):
            reused_meta = (
                {
                    "meta_sha256": prev.get("meta_sha256", ""),
                    "content_hash64": prev.get("content_hash64", ""),
                    "interface_hash64": prev.get("interface_hash64", ""),
                    "push_constant_bytes": prev.get("push_constant_bytes", 0),
                }
                if args.reflector
                else None
            )
            reused_hashes[idx] = (prev["spirv_sha256"], reused_meta)
        else:
            dirty_indices.append(idx)

    # Transactional compile + validate + reflect: stage all temp outputs first; only publish if ALL pass.
    staged_tmps: dict[int, tuple[Path, str, Path | None, dict | None]] = {}
    errors: list[str] = []
    pid = os.getpid()
    if dirty_indices:
        workers = max(1, min(args.jobs, len(dirty_indices)))
        with ThreadPoolExecutor(max_workers=workers) as pool:
            futures = {
                pool.submit(
                    compile_one,
                    specs[idx],
                    shader_root=shader_root,
                    output_dir=output_dir,
                    profile_flags=profile_flags,
                    glslc=args.glslc,
                    spirv_val=args.spirv_val,
                    reflector=args.reflector,
                    temp_suffix=f"{pid}.{idx}",
                ): idx
                for idx in dirty_indices
            }
            for future, idx in futures.items():
                try:
                    staged_tmps[idx] = future.result()
                except Exception as exc:  # noqa: BLE001
                    errors.append(str(exc))

    if errors:
        for tmp_path, _, tmp_meta, _ in staged_tmps.values():
            with suppress(OSError):
                tmp_path.unlink(missing_ok=True)
                if tmp_meta is not None:
                    tmp_meta.unlink(missing_ok=True)
        for msg in errors:
            print(f"compile_shader: ERROR: {msg}", file=sys.stderr)
        return 1

    # Commit every validated SPIR-V + .armeta atomically, then atomically publish shader-manifest.json.
    manifest_entries: list[dict] = []
    for idx, spec in enumerate(specs):
        final_spv = output_dir / f"{spec['id']}.spv"
        final_meta = output_dir / f"{spec['id']}.armeta"
        if idx in staged_tmps:
            tmp_path, spirv_hash, tmp_meta, meta_info = staged_tmps[idx]
            os.replace(tmp_path, final_spv)
            if tmp_meta is not None:
                os.replace(tmp_meta, final_meta)
        else:
            spirv_hash, meta_info = reused_hashes[idx]
        artifact_identity = canonical_hash(
            {
                "input_fingerprint": fingerprints[idx],
                "spirv_sha256": spirv_hash,
            }
        )
        entry_doc = {
            "id": spec["id"],
            "source": spec["source"],
            "source_sha256": spec["source_sha256"],
            "stage": spec["stage"],
            "entry": spec["entry"],
            "target_env": spec["target_env"],
            "defines": spec["defines"],
            "extra_flags": spec["extra_flags"],
            "product": spec["product"],
            "includes": spec["includes"],
            "logical_variant_id": spec["logical_variant_id"],
            "input_fingerprint": fingerprints[idx],
            "spirv_sha256": spirv_hash,
            "artifact_identity": artifact_identity,
        }
        if meta_info is not None:
            entry_doc["meta_file"] = f"{spec['id']}.armeta"
            entry_doc["meta_sha256"] = meta_info["meta_sha256"]
            entry_doc["content_hash64"] = meta_info["content_hash64"]
            entry_doc["interface_hash64"] = meta_info["interface_hash64"]
            entry_doc["push_constant_bytes"] = meta_info["push_constant_bytes"]
        manifest_entries.append(entry_doc)

    manifest_doc = {
        "schema_version": 1,
        "configuration": args.config,
        "profile": profile,
        "profile_flags": profile_flags,
        "glslc_version": glslc_version,
        "spirv_val_version": spirv_val_version,
        "reflector_version": reflector_version,
        "shaders": manifest_entries,
    }
    manifest_bytes = (json.dumps(manifest_doc, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    if not manifest_out_path.is_file() or manifest_out_path.read_bytes() != manifest_bytes:
        atomic_write_bytes(manifest_out_path, manifest_bytes)

    if args.deploy_dir:
        deploy_dir = args.deploy_dir.resolve()
        deploy_dir.mkdir(parents=True, exist_ok=True)
        for entry in manifest_entries:
            spv_name = f"{entry['id']}.spv"
            sync_file_if_changed(output_dir / spv_name, deploy_dir / spv_name)
            if args.reflector:
                meta_name = f"{entry['id']}.armeta"
                sync_file_if_changed(output_dir / meta_name, deploy_dir / meta_name)
        sync_file_if_changed(manifest_out_path, deploy_dir / "shader-manifest.json")

    return 0


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", required=True, type=Path)
    parser.add_argument(
        "--list-entries",
        action="store_true",
        help="Print expanded shader manifest entries as JSON and exit (for CMake/tooling).",
    )
    parser.add_argument("--shader-root", type=Path, default=None)
    parser.add_argument("--output-dir", type=Path, default=None)
    parser.add_argument("--config", default=None)
    parser.add_argument("--glslc", default=None)
    parser.add_argument("--spirv-val", default=None)
    parser.add_argument("--reflector", default=None)
    parser.add_argument("--binding-limits", type=Path, default=None)
    parser.add_argument("--deploy-dir", type=Path, default=None)
    parser.add_argument("--jobs", type=int, default=os.environ.get("AR_BUILD_WORKERS", min(8, os.cpu_count() or 4)))
    args = parser.parse_args(argv)
    try:
        if args.list_entries:
            data = json.loads(args.manifest.resolve().read_text(encoding="utf-8"))
            entries = expand_manifest_entries(data)
            payload = {
                "entries": [
                    {
                        "id": item["id"],
                        "source": item["source"],
                        "stage": item["stage"],
                        "product": item["product"],
                    }
                    for item in entries
                ]
            }
            print(json.dumps(payload, ensure_ascii=False))
            return 0
        for flag, value in (
            ("--shader-root", args.shader_root),
            ("--output-dir", args.output_dir),
            ("--config", args.config),
            ("--glslc", args.glslc),
            ("--spirv-val", args.spirv_val),
        ):
            if value is None:
                parser.error(f"{flag} is required unless --list-entries is passed")
        return build_shaders(args)
    except Exception as exc:  # noqa: BLE001
        print(f"compile_shader: ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
