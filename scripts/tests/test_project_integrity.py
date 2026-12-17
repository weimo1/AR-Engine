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
