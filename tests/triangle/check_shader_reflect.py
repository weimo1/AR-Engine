"""Validates build-time ar_shader_reflect failure guards and transactional rollback.

Modes:
  offset-drift  : Compiles a valid shader first, then introduces a 4-byte DTO member offset drift
                  against shaders/shared/ and asserts compile_shader.py fails while leaving the
                  previously published .spv / .armeta / shader-manifest.json byte-identical.
  push-overflow : Compiles a valid shader first, then expands push constants to 144 bytes (>128B)
                  and asserts compile_shader.py fails while leaving previous outputs intact.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path


def verify_push_dto_registry_coverage(repo_root: Path) -> str | None:
    """Ensures every AR_GPU_PUSH_STRUCT in shaders/shared/ is registered in shader_reflect."""
    shared_dir = repo_root / "shaders" / "shared"
    reflect_src = repo_root / "tools" / "shader_reflect" / "main.cpp"
    if not shared_dir.is_dir() or not reflect_src.is_file():
        return f"missing shaders/shared or tools/shader_reflect/main.cpp under {repo_root}"

    declared: set[str] = set()
    push_re = re.compile(r"^\s*AR_GPU_PUSH_STRUCT\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", re.MULTILINE)
    for header in shared_dir.rglob("*.h"):
        declared.update(push_re.findall(header.read_text(encoding="utf-8")))

    registered = set(
        re.findall(r'reg\["([A-Za-z_][A-Za-z0-9_]*)"\]\s*=\s*ExpectedDto', reflect_src.read_text(encoding="utf-8"))
    )
    missing = sorted(declared - registered)
    if missing:
        return (
            "AR_GPU_PUSH_STRUCT DTO(s) missing from tools/shader_reflect/main.cpp: "
            + ", ".join(missing)
        )
    return None


VALID_PROBE_GLSL = """#version 450
#include "shared/PushConstants.h"

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(push_constant) uniform ValidPush {
    DisplayPushParams params;
} pc;

layout(set = 0, binding = 2, std430) buffer OutBuf {
    vec4 value;
} outBuf;

void main() {
    outBuf.value = vec4(pc.params.exposureScale, pc.params.gamma, float(pc.params.hdrImageSlot), 1.0);
}
"""

DRIFTED_DTO_GLSL = """#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

// Intentionally drifted DisplayPushParams: hdrImageSlot changed to uvec2 (8 bytes), shifting
// linearSamplerSlot from offset 4 -> 8 while keeping 8 members!
struct DisplayPushParams {
    uvec2 hdrImageSlot;
    uint linearSamplerSlot;
    uint debugMode;
    uint flags;
    float exposureScale;
    float gamma;
    float pad0;
    float pad1;
};

layout(push_constant) uniform DriftedPush {
    DisplayPushParams params;
} pc;

layout(set = 0, binding = 2, std430) buffer OutBuf {
    vec4 value;
} outBuf;

void main() {
    outBuf.value = vec4(pc.params.exposureScale, pc.params.gamma, float(pc.params.linearSamplerSlot), 1.0);
}
"""

OVERFLOW_PUSH_GLSL = """#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(push_constant) uniform OverflowPush {
    mat4 m0;
    mat4 m1;
    vec4 extra;
} pc;

layout(set = 0, binding = 2, std430) buffer OutBuf {
    vec4 value;
} outBuf;

void main() {
    outBuf.value = (pc.m0 * pc.extra) + (pc.m1 * pc.extra);
}
"""


def run_compiler(
    args: argparse.Namespace, manifest_path: Path, shader_root: Path, out_dir: Path
) -> subprocess.CompletedProcess[str]:
    cmd = [
        sys.executable,
        "-B",
        str(args.compiler),
        "--manifest",
        str(manifest_path),
        "--shader-root",
        str(shader_root),
        "--output-dir",
        str(out_dir),
        "--config",
        args.config,
        "--glslc",
        args.glslc,
        "--spirv-val",
        args.spirv_val,
        "--reflector",
        args.reflector,
    ]
    return subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=60,
    )


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", required=True, choices=["offset-drift", "push-overflow"])
    parser.add_argument("--compiler", required=True, type=Path)
    parser.add_argument("--glslc", required=True)
    parser.add_argument("--spirv-val", required=True)
    parser.add_argument("--reflector", required=True)
    parser.add_argument("--shader-root", required=True, type=Path)
    parser.add_argument("--output-root", required=True, type=Path)
    parser.add_argument("--config", required=True)
    args = parser.parse_args(argv)

    work_dir = (args.output_root / f"shader-reflect-{args.mode}").resolve()
    if work_dir.exists():
        shutil.rmtree(work_dir)
    src_root = work_dir / "shaders"
    out_dir = work_dir / "out"
    src_root.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    # Copy shared headers into isolated shader root so relative #include "shared/..." resolves cleanly.
    shutil.copytree(args.shader_root / "shared", src_root / "shared")

    shader_file = src_root / "probe.comp"
    shader_file.write_text(VALID_PROBE_GLSL, encoding="utf-8")

    manifest_path = src_root / "shaders.json"
    manifest_doc = {
        "schema_version": 1,
        "shaders": [
            {
                "id": "probe.comp",
                "source": "probe.comp",
                "stage": "compute",
                "entry": "main",
                "target_env": "vulkan1.3",
                "defines": {},
                "extra_flags": [],
                "product": False,
            }
        ],
    }
    manifest_path.write_text(json.dumps(manifest_doc, indent=2) + "\n", encoding="utf-8")

    # Step 1: Establish valid baseline artifacts.
    ok_res = run_compiler(args, manifest_path, src_root, out_dir)
    if ok_res.returncode != 0:
        print(
            f"check_shader_reflect({args.mode}): baseline compile failed:\n"
            f"{ok_res.stdout}\n{ok_res.stderr}",
            file=sys.stderr,
        )
        return 1

    spv_path = out_dir / "probe.comp.spv"
    meta_path = out_dir / "probe.comp.armeta"
    out_manifest = out_dir / "shader-manifest.json"
    if not (spv_path.is_file() and meta_path.is_file() and out_manifest.is_file()):
        print(f"check_shader_reflect({args.mode}): baseline outputs missing", file=sys.stderr)
        return 1

    baseline_spv = spv_path.read_bytes()
    baseline_meta = meta_path.read_bytes()
    baseline_manifest = out_manifest.read_bytes()

    # Step 2: Inject the fault and verify ar_shader_reflect rejects it without touching baseline files.
    if args.mode == "offset-drift":
        repo_root = Path(__file__).resolve().parents[2]
        coverage_err = verify_push_dto_registry_coverage(repo_root)
        if coverage_err is not None:
            print(f"check_shader_reflect(coverage): {coverage_err}", file=sys.stderr)
            return 1
        shader_file.write_text(DRIFTED_DTO_GLSL, encoding="utf-8")
        expected_tokens = ("DisplayPushParams", "offset drift")
    else:
        shader_file.write_text(OVERFLOW_PUSH_GLSL, encoding="utf-8")
        expected_tokens = ("144 bytes", "128 bytes")

    bad_res = run_compiler(args, manifest_path, src_root, out_dir)
    combined = f"{bad_res.stdout}\n{bad_res.stderr}"
    if bad_res.returncode == 0:
        print(
            f"check_shader_reflect({args.mode}): expected failure but compiler returned 0",
            file=sys.stderr,
        )
        return 1

    for token in expected_tokens:
        if token not in combined:
            print(
                f"check_shader_reflect({args.mode}): missing expected diagnostic '{token}' in:\n{combined}",
                file=sys.stderr,
            )
            return 1

    # Step 3: Assert transactional rollback preserved baseline outputs byte-for-byte.
    if (
        spv_path.read_bytes() != baseline_spv
        or meta_path.read_bytes() != baseline_meta
        or out_manifest.read_bytes() != baseline_manifest
    ):
        print(
            f"check_shader_reflect({args.mode}): failed compile corrupted existing published outputs!",
            file=sys.stderr,
        )
        return 1

    # Assert no stray temporary files left behind in output dir.
    stray_tmps = list(out_dir.glob("*.tmp*"))
    if stray_tmps:
        print(
            f"check_shader_reflect({args.mode}): stray temp files remained: {stray_tmps}",
            file=sys.stderr,
        )
        return 1

    print(f"check_shader_reflect({args.mode}): ok")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
