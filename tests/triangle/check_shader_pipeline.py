"""CPU acceptance tests for F0-1 declarative shader build, artifact identity, and config isolation."""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

EXPECTED_PRODUCT_SHADERS = sorted(
    [
        "fullscreen.vert",
        "render_bloom_prefilter.frag",
        "render_bloom_downsample.frag",
        "render_bloom_upsample.frag",
        "render_deferred.frag",
        "render_display.frag",
        "render_fxaa.frag",
        "render_gtao.frag",
        "render_gtao_depth.frag",
        "render_gtao_mips.frag",
        "render_gtao_blur.frag",
        "render_overlay.frag",
        "render_overlay.vert",
        "render_scene_cull.comp",
        "render_scene_gbuffer.frag",
        "render_scene_gbuffer.vert",
        "render_scene_shadow.vert",
        "render_scene_shadow_mask.frag",
        "render_scene_shadow_mask.vert",
        "render_scene_transparent.frag",
        "render_scene_transparent.vert",
        "render_scene_oit_accum.frag",
        "render_oit_composite.frag",
        "render_shader_lab.frag",
        "render_skybox.frag",
    ]
)


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_compiler(
    compiler_script: Path,
    *,
    manifest: Path,
    shader_root: Path,
    output_dir: Path,
    config: str,
    glslc: str,
    spirv_val: str,
    extra_args: list[str] | None = None,
) -> subprocess.CompletedProcess[str]:
    cmd = [
        sys.executable,
        "-B",
        str(compiler_script),
        "--manifest",
        str(manifest),
        "--shader-root",
        str(shader_root),
        "--output-dir",
        str(output_dir),
        "--config",
        config,
        "--glslc",
        glslc,
        "--spirv-val",
        spirv_val,
    ]
    if extra_args:
        cmd.extend(extra_args)
    return subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=120,
    )


def write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


def make_mini_shader_tree(root: Path, leaf_value: str = "0.25") -> tuple[Path, Path]:
    shader_root = root / "shaders"
    write_text(
        shader_root / "common" / "leaf.glsl",
        f"const float kLeafBias = {leaf_value};\n",
    )
    write_text(
        shader_root / "common" / "mid.glsl",
        '#include "common/leaf.glsl"\nvec3 computeTint(float s) { return vec3(s + kLeafBias); }\n',
    )
    write_text(
        shader_root / "sample.frag",
        "#version 460\n"
        "#extension GL_GOOGLE_include_directive : require\n"
        '#include "common/mid.glsl"\n'
        "layout(location = 0) out vec4 outColor;\n"
        "void main() {\n"
        "    float scale = float(AR_SCALE_A + AR_SCALE_B) * 0.1;\n"
        "    outColor = vec4(computeTint(scale), 1.0);\n"
        "}\n",
    )
    manifest = shader_root / "shaders.json"
    write_text(
        manifest,
        json.dumps(
            {
                "schema_version": 1,
                "shaders": [
                    {
                        "id": "sample.frag",
                        "source": "sample.frag",
                        "stage": "fragment",
                        "entry": "main",
                        "target_env": "vulkan1.3",
                        "defines": {"AR_SCALE_B": 2, "AR_SCALE_A": 1},
                        "extra_flags": [],
                        "product": True,
                    }
                ],
            },
            indent=2,
        )
        + "\n",
    )
    return shader_root, manifest


def check_built_repo_manifest(manifest_path: Path, expected_config: str, spirv_val: str) -> None:
    if not manifest_path.is_file():
        raise RuntimeError(f"missing built shader manifest: {manifest_path}")
    data = json.loads(manifest_path.read_text(encoding="utf-8"))
    if data.get("schema_version") != 1:
        raise RuntimeError(f"unexpected shader manifest schema_version: {data.get('schema_version')}")
    if data.get("configuration") != expected_config:
        raise RuntimeError(
            f"shader manifest configuration mismatch: expected {expected_config}, got {data.get('configuration')}"
        )
    expected_profile = "debug" if expected_config.lower() == "debug" else "optimized"
    if data.get("profile") != expected_profile:
        raise RuntimeError(
            f"shader manifest profile mismatch: expected {expected_profile}, got {data.get('profile')}"
        )
    if not data.get("glslc_version") or not data.get("spirv_val_version"):
        raise RuntimeError("shader manifest must record glslc_version and spirv_val_version")

    entries = data.get("shaders", [])
    bloom = {s["id"]: s for s in entries if s["id"].startswith("render_bloom_")}
    for stage in ("prefilter", "downsample", "upsample"):
        variant = bloom.get(f"render_bloom_{stage}.frag")
        if not variant or variant["source"] != "postprocess/bloom.glsl" or (
            variant["defines"].get(f"BLOOM_{stage.upper()}") != "1"
        ):
            raise RuntimeError(f"missing or misconfigured Bloom variant: {stage}")
    if len({s["spirv_sha256"] for s in bloom.values()}) != 3:
        raise RuntimeError("Bloom variants must compile to three distinct programs")
    if len(entries) != 58:
        raise RuntimeError(f"expected 58 compiled shader entries, got {len(entries)}")

    shader_dir = manifest_path.parent
    product_ids: list[str] = []
    seen_ids: set[str] = set()
    for entry in entries:
        shader_id = entry["id"]
        if shader_id in seen_ids:
            raise RuntimeError(f"duplicate shader id in manifest: {shader_id}")
        seen_ids.add(shader_id)
        if entry.get("product") is True:
            product_ids.append(shader_id)
        for field in (
            "logical_variant_id",
            "input_fingerprint",
            "artifact_identity",
            "spirv_sha256",
            "source",
            "source_sha256",
            "target_env",
        ):
            if not entry.get(field):
                raise RuntimeError(f"shader entry {shader_id} missing required field {field}")
        spv_path = shader_dir / f"{shader_id}.spv"
        if not spv_path.is_file():
            raise RuntimeError(f"missing built SPIR-V file: {spv_path}")
        actual_hash = sha256_file(spv_path)
        if actual_hash != entry["spirv_sha256"]:
            raise RuntimeError(
                f"SPIR-V hash mismatch for {shader_id}: disk={actual_hash} manifest={entry['spirv_sha256']}"
            )
        val = subprocess.run(
            [spirv_val, "--target-env", entry["target_env"], str(spv_path)],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
        )
        if val.returncode != 0:
            raise RuntimeError(f"spirv-val failed for {spv_path}:\n{val.stdout}\n{val.stderr}")

    if sorted(product_ids) != EXPECTED_PRODUCT_SHADERS:
        raise RuntimeError(
            f"product shader list mismatch:\nexpected={EXPECTED_PRODUCT_SHADERS}\nactual={sorted(product_ids)}"
        )


def run_synthetic_tests(compiler_script: Path, glslc: str, spirv_val: str, temp_root: Path) -> None:
    if not compiler_script.is_file():
        raise RuntimeError(f"missing shader compiler driver: {compiler_script}")

    temp_root.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix="shader-pipeline-", dir=temp_root) as raw:
        base = Path(raw)
        shader_root, manifest_a = make_mini_shader_tree(base / "case_a")
        out_debug = base / "build" / "shaders" / "Debug"
        out_rel = base / "build" / "shaders" / "RelWithDebInfo"

        # 1. Initial compile + transitive include discovery (sample.frag -> mid.glsl -> leaf.glsl)
        r1 = run_compiler(
            compiler_script,
            manifest=manifest_a,
            shader_root=shader_root,
            output_dir=out_debug,
            config="Debug",
            glslc=glslc,
            spirv_val=spirv_val,
        )
        if r1.returncode != 0:
            raise RuntimeError(f"initial compile failed:\n{r1.stdout}\n{r1.stderr}")
        m1 = json.loads((out_debug / "shader-manifest.json").read_text(encoding="utf-8"))
        e1 = m1["shaders"][0]
        include_paths = sorted(item["path"] for item in e1["includes"])
        if include_paths != ["common/leaf.glsl", "common/mid.glsl"]:
            raise RuntimeError(f"expected transitive includes [common/leaf.glsl, common/mid.glsl], got {include_paths}")
        good_spv_path = out_debug / "sample.frag.spv"
        good_spv_bytes = good_spv_path.read_bytes()
        good_manifest_text = (out_debug / "shader-manifest.json").read_text(encoding="utf-8")
        if sha256_file(good_spv_path) != e1["spirv_sha256"]:
            raise RuntimeError("published .spv does not match manifest spirv_sha256")

        # 2. Define insertion order invariance: identical logical_variant_id and artifact_identity
        shader_root_b, manifest_b = make_mini_shader_tree(base / "case_b")
        write_text(
            manifest_b,
            json.dumps(
                {
                    "schema_version": 1,
                    "shaders": [
                        {
                            "id": "sample.frag",
                            "source": "sample.frag",
                            "stage": "fragment",
                            "entry": "main",
                            "target_env": "vulkan1.3",
                            "defines": {"AR_SCALE_A": 1, "AR_SCALE_B": 2},
                            "extra_flags": [],
                            "product": True,
                        }
                    ],
                },
                indent=2,
            )
            + "\n",
        )
        out_b = base / "build_b" / "shaders" / "Debug"
        rb = run_compiler(
            compiler_script,
            manifest=manifest_b,
            shader_root=shader_root_b,
            output_dir=out_b,
            config="Debug",
            glslc=glslc,
            spirv_val=spirv_val,
        )
        if rb.returncode != 0:
            raise RuntimeError(f"define-order compile failed:\n{rb.stdout}\n{rb.stderr}")
        eb = json.loads((out_b / "shader-manifest.json").read_text(encoding="utf-8"))["shaders"][0]
        if eb["logical_variant_id"] != e1["logical_variant_id"]:
            raise RuntimeError("define insertion order changed logical_variant_id")
        if eb["input_fingerprint"] != e1["input_fingerprint"]:
            raise RuntimeError("define insertion order changed input_fingerprint")

        # 3. Deliberate spirv-val failure MUST preserve existing published good .spv & manifest
        write_text(shader_root / "common" / "leaf.glsl", "const float kLeafBias = 0.75;\n")
        fake_val = base / "fake_fail_val.cmd"
        write_text(fake_val, "@echo off\r\necho injected spirv-val failure 1>&2\r\nexit /b 1\r\n")
        r_fail_val = run_compiler(
            compiler_script,
            manifest=manifest_a,
            shader_root=shader_root,
            output_dir=out_debug,
            config="Debug",
            glslc=glslc,
            spirv_val=str(fake_val),
        )
        if r_fail_val.returncode == 0:
            raise RuntimeError("expected non-zero exit when spirv-val fails")
        if good_spv_path.read_bytes() != good_spv_bytes:
            raise RuntimeError("spirv-val failure corrupted existing published .spv")
        if (out_debug / "shader-manifest.json").read_text(encoding="utf-8") != good_manifest_text:
            raise RuntimeError("spirv-val failure corrupted existing published shader-manifest.json")
        stray_tmps = list(out_debug.glob("*.tmp*"))
        if stray_tmps:
            raise RuntimeError(f"spirv-val failure left temporary files behind: {stray_tmps}")

        # 4. Now rebuild with real spirv-val after leaf.glsl edit: logical_variant_id unchanged,
        #    artifact_identity & spirv_sha256 MUST update!
        r2 = run_compiler(
            compiler_script,
            manifest=manifest_a,
            shader_root=shader_root,
            output_dir=out_debug,
            config="Debug",
            glslc=glslc,
            spirv_val=spirv_val,
        )
        if r2.returncode != 0:
            raise RuntimeError(f"rebuild after transitive leaf edit failed:\n{r2.stdout}\n{r2.stderr}")
        m2 = json.loads((out_debug / "shader-manifest.json").read_text(encoding="utf-8"))
        e2 = m2["shaders"][0]
        if e2["logical_variant_id"] != e1["logical_variant_id"]:
            raise RuntimeError("source/include body change must NOT change logical_variant_id")
        if e2["artifact_identity"] == e1["artifact_identity"] or e2["spirv_sha256"] == e1["spirv_sha256"]:
            raise RuntimeError("transitive include edit did not trigger rebuild / artifact_identity update")

        # 5. Dual-config isolation under the same build tree: alternating Debug and RelWithDebInfo
        r_rel = run_compiler(
            compiler_script,
            manifest=manifest_a,
            shader_root=shader_root,
            output_dir=out_rel,
            config="RelWithDebInfo",
            glslc=glslc,
            spirv_val=spirv_val,
        )
        if r_rel.returncode != 0:
            raise RuntimeError(f"RelWithDebInfo compile failed:\n{r_rel.stdout}\n{r_rel.stderr}")
        m_rel = json.loads((out_rel / "shader-manifest.json").read_text(encoding="utf-8"))
        e_rel = m_rel["shaders"][0]
        if e_rel["logical_variant_id"] != e2["logical_variant_id"]:
            raise RuntimeError("Debug and RelWithDebInfo must share logical_variant_id")
        if e_rel["artifact_identity"] == e2["artifact_identity"]:
            raise RuntimeError("Debug (-g) and RelWithDebInfo (-O) must have distinct artifact_identity")
        if (out_debug / "sample.frag.spv").read_bytes() == (out_rel / "sample.frag.spv").read_bytes():
            raise RuntimeError("Debug (-g) and RelWithDebInfo (-O) SPIR-V bytes must be distinct")

        # Alternating back to Debug after changing leaf.glsl must NOT disturb RelWithDebInfo output
        rel_hash_before = sha256_file(out_rel / "sample.frag.spv")
        write_text(shader_root / "common" / "leaf.glsl", "const float kLeafBias = 0.50;\n")
        r_dbg_again = run_compiler(
            compiler_script,
            manifest=manifest_a,
            shader_root=shader_root,
            output_dir=out_debug,
            config="Debug",
            glslc=glslc,
            spirv_val=spirv_val,
        )
        if r_dbg_again.returncode != 0:
            raise RuntimeError(f"Debug rebuild failed:\n{r_dbg_again.stdout}\n{r_dbg_again.stderr}")
        if sha256_file(out_rel / "sample.frag.spv") != rel_hash_before:
            raise RuntimeError("building Debug mutated RelWithDebInfo shader output")

        # 6. Error rejection: missing include, cyclic include, illegal macro name, duplicate id
        write_text(shader_root / "common" / "cycle_a.glsl", '#include "common/cycle_b.glsl"\n')
        write_text(shader_root / "common" / "cycle_b.glsl", '#include "common/cycle_a.glsl"\n')
        write_text(
            shader_root / "bad_cycle.frag",
            '#version 460\n#extension GL_GOOGLE_include_directive : require\n#include "common/cycle_a.glsl"\nvoid main(){}\n',
        )
        bad_manifest = base / "bad_manifest.json"
        for label, payload in [
            (
                "cyclic include",
                {
                    "schema_version": 1,
                    "shaders": [
                        {
                            "id": "bad_cycle.frag",
                            "source": "bad_cycle.frag",
                            "stage": "fragment",
                            "entry": "main",
                            "target_env": "vulkan1.3",
                            "defines": {},
                            "extra_flags": [],
                            "product": False,
                        }
                    ],
                },
            ),
            (
                "illegal macro",
                {
                    "schema_version": 1,
                    "shaders": [
                        {
                            "id": "sample.frag",
                            "source": "sample.frag",
                            "stage": "fragment",
                            "entry": "main",
                            "target_env": "vulkan1.3",
                            "defines": {"AR_BAD;MACRO": 1},
                            "extra_flags": [],
                            "product": False,
                        }
                    ],
                },
            ),
            (
                "duplicate id",
                {
                    "schema_version": 1,
                    "shaders": [
                        {
                            "id": "dup.frag",
                            "source": "sample.frag",
                            "stage": "fragment",
                            "entry": "main",
                            "target_env": "vulkan1.3",
                            "defines": {},
                            "extra_flags": [],
                            "product": False,
                        },
                        {
                            "id": "dup.frag",
                            "source": "sample.frag",
                            "stage": "fragment",
                            "entry": "main",
                            "target_env": "vulkan1.3",
                            "defines": {},
                            "extra_flags": [],
                            "product": False,
                        },
                    ],
                },
            ),
        ]:
            write_text(bad_manifest, json.dumps(payload, indent=2) + "\n")
            res = run_compiler(
                compiler_script,
                manifest=bad_manifest,
                shader_root=shader_root,
                output_dir=base / "bad_out",
                config="Debug",
                glslc=glslc,
                spirv_val=spirv_val,
            )
            if res.returncode == 0:
                raise RuntimeError(f"expected compiler rejection for {label}")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", required=True, type=Path)
    parser.add_argument("--glslc", required=True)
    parser.add_argument("--spirv-val", required=True)
    parser.add_argument("--output-root", required=True, type=Path)
    parser.add_argument("--built-manifest", type=Path, default=None)
    parser.add_argument("--config", default=None)
    args = parser.parse_args(argv)

    run_synthetic_tests(args.compiler, args.glslc, args.spirv_val, args.output_root)
    if args.built_manifest is not None:
        if not args.config:
            raise RuntimeError("--config is required with --built-manifest")
        check_built_repo_manifest(args.built_manifest, args.config, args.spirv_val)
    print("shader-build-pipeline: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
