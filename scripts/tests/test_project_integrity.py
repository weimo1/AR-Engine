"""Regression tests for scripts/validation/project_integrity.py."""

import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).parents[1]))
from validation import project_integrity as pi


class ProjectIntegrityTests(unittest.TestCase):
    def test_repo_passes_all_integrity_checks(self):
        self.assertEqual(pi.run_all(pi.REPO_ROOT), [])

    def test_detects_missing_shader_and_unregistered_cpp(self):
        with tempfile.TemporaryDirectory() as raw:
            root = Path(raw)
            (root / "shaders" / "lighting").mkdir(parents=True)
            (root / "shaders" / "lighting" / "orphan.frag").write_text("#version 450\n", encoding="utf-8")
            (root / "shaders" / "shaders.json").write_text(
                json.dumps({"schema_version": 1, "shaders": [{"id": "missing.frag", "source": "lighting/missing.frag"}]}),
                encoding="utf-8",
            )
            shader_errors = pi.check_shader_manifest(root)
            self.assertEqual(len(shader_errors), 2)

            (root / "engine" / "core" / "src").mkdir(parents=True)
            (root / "engine" / "core" / "CMakeLists.txt").write_text("set(srcs src/Used.cpp)\n", encoding="utf-8")
            (root / "engine" / "core" / "src" / "Used.cpp").write_text("int a;\n", encoding="utf-8")
            (root / "engine" / "core" / "src" / "Orphan.cpp").write_text("int b;\n", encoding="utf-8")
            cmake_errors = pi.check_cmake_sources(root)
            self.assertEqual(cmake_errors, ["engine/core/src/Orphan.cpp is not listed in engine/core/CMakeLists.txt"])

    def test_nested_shader_and_commented_out_cpp_are_not_registered(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            shader = root / "shaders" / "lighting" / "ao" / "new.comp"
            shader.parent.mkdir(parents=True)
            shader.touch()
            (root / "shaders/main.vert").touch()
            (root / "shaders/shaders.json").write_text(json.dumps({
                "shaders": [{"id": "main", "source": "main.vert"}]}))
            self.assertTrue(pi.check_shader_manifest(root))
            (root / "editor").mkdir()
            (root / "editor/Foo.cpp").touch()
            (root / "editor/CMakeLists.txt").write_text("set(srcs OtherFoo.cpp) # Foo.cpp\n")
            self.assertTrue(pi.check_cmake_sources(root))

    def test_variant_groups_and_unregistered_glsl(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "shaders" / "postprocess").mkdir(parents=True)
            (root / "shaders" / "common").mkdir(parents=True)
            (root / "shaders" / "postprocess" / "bloom.glsl").write_text("#version 450\n", encoding="utf-8")
            (root / "shaders" / "postprocess" / "orphan.glsl").write_text("#version 450\n", encoding="utf-8")
            (root / "shaders" / "common" / "helper.glsl").write_text("// common include\n", encoding="utf-8")
            (root / "shaders" / "shaders.json").write_text(
                json.dumps(
                    {
                        "schema_version": 1,
                        "variant_groups": [
                            {
                                "name": "bloom",
                                "source": "postprocess/bloom.glsl",
                                "stage": "fragment",
                                "target_env": "vulkan1.3",
                                "product": True,
                                "variants": [
                                    {"id": "bloom_a.frag", "defines": {"A": 1}},
                                    {"id": "bloom_b.frag", "defines": {"B": 1}},
                                ],
                            }
                        ],
                    }
                ),
                encoding="utf-8",
            )
            errors = pi.check_shader_manifest(root)
            self.assertEqual(errors, ["unregistered product shader source: shaders/postprocess/orphan.glsl"])

    def test_architecture_checks_existing_files_and_unknown_modules(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "engine/core/src/Old.cpp"
            source.parent.mkdir(parents=True)
            source.write_text('#include "render/View.h"')
            self.assertTrue(any("Old.cpp:1" in e for e in pi.check_engine_sources(root)))
            unknown = root / "engine/newmodule/src/New.cpp"
            unknown.parent.mkdir(parents=True)
            unknown.touch()
            self.assertTrue(any("newmodule" in e for e in pi.check_engine_sources(root)))
