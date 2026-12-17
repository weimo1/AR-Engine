"""Regression tests for scripts/ci/write_summary.py."""

import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).parents[1]))
from ci import write_summary


class CiSummaryTests(unittest.TestCase):
    def test_build_summary_passing_and_failing_cases(self):
        with tempfile.TemporaryDirectory() as raw:
            build_root = Path(raw)
            val_dir = build_root / "logs" / "validation"
            val_dir.mkdir(parents=True)
            (build_root / "identity" / "Debug").mkdir(parents=True)
            (build_root / "identity" / "Debug" / "build-identity.json").write_text(
                json.dumps({"build_id": "abcdef1234567890"}), encoding="utf-8"
            )
            (val_dir / "results.json").write_text(
                json.dumps({
                    "commands": [
                        {
                            "id": "clcmd-Debug",
                            "passed": True,
                            "child_exit": 0,
                            "elapsed_seconds": 125,
                            "detail": {"configuration": "Debug", "counts": {"warnings": 3, "errors": 0}},
                        },
                        {
                            "id": "clcmd-RelWithDebInfo",
                            "passed": False,
                            "child_exit": 1,
                            "elapsed_seconds": 90,
                            "log": "clcmd-Rel.log",
                            "detail": {"configuration": "RelWithDebInfo", "counts": {"warnings": 1, "errors": 2}},
                        },
                    ]
                }),
                encoding="utf-8",
            )
            (val_dir / "ctest-Debug.xml").write_text(
                '<testsuite tests="101" failures="1" skipped="1">'
                '<testcase name="public-headers"><skipped/></testcase>'
                '<testcase name="shader-build-pipeline"><failure message="drift"/></testcase>'
                '</testsuite>',
                encoding="utf-8",
            )
            (val_dir / "ctest-RelWithDebInfo.xml").write_text(
                '<testsuite tests="100" failures="0" skipped="0">'
                '<testcase name="shader-build-pipeline"/>'
                '</testsuite>',
                encoding="utf-8",
            )
            md = write_summary.render_build_summary(
                commit_sha="1234567890abcdef",
                build_root=build_root,
                cache_hit="true",
                artifact_id="123456",
            )
            self.assertNotIn("verified locally", md)
            self.assertIn("2m 05s", md)
            self.assertIn("FAIL (exit 1)", md)
            self.assertIn("3 warn / 0 err", md)
            self.assertIn("1 warn / 2 err", md)
            self.assertIn("99/101 passed (1 failed, 1 skipped)", md)
            self.assertIn("| Shader Pipeline | FAIL | PASS |", md)
            self.assertIn("| Public Headers | SKIP | MISSING |", md)
            self.assertIn("`Debug`: `shader-build-pipeline`", md)
            self.assertIn("`clcmd-RelWithDebInfo`", md)

    def test_build_summary_survives_missing_artifacts(self):
        with tempfile.TemporaryDirectory() as raw:
            md = write_summary.render_build_summary(
                commit_sha="deadbeef",
                build_root=Path(raw),
                cache_hit="",
                artifact_id="",
            )
            self.assertIn("results.json", md)
            self.assertIn("not run", md)

    def test_workflow_summary_distinguishes_intentional_and_blocked_skips(self):
        intentional = write_summary.render_workflow_summary(
            commit_sha="aaa",
            event_name="push",
            code_quality="success",
            project_validation="success",
            windows_build="skipped",
            build_requested="false",
            skip_reason="docs-only change",
            cache_hit="",
            artifact_id="",
        )
        self.assertIn("Intentional skip: docs-only change", intentional)

        blocked = write_summary.render_workflow_summary(
            commit_sha="bbb",
            event_name="push",
            code_quality="failure",
            project_validation="success",
            windows_build="skipped",
            build_requested="true",
            skip_reason="",
            cache_hit="",
            artifact_id="",
        )
        self.assertIn("Not executed: blocked by upstream job failure or cancellation", blocked)

    def test_summary_status_requires_success_or_explicit_docs_skip(self):
        with tempfile.TemporaryDirectory() as folder:
            def run(quality, build, requested, event="push"):
                return write_summary.main([
                    "workflow", "--output", str(Path(folder) / "summary.md"),
                    "--event", event, "--code-quality", quality, "--project-validation", "success",
                    "--windows-build", build, "--build-requested", requested, "--skip-reason", "docs-only",
                ])
            self.assertEqual(run("success", "success", "true"), 0)
            self.assertEqual(run("success", "skipped", "false"), 0)
            self.assertNotEqual(run("failure", "skipped", "false"), 0)
            self.assertNotEqual(run("success", "failure", "true"), 0)
            self.assertNotEqual(run("success", "skipped", "true"), 0)
            self.assertNotEqual(run("success", "skipped", "false", "workflow_dispatch"), 0)
