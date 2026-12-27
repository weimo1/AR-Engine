"""Run T134 from a built editor with the optional Sponza demo installed."""
import argparse
import json
import statistics
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "build/RelWithDebInfo/editor/RelWithDebInfo"
SCENE = BIN / "content/demos/sponza/scene.json"
SPEC = Path(__file__).with_name("t134_sponza.json")


def run(out, name, mode, scene, capture=False):
    spec = json.loads(SPEC.read_text(encoding="utf-8"))
    spec.update(name=name, scene=str(scene), asset_root=str(SCENE.parent / "assets"),
                output_dir=str(out / name))
    ao = spec["post_process"]["gtao"]
    if mode != "temporal16":
        ao.update(enabled=mode != "off", sampling="baseline32",
                  temporal_enabled=False, temporal_sampling=False)
    if capture:
        modes = ["ao_temporal", "ao_history_weight"] if mode == "temporal16" else ["ao_filtered"]
        spec.update(width=1280, height=720, warmup_frames=24,
                    capture_frames=list(range(120)), capture_modes=["final", *modes])
    path = out / (name + ".json")
    path.write_text(json.dumps(spec, indent=2), encoding="utf-8")
    subprocess.run([str(BIN / "ar_engine.exe"), "--benchmark", str(path)], check=True)
    report = json.loads((out / name / "summary.json").read_text(encoding="utf-8"))
    if capture:
        expected = len(spec["capture_frames"]) * len(spec["capture_modes"])
        if len(report["captured_files"]) != expected:
            raise ValueError(f"Incomplete capture {name}")
        return report
    if (report["formal_non_overflow_samples"] != spec["sample_frames"]
            or report["validation_enabled"]
            or report["metrics"]["gpu_total_ms"]["sample_count"] != spec["sample_frames"]
            or report["metrics"]["gpu_geometry_ms"]["sample_count"] != spec["sample_frames"]
            or (mode != "off" and report["metrics"]["gpu_gtao_total_ms"]["sample_count"]
                != spec["sample_frames"])):
        raise ValueError(f"Invalid timing run {name}")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="new directory for specs and raw reports")
    parser.add_argument("--mode", choices=("timing", "views", "capture"), default="timing")
    args = parser.parse_args()
    scene = json.loads(SCENE.read_text(encoding="utf-8"))
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    if args.mode == "capture":
        for mode in ("spatial32", "temporal16"):
            run(out, mode, mode, SCENE, capture=True)
        return
    cases = dict.fromkeys(("off", "spatial32", "temporal16"), SCENE)
    if args.mode == "views":
        cases = {"atrium": SCENE, "aisle": out / "aisle.json"}
        scene["camera"]["position"] = [9, 1.65, 4.2]
        cases["aisle"].write_text(json.dumps(scene), encoding="utf-8")
    reports = {key: [] for key in cases}
    names = list(cases)
    for i in range(3):
        for key in names[i % len(names):] + names[:i % len(names)]:
            mode = key if args.mode == "timing" else "temporal16"
            reports[key].append(run(out, f"{key}-{i}", mode, cases[key]))
    if len({r["build_identity"] for runs in reports.values() for r in runs}) != 1:
        raise ValueError("Build changed during measurement")
    for key, runs in reports.items():
        print(key, "history bytes", runs[0]["history_vram_bytes"])
        for label, metric in runs[0]["metrics"].items():
            if metric["median_ms"] is not None:
                print(label, *(round(statistics.median(r["metrics"][label][q] for r in runs), 3)
                               for q in ("median_ms", "p95_ms")))


if __name__ == "__main__":
    main()
