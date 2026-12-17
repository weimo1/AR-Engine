"""Cross-checks registered CTest cases (`ctest --show-only=json-v1`) against workflow/build-checks.json.

Detects:
- Missing required test cases (deleted or accidentally omitted from CMakeLists.txt).
- Unregistered test cases (added to CMakeLists.txt without updating test_contract).
- Duplicate CTest case names.
- GPU label drift (tests labelled 'gpu' in CTest vs test_contract.gpu_cases).
- Configuration drift between Debug and RelWithDebInfo.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]


def parse_ctest_json(data: dict) -> tuple[list[str], set[str], list[str]]:
    """Return (all_names, gpu_labelled_names, duplicate_names)."""
    names: list[str] = []
    seen: set[str] = set()
    duplicates: list[str] = []
    gpu_labelled: set[str] = set()
    for entry in data.get("tests", []):
        name = entry.get("name", "")
        if not name:
            continue
        if name in seen:
            duplicates.append(name)
        seen.add(name)
        names.append(name)
        labels: list[str] = []
        for prop in entry.get("properties", []):
            if prop.get("name") == "LABELS" and isinstance(prop.get("value"), list):
                labels.extend(str(item) for item in prop["value"])
        if "gpu" in labels:
            gpu_labelled.add(name)
    return names, gpu_labelled, duplicates


def validate_inventory(ctest_data: dict, contract: dict, config: str = "") -> list[str]:
    errors: list[str] = []
    names, gpu_labelled, duplicates = parse_ctest_json(ctest_data)
    if duplicates:
        errors.append(f"duplicate CTest case(s): {', '.join(sorted(set(duplicates)))}")

    expected_required = set(contract.get("required_cases", []))
    extras = set(contract.get("config_extra_cases", {}).get(config, [])) if config else set()
    expected_all = expected_required | extras
    expected_gpu = set(contract.get("gpu_cases", []))

    actual_all = set(names)
    missing = sorted(expected_all - actual_all)
    unregistered = sorted(actual_all - expected_all)
    missing_gpu_label = sorted(expected_gpu - gpu_labelled)
    unexpected_gpu_label = sorted(gpu_labelled - expected_gpu)

    if missing:
        errors.append(f"missing expected CTest case(s): {', '.join(missing)}")
    if unregistered:
        errors.append(f"unregistered CTest case(s) not in test_contract: {', '.join(unregistered)}")
    if missing_gpu_label:
        errors.append(f"gpu_cases missing CTest 'gpu' label: {', '.join(missing_gpu_label)}")
    if unexpected_gpu_label:
        errors.append(f"CTest 'gpu'-labelled case(s) missing from gpu_cases: {', '.join(unexpected_gpu_label)}")
    return errors


def compare_configurations(debug_data: dict, rel_data: dict, contract: dict) -> list[str]:
    errors: list[str] = []
    errors.extend(f"[Debug] {e}" for e in validate_inventory(debug_data, contract, "Debug"))
    errors.extend(f"[RelWithDebInfo] {e}" for e in validate_inventory(rel_data, contract, "RelWithDebInfo"))
    return errors


def query_ctest(build_dir: Path, config: str) -> dict:
    completed = subprocess.run(
        ["ctest", "--test-dir", str(build_dir), "-C", config, "--show-only=json-v1"],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )
    if completed.returncode != 0:
        raise RuntimeError(f"ctest --show-only=json-v1 failed ({completed.returncode}): {completed.stderr}")
    return json.loads(completed.stdout)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, default=REPO_ROOT / "workflow" / "build-checks.json")
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--config", required=True)
    args = parser.parse_args(argv)

    table = json.loads(args.manifest.read_text(encoding="utf-8"))
    contract = table.get("test_contract")
    if not isinstance(contract, dict):
        print("test-inventory: error: manifest has no test_contract", file=sys.stderr)
        return 1
    try:
        ctest_data = query_ctest(args.build_dir, args.config)
    except (RuntimeError, json.JSONDecodeError) as exc:
        print(f"test-inventory: error: {exc}", file=sys.stderr)
        return 1
    errors = validate_inventory(ctest_data, contract, args.config)
    if errors:
        for err in errors:
            print(f"test-inventory: error: {err}", file=sys.stderr)
        return 1
    print(f"test-inventory: ok ({args.config}, {len(ctest_data.get('tests', []))} cases matched)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
