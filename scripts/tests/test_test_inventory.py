"""Regression tests for scripts/validation/test_inventory.py and shared test_contract expansion."""

from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).parents[1]))
from validation import build_validation, test_inventory


def make_ctest_json(cases: list[tuple[str, list[str]]]) -> dict:
    return {
        "kind": "ctestInfo",
        "version": {"major": 1, "minor": 0},
        "tests": [
            {
                "name": name,
                "properties": [{"name": "LABELS", "value": labels}] if labels else [],
            }
            for name, labels in cases
        ],
    }


class TestInventoryTests(unittest.TestCase):
    def test_build_checks_contract_expands_identically_for_both_configs(self):
        manifest = Path(__file__).parents[2] / "workflow" / "build-checks.json"
        table = build_validation.load_table(manifest)
        ctest_cmds = [c for c in table["commands"] if c["parser_id"] == "ctest-junit"]
        self.assertEqual(len(ctest_cmds), 2)
        self.assertEqual(ctest_cmds[0]["expected_cases"], ctest_cmds[1]["expected_cases"])
        self.assertEqual(ctest_cmds[0]["gpu_cases"], ctest_cmds[1]["gpu_cases"])
        self.assertGreaterEqual(len(ctest_cmds[0]["expected_cases"]), 166)
        self.assertGreaterEqual(len(ctest_cmds[0]["gpu_cases"]), 65)

    def test_inventory_passes_on_exact_match(self):
        contract = {"required_cases": ["cpu-a", "gpu-b"], "gpu_cases": ["gpu-b"]}
        ctest_json = make_ctest_json([("cpu-a", []), ("gpu-b", ["gpu"])])
        self.assertEqual(test_inventory.validate_inventory(ctest_json, contract, "Debug"), [])

    def test_inventory_catches_missing_unregistered_duplicate_and_gpu_drift(self):
        contract = {"required_cases": ["cpu-a", "gpu-b"], "gpu_cases": ["gpu-b"]}
        ctest_json = make_ctest_json([
            ("cpu-a", ["gpu"]),   # unexpected gpu label
            ("cpu-a", []),        # duplicate
            ("extra-c", []),      # unregistered
        ])
        errors = test_inventory.validate_inventory(ctest_json, contract, "Debug")
        joined = "\n".join(errors)
        self.assertIn("duplicate CTest case(s): cpu-a", joined)
        self.assertIn("missing expected CTest case(s): gpu-b", joined)
        self.assertIn("unregistered CTest case(s) not in test_contract: extra-c", joined)
        self.assertIn("gpu_cases missing CTest 'gpu' label: gpu-b", joined)
        self.assertIn("CTest 'gpu'-labelled case(s) missing from gpu_cases: cpu-a", joined)
