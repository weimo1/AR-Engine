"""Regression tests for scripts/validation/test_inventory.py and shared test_contract expansion."""

import json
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

    def test_inventory_precedes_execution_and_keeps_gpu_contract(self):
        import build_checks
        table = build_validation.load_table(Path(__file__).parents[2] / "workflow/build-checks.json")
        build_checks.without_gpu(table)
        for index, command in enumerate(table["commands"]):
            if command["parser_id"] != "ctest-junit":
                continue
            inventory = table["commands"][index - 1]
            self.assertEqual(inventory["parser_id"], "ctest-inventory")
            self.assertIn(inventory["id"], command["depends_on"])
            self.assertIn("--show-only=json-v1", inventory["argv"])
            self.assertNotIn("-LE", inventory["argv"])
            self.assertEqual(set(inventory["expected_cases"]) - set(command["expected_cases"]),
                             set(table["test_contract"]["gpu_cases"]))

    def test_rejects_inline_override_and_misspelled_configuration(self):
        path = Path(__file__).parents[2] / "workflow/build-checks.json"
        for typo in (False, True):
            data = json.loads(path.read_text(encoding="utf-8"))
            if typo:
                data["test_contract"]["config_extra_cases"]["Debgu"] = ["typo"]
            else:
                next(c for c in data["commands"] if c["parser_id"] == "ctest-junit")["gpu_cases"] = []
            with self.assertRaises(build_validation.TableError):
                build_validation._expand_test_contract(data)

    def test_inventory_parser_blocks_unlabelled_gpu_case_before_filtering(self):
        command = {"expected_cases": ["cpu", "gpu"], "gpu_cases": ["gpu"]}
        parser = build_validation.PARSER_FUNCTIONS["ctest-inventory"]
        with self.assertRaisesRegex(ValueError, "missing CTest 'gpu' label"):
            parser(command, [], json.dumps(make_ctest_json([("cpu", []), ("gpu", [])])), Path.cwd())
        data = make_ctest_json([("cpu", []), ("gpu", ["gpu"])])
        self.assertEqual(parser(command, [], json.dumps(data), Path.cwd()), {"registered": 2, "gpu": 1})
