"""Build clangd commands from the VS generator's CMake File API reply. No second build tree."""
import json
from pathlib import Path
import shutil
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def read(path):
    return json.loads(path.read_text(encoding="utf-8"))


def commands(index):
    reply = index.parent
    objects = {x["kind"]: reply / x["jsonFile"] for x in read(index)["objects"]}
    model = read(objects["codemodel"])
    if Path(model["paths"]["source"]) != ROOT:
        raise ValueError("CMake reply belongs to a different checkout")
    compiler = shutil.which("clang-cl") or "clang-cl.exe"
    config, = model["configurations"]
    entries = {}
    # Production flags take priority when tests compile the same editor sources again.
    for ref in sorted(config["targets"], key=lambda t: t["name"] not in ("ar_engine_lib", "ar_engine")):
        target = read(reply / ref["jsonFile"])
        for group in target.get("compileGroups", []):
            if group["language"] not in ("CXX", "C"):
                continue
            flags = [compiler, "/c", "/DWIN32", "/D_WINDOWS", "/utf-8"]
            if group["language"] == "CXX":
                flags.extend(["/std:c++latest", "/EHsc", "/permissive-", "/Zc:__cplusplus"])
            flags.append("/MDd" if config["name"] == "Debug" else "/MD")
            if config["name"] != "Debug":
                flags.append("/DNDEBUG")
            flags.extend("/D" + d["define"] for d in group.get("defines", []))
            flags.extend("/I" + d["path"] for d in group.get("includes", []))
            for n in group["sourceIndexes"]:
                file = str(ROOT / target["sources"][n]["path"])
                entries.setdefault(file, dict(directory=str(ROOT), file=file, arguments=flags + [file]))
    if not entries:
        raise ValueError("Empty CMake code model")
    return list(entries.values())


if __name__ == "__main__":
    indexes = (ROOT / "build").glob("*/.cmake/api/v1/reply/index-*.json")
    index = max(indexes, key=lambda p: p.stat().st_mtime_ns, default=None)
    if not index:
        sys.exit("Run CMake: Configure in VS Code first.")
    data = commands(index)
    dest = ROOT / ".vscode/compile_commands.json"
    content = json.dumps(data, ensure_ascii=False, indent=2).encode("utf-8")
    if not dest.exists() or dest.read_bytes() != content:
        with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as tmp:
            tmp.write(content)
        Path(tmp.name).replace(dest)
    print(f"clangd: {len(data)} translation units from {index.relative_to(ROOT)}")
