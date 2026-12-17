"""Regression tests for the incremental C++ quality checks."""

import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest


spec = importlib.util.spec_from_file_location(
    "check_cpp_quality", Path(__file__).parents[1] / "check_cpp_quality.py")
quality = importlib.util.module_from_spec(spec)
spec.loader.exec_module(quality)


class SourceChecks(unittest.TestCase):
    def test_inline_block_comment_cannot_trigger_rules(self):
        source = [
            "int x; /* open",
            "using namespace std;",
            "#include <vulkan/vulkan.h>",
            '#include "../../rhi/src/Private.h"',
            "vkQueueWaitIdle(queue);",
            "*/ using namespace std;",
        ]
        findings = list(quality.check_source("engine/core/include/core/API.h", source, {2, 3, 4, 5, 6}))
        self.assertEqual(findings, [(6, "error", "avoid using namespace in a header")])

    def test_literals_cannot_trigger_or_hide_call(self):
        source = [
            'const char* raw = R"example(',
            "#include <vulkan/vulkan.h>",
            "vkDeviceWaitIdle(device);",
            ')example";',
            'log("https://example.com/vkDeviceWaitIdle("); vkQueueWaitIdle(queue);',
            'log("/* this is a string */"); // vkDeviceWaitIdle(device);',
            "#include /* comment */ <vulkan/vulkan.h>",
        ]
        findings = list(quality.check_source("engine/core/src/Example.cpp", source, {2, 3, 5, 6, 7}))
        self.assertEqual([(line, severity) for line, severity, _ in findings], [(5, "notice"), (7, "error")])

    def test_module_layering_and_editor_boundaries(self):
        self.assertEqual(
            list(quality.check_source("engine/rhi/include/rhi/Bad.h", ['#include "render/View.h"'], {1})),
            [(1, "error", "rhi must not depend on disallowed engine module")],
        )
        self.assertEqual(
            list(quality.check_source("engine/render/src/Bad.cpp", ['#include <vulkan/vulkan.h>'], {1})),
            [(1, "error", "render must not include Vulkan headers")],
        )
        self.assertEqual(
            list(quality.check_source("engine/render/src/Bad.cpp", ['#include "runtime/Session.h"'], {1})),
            [(1, "error", "render must not depend on disallowed engine module")],
        )
        self.assertEqual(
            list(quality.check_source("editor/app/Bad.cpp", ['#include "rhi/Device.h"', '#include "render/graph/RenderGraph.h"'], {1, 2})),
            [
                (1, "error", "editor must not directly include rhi/Device.h"),
                (2, "error", "editor must not directly include render/graph/RenderGraph.h"),
            ],
        )

    def test_relative_include_normalization_catches_bypasses(self):
        self.assertEqual(
            list(quality.check_source(
                "engine/rhi/src/Bad.cpp",
                ['#include "../../render/include/render/View.h"'],
                {1},
            )),
            [(1, "error", "rhi must not depend on disallowed engine module")],
        )
        self.assertEqual(
            list(quality.check_source(
                "engine/render/src/Bad.cpp",
                ['#include "./runtime/RuntimeSession.h"', '#include "../vulkan/vulkan.h"'],
                {1, 2},
            )),
            [
                (1, "error", "render must not depend on disallowed engine module"),
                (2, "error", "render must not include Vulkan headers"),
            ],
        )
        self.assertEqual(
            list(quality.check_source(
                "editor/app/Bad.cpp",
                [
                    '#include "../../engine/rhi/include/rhi/Device.h"',
                    '#include "render/graph/../graph/RenderGraph.h"',
                ],
                {1, 2},
            )),
            [
                (1, "error", "editor must not directly include rhi/Device.h"),
                (2, "error", "editor must not directly include render/graph/RenderGraph.h"),
            ],
        )

    def test_public_header_leaks_pass_autonomy_and_retired_headers(self):
        self.assertEqual(
            list(quality.check_source(
                "engine/scene/include/scene/Bad.h",
                ['#include <entt/entt.hpp>'],
                {1},
            )),
            [(1, "error", "public header must not leak third-party implementation headers")],
        )
        self.assertEqual(
            list(quality.check_source(
                "engine/render/src/passes/lighting/BadPass.cpp",
                ['#include "rhi/Device.h"', '#include "render/RenderPasses.h"'],
                {1, 2},
            )),
            [
                (1, "error", "effect pass must not directly include low-level RHI device/queue/swapchain headers"),
                (2, "error", "retired aggregate header must not be reintroduced"),
            ],
        )
        with self.assertRaises(ValueError):
            quality.validate_rules_acyclic({"a": ["b"], "b": ["a"]})

    def test_worktree_mode_collects_modified_and_untracked_cpp(self):
        with tempfile.TemporaryDirectory() as raw:
            repo = Path(raw)
            subprocess.check_call(["git", "init", "-q"], cwd=repo)
            subprocess.check_call(["git", "config", "user.email", "test@example.com"], cwd=repo)
            subprocess.check_call(["git", "config", "user.name", "Test"], cwd=repo)
            tracked = repo / "engine" / "rhi" / "src" / "Keep.cpp"
            tracked.parent.mkdir(parents=True, exist_ok=True)
            tracked.write_text("int ok = 1;\n", encoding="utf-8")
            subprocess.check_call(["git", "add", "."], cwd=repo)
            subprocess.check_call(["git", "commit", "-q", "-m", "init"], cwd=repo)

            tracked.write_text('#include "../../render/include/render/View.h"\nint ok = 1;\n', encoding="utf-8")
            untracked = repo / "editor" / "app" / "NewBad.cpp"
            untracked.parent.mkdir(parents=True, exist_ok=True)
            untracked.write_text('#include "rhi/Device.h"\n', encoding="utf-8")

            targets = quality.collect_targets(None, worktree=True, cwd=repo)
            by_path = {name: changed for name, changed, _ in targets}
            self.assertIn("engine/rhi/src/Keep.cpp", by_path)
            self.assertIn("editor/app/NewBad.cpp", by_path)
            self.assertEqual(by_path["editor/app/NewBad.cpp"], {1})

    def test_rule_lists_must_not_be_strings(self):
        with tempfile.TemporaryDirectory() as raw:
            path = Path(raw) / "rules.json"
            rules = dict(quality.DEFAULT_RULES, retired_aggregate_headers="render/ScenePasses.h")
            path.write_text(json.dumps(rules), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "retired_aggregate_headers"):
                quality.load_rules(path)
