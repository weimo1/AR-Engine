"""Build optional local demo packs from the Art OBJ collection. Requires NumPy."""
import argparse
import json
import math
from pathlib import Path
import shutil
import struct

TRI = struct.Struct('<9i')

import numpy as np


def obj(path):
    # These exports interleave vertex declarations and faces. Resolve relative
    # indices against the number of attributes present at each face.
    points, normals, uv = [], [], []
    groups = {}
    current = "default"
    for line in path.open(encoding="latin1"):
        parts = line.split()
        if not parts:
            continue
        kind = parts[0]
        if kind == "v":
            points.append(parts[1:4])
        elif kind == "vn":
            normals.append(parts[1:4])
        elif kind == "vt":
            uv.append(parts[1:3])
        elif kind == "usemtl":
            current = parts[1]
        elif kind == "f":
            face = []
            for token in parts[1:]:
                indices = token.split("/")
                if len(indices) != 3 or not indices[2]:
                    raise ValueError(f"Missing normal in {path}")
                a, b, c = int(indices[0]), int(indices[1] or 0), int(indices[2])
                a = a - 1 if a > 0 else len(points) + a
                b = b - 1 if b >= 0 else len(uv) + b
                c = c - 1 if c > 0 else len(normals) + c
                if not (0 <= a < len(points) and -1 <= b < len(uv) and 0 <= c < len(normals)):
                    raise ValueError(f"Bad face in {path}")
                face.append((a, b, c))
            dest = groups.setdefault(current, bytearray())
            for i in range(2, len(face)):
                dest.extend(TRI.pack(*face[0], *face[i-1], *face[i]))
    tex = np.array(uv, dtype="<f4").reshape(-1, 2)
    tex[:, 1] = 1 - tex[:, 1]
    return (np.array(points, dtype="<f4"), np.vstack([tex, np.zeros((1, 2), '<f4')]),
            np.array(normals, dtype="<f4"), groups)


def write_mesh(root, name, attrs, indices, material, texture):
    data = bytearray()
    views, accessors = [], []
    for arr, kind in zip([*attrs, indices], ["VEC3", "VEC2", "VEC3", "SCALAR"]):
        views.append(dict(buffer=0, byteOffset=len(data), byteLength=arr.nbytes))
        accessors.append(dict(bufferView=len(views)-1, componentType=5125 if kind == "SCALAR" else 5126,
                              count=len(arr), type=kind))
        data.extend(arr.tobytes())
    accessors[0].update(min=attrs[0].min(axis=0).tolist(), max=attrs[0].max(axis=0).tolist())
    if len(data) > 64 * 1024 * 1024:
        raise ValueError(f"{name}: primitive exceeds the binary buffer limit")
    binary = name + ".bin"
    (root / binary).write_bytes(data)
    gltf = dict(asset=dict(version="2.0"), scene=0, scenes=[dict(nodes=[0])], nodes=[dict(mesh=0)],
                meshes=[dict(primitives=[dict(attributes=dict(POSITION=0, TEXCOORD_0=1, NORMAL=2),
                                              indices=3, material=0)])],
                buffers=[dict(uri=binary, byteLength=len(data))], bufferViews=views,
                accessors=accessors, materials=[material])
    if texture:
        gltf.update(images=[dict(uri=texture)], textures=[dict(source=0)])
    (root / (name + ".gltf")).write_text(json.dumps(gltf), encoding="utf8")


def add(objects, src, root, model, position, height=None, surface=None):
    folder = src / model
    textures, masks = {}, set()
    if model == "sponza":
        for line in (folder / "sponza.mtl").read_text(encoding="latin1").splitlines():
            words = line.split()
            if not words:
                continue
            if words[0] == "newmtl":
                key = words[1]
            elif words[0] == "map_Kd":
                source = (folder / words[1].replace("\\", "/")).resolve()
                if not source.is_relative_to(folder.resolve()) or source.suffix.lower() != ".png":
                    raise ValueError("Invalid local texture path")
                textures[key] = source
            elif words[0] == "map_d":
                masks.add(key)
    xyz, uv, normal, groups = obj(folder / (model + ".obj"))
    lengths = np.linalg.norm(normal, axis=1)
    normal[lengths > 0] /= lengths[lengths > 0, None]
    lo, hi = xyz.min(axis=0), xyz.max(axis=0)
    print(model, lo, hi, len(groups), flush=True)
    if height:
        center = (hi + lo) / 2
        center[1] = lo[1]
        xyz = (xyz - center) * (height / float(hi[1] - lo[1]))
    else:
        xyz *= 0.01
    for key, faces in groups.items():
        color, metal, rough = surface or ([1, 1, 1, 1], 0, 0.78)
        pbr = dict(baseColorFactor=color, metallicFactor=metal, roughnessFactor=rough)
        material = dict(pbrMetallicRoughness=pbr, doubleSided=True)
        texture = None
        if key in textures:
            texture = textures[key].name
            shutil.copyfile(textures[key], root / texture)
            pbr["baseColorTexture"] = dict(index=0)
        if key in masks:
            material.update(alphaMode="MASK", alphaCutoff=0.5)
        raw = np.frombuffer(faces, dtype="<i4").reshape(-1, 3)
        # One indexed primitive per material. Never expose arbitrary index chunks as nodes.
        if len(raw) > 4 * 1024 * 1024:
            raise ValueError(f"{model}: primitive exceeds the engine index limit")
        if len(raw):
            ids, inv = np.unique(raw, axis=0, return_inverse=True)
            if len(ids) > 1024 * 1024:
                raise ValueError(f"{model}: primitive exceeds the engine vertex limit")
            name = f"{model}_{len(objects)+1:02d}"
            verts = xyz[ids[:, 0]]
            ns = normal[ids[:, 2]]
            missing = lengths[ids[:, 2]] == 0
            if missing.any():
                tri = inv.reshape(-1, 3)
                a, b, c = verts[tri].transpose(1, 0, 2)
                face = np.cross(b-a, c-a)
                accum = np.zeros_like(ns)
                for col in tri.T:
                    np.add.at(accum, col, face)
                ns[missing] = accum[missing]
                norm = np.linalg.norm(ns, axis=1)
                ns[norm == 0] = [0, 1, 0]
                ns[norm > 0] /= norm[norm > 0, None]
            write_mesh(root, name, [verts, uv[ids[:, 1]], ns],
                       inv.reshape(-1).astype("<u4"), material, texture)
            objects.append(dict(id=len(objects)+1, name=model.title() if len(groups)==1 else f"{model} {key}",
                                asset=name+".gltf", position=position, rotation=[0, 0, 0, 1],
                                scale=[1, 1, 1], visible=True, cast_shadows=True))


def room(objects, src, root):
    add(objects, src, root, "bunny", [-0.57, 0, 0.18], 1.16, ([0.76]*3+[1], 0, 0.78))

    def panel(name, origin, u, v, rgb):
        o, u, v = (np.array(x, dtype="<f4") for x in (origin, u, v))
        n = np.cross(u, v)
        n /= np.linalg.norm(n)
        write_mesh(root, name, [np.stack([o,o+u,o+u+v,o+v]),
                   np.array([[0,0],[1,0],[1,1],[0,1]],"<f4"), np.tile(n,(4,1))],
                   np.array([0,1,2,0,2,3],"<u4"),
                   dict(pbrMetallicRoughness=dict(baseColorFactor=[*rgb,1],
                        metallicFactor=0,roughnessFactor=0.95)), None)
        objects.append(dict(id=len(objects)+1, name=name, asset=name+".gltf",
                            position=[0,0,0], rotation=[0,0,0,1], scale=[1,1,1],
                            visible=True, cast_shadows=True))
    white = [0.66]*3
    panel("Floor", [-2,0,2], [4,0,0], [0,0,-4], white)
    panel("Back", [-2,0,-2], [4,0,0], [0,3,0], white)
    panel("Red", [-2,0,2], [0,0,-4], [0,3,0], [0.72,0.055,0.035])
    panel("Green", [2,0,-2], [0,0,4], [0,3,0], [0.055,0.55,0.12])
    panel("Canopy", [-2,3,-2], [4,0,0], [0,0,1.8], white)
    panel("BlockFront", [0.25,0,0], [0.95,0,0], [0,1.45,0], white)
    panel("BlockTop", [0.25,1.45,0], [0.95,0,0], [0,0,-1], white)
    panel("BlockLeft", [0.25,0,-1], [0,0,1], [0,1.45,0], white)
    panel("BlockRight", [1.2,0,0], [0,0,-1], [0,1.45,0], white)
    panel("BlockBack", [1.2,0,-1], [-0.95,0,0], [0,1.45,0], white)


def build(src, output, pack):
    root = output / pack / "assets"
    root.mkdir(exist_ok=True, parents=True)
    if (root.parent / "scene.json").exists():
        raise FileExistsError("Scene already exists. Choose a new --out to preserve edits.")
    objects = []
    if pack == "room":
        room(objects, src, root)
        pos, yaw, pitch = [0, 1.48, 4.7], 0, -0.1
    elif pack == "sponza":
        add(objects, src, root, "sponza", [0, 0, 0])
        pos, yaw, pitch = [9, 1.65, 0], math.pi / 2, 0.14
    else:
        add(objects, src, root, "bunny", [-1.55, 0, 0], 1.2, ([0.8, 0.72, 0.58, 1], 0, 0.6))
        add(objects, src, root, "buddha", [0, 0, 0], 1.85, ([0.85, 0.47, 0.14, 1], 0.72, 0.32))
        add(objects, src, root, "dragon", [1.65, 0, 0], 1.35, ([0.12, 0.48, 0.39, 1], 0.2, 0.28))
        for part in objects:
            if part["name"].startswith("buddha"):
                part["rotation"] = [0, 1, 0, 0]
            if part["name"].startswith("dragon"):
                part["rotation"] = [0, math.sqrt(0.5), 0, math.sqrt(0.5)]
        # Neutral receiver and cove for contact shadows and screen-space AO.
        floor = np.array([[-8,0,6],[8,0,6],[8,0,-2],[-8,0,-2],
                          [-8,0,-2],[8,0,-2],[8,6,-2],[-8,6,-2]], dtype="<f4")
        write_mesh(root, "studio", [floor, np.zeros((8,2),"<f4"),
                   np.array([[0,1,0]]*4+[[0,0,1]]*4,"<f4")],
                   np.array([0,1,2,0,2,3,4,5,6,4,6,7],"<u4"),
                   dict(pbrMetallicRoughness=dict(baseColorFactor=[0.24,0.25,0.29,1],
                        metallicFactor=0,roughnessFactor=0.9)), None)
        objects.append(dict(id=len(objects)+1, name="Studio", asset="studio.gltf",
                            position=[0,0,0], rotation=[0,0,0,1], scale=[1,1,1],
                            visible=True, cast_shadows=False))
        pos, yaw, pitch = [0, 1.38, 3.45], 0, -0.15
    sy, cy = math.sin(yaw/2), math.cos(yaw/2)
    sx, cx = math.sin(pitch/2), math.cos(pitch/2)
    camera = dict(position=pos, orientation=[cy*sx, sy*cx, -sy*sx, cy*cx], fov_y=1.03, near=0.05, far=100)
    light = dict(direction=[0.35, -0.92, -0.18], color=[1, 0.94, 0.82], intensity=3.2, cast_shadows=True)
    if pack == "sculptures":
        light["direction"] = [0.6, -0.7, -0.55]
    if pack == "room":
        light["direction"] = [0.4, -1, -0.56]
        camera["fov_y"] = 0.72
    scene = dict(version=2, camera=camera, directional_light=light, objects=objects)
    (root.parent / "scene.json").write_text(json.dumps(scene, indent=2), encoding="utf8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("art", type=Path)
    parser.add_argument("pack", choices=["sponza", "sculptures", "room"])
    parser.add_argument("--out", type=Path, default=Path("build/RelWithDebInfo/editor/RelWithDebInfo/content/demos"))
    args = parser.parse_args()
    build(args.art, args.out, args.pack)
