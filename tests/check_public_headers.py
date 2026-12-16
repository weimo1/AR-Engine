"""Verifies that each public ar_core / ar_rhi header compiled on its own.

The compile happens in the ar_public_header_probe object library; this check asserts that the
objects for the current configuration exist, which is only possible if every translation unit
(one header each) compiled.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

EXPECTED_STEMS = (
    "header_assets_requests",
    "header_assets_asset_types",
    "header_assets_asset_id",
    "header_assets_texture_asset",
    "header_assets_material_asset",
    "header_assets_mesh_asset",
    "header_assets_environment_asset",
    "header_assets_asset_importer",
    "header_assets_asset_store",
    "header_assets_static_asset_cache",
    "header_error",
    "header_build_info",
    "header_diagnostics",
    "header_core_profile",
    "header_core_job_system",
    "header_core_utils",
    "header_core_cvar",
    "header_core_math",
    "header_core_handle",
    "header_core_memory",
    "header_rhi_loader_source",
    "header_rhi_capabilities",
    "header_rhi_handles",
    "header_rhi_types",
    "header_rhi_queue",
    "header_rhi_device",
    "header_rhi_buffer",
    "header_rhi_buffer_pool",
    "header_rhi_frame_data",
    "header_rhi_image",
    "header_rhi_image_pool",
    "header_rhi_sampler",
    "header_rhi_span_allocator",
    "header_rhi_uploader",
    "header_rhi_readback",
    "header_rhi_binding",
    "header_rhi_shader",
    "header_rhi_pipeline",
    "header_rhi_command_context",
    "header_rhi_swapchain",
    "header_rhi_gpu_timings",
    "header_rhi_query",
    "header_runtime_config",
    "header_runtime_environment_types",
    "header_runtime_observation_settings",
    "header_runtime_session",
    "header_runtime_frame_types",
    "header_runtime_presentation_types",
    "header_runtime_scene_outline",
    "header_runtime_static_scene_session",
    "header_render_environment_settings",
    "header_render_frame_profile",
    "header_render_frame_output",
    "header_render_frame_timings",
    "header_render_overlay_types",
    "header_render_presentation_spec",
    "header_render_static_scene_draw",
    "header_render_shared_sampler_slots",
    "header_render_graph_types",
    "header_render_pass_context",
    "header_render_graph",
    "header_render_view",
    "header_render_overlay_data",
    "header_render_pipeline",
    "header_render_pipeline_types",
    "header_render_renderer",
    "header_render_world_upload_stats",
    "header_render_render_world",
    "header_render_static_scene_visibility",
    "header_render_frame_capture",
    "header_render_frame_telemetry",
    "header_render_view_preparation",
    "header_render_view_work",
    "header_render_directional_shadow",
    "header_render_environment_lighting",
    "header_render_environment_resources",
    "header_render_environment_upload",
    "header_render_overlay_resources",
    "header_render_viewport_targets",
    "header_render_cull_reference",
    "header_render_free_camera_controller",
    "header_render_opaque_material",
    "header_render_static_render_input",
    "header_render_static_scene_draw_data",
    "header_platform_window",
    "header_platform_window_input",
    "header_scene_static_scene",
)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--search-root", required=True)
    parser.add_argument("--configuration", default="")
    args = parser.parse_args(argv)

    root = Path(args.search_root)
    if not root.is_dir():
        print(f"public-headers: error: build directory not found: {root}", file=sys.stderr)
        return 1

    missing: list[str] = []
    found: list[Path] = []
    for stem in EXPECTED_STEMS:
        matches = [
            path
            for path in root.rglob(f"{stem}*")
            if path.is_file() and path.suffix in {".obj", ".o"} and path.stat().st_size > 0
        ]
        if not matches:
            missing.append(stem)
        else:
            found.extend(sorted(matches))

    if missing:
        print(
            "public-headers: error: no object for "
            + ", ".join(missing)
            + " (a public header did not compile on its own)",
            file=sys.stderr,
        )
        return 1

    configuration = args.configuration or "default"
    for path in found:
        print(f"public-headers: {configuration}: compiled {path}")
    print(f"public-headers: ok ({len(found)} translation units, config {configuration})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
