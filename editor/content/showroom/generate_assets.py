"""Deterministically generate binary geometry and PNG textures for the showroom scene.

The glTF documents, scene.json, and LICENSE.txt live as plain UTF-8 text in
examples/triangle/content/showroom/. This script generates the four binary assets
(unit_box.bin, unit_sphere.bin, white.png, floor_grid.png) into the CMake build
deployment directory so no opaque binary blobs need to be committed to Git.
"""

from __future__ import annotations

import argparse
import math
import struct
import zlib
from pathlib import Path


def _pack_mesh(
    positions: list[tuple[float, float, float]],
    uvs: list[tuple[float, float]],
    normals: list[tuple[float, float, float]],
    indices: list[int],
) -> bytes:
    assert len(positions) == len(uvs) == len(normals)
    assert len(indices) % 3 == 0
    buf = bytearray()
    for x, y, z in positions:
        buf.extend(struct.pack("<3f", x, y, z))
    for u, v in uvs:
        buf.extend(struct.pack("<2f", u, v))
    for nx, ny, nz in normals:
        length = math.sqrt(nx * nx + ny * ny + nz * nz)
        assert abs(length - 1.0) < 1e-5
        buf.extend(struct.pack("<3f", nx, ny, nz))
    for idx in indices:
        buf.extend(struct.pack("<H", idx))
    return bytes(buf)


def build_unit_box() -> bytes:
    """1x1x1 cube centered at the origin, 24 vertices, 12 outward CCW triangles (840 bytes)."""
    faces = [
        # (normal, four CCW corners looking from outside)
        ((0.0, 0.0, 1.0), ((-0.5, -0.5, 0.5), (0.5, -0.5, 0.5), (0.5, 0.5, 0.5), (-0.5, 0.5, 0.5))),
        ((0.0, 0.0, -1.0), ((0.5, -0.5, -0.5), (-0.5, -0.5, -0.5), (-0.5, 0.5, -0.5), (0.5, 0.5, -0.5))),
        ((1.0, 0.0, 0.0), ((0.5, -0.5, 0.5), (0.5, -0.5, -0.5), (0.5, 0.5, -0.5), (0.5, 0.5, 0.5))),
        ((-1.0, 0.0, 0.0), ((-0.5, -0.5, -0.5), (-0.5, -0.5, 0.5), (-0.5, 0.5, 0.5), (-0.5, 0.5, -0.5))),
        ((0.0, 1.0, 0.0), ((-0.5, 0.5, 0.5), (0.5, 0.5, 0.5), (0.5, 0.5, -0.5), (-0.5, 0.5, -0.5))),
        ((0.0, -1.0, 0.0), ((-0.5, -0.5, -0.5), (0.5, -0.5, -0.5), (0.5, -0.5, 0.5), (-0.5, -0.5, 0.5))),
    ]
    quad_uvs = ((0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0))
    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    normals: list[tuple[float, float, float]] = []
    indices: list[int] = []
    for normal, corners in faces:
        base = len(positions)
        for corner, uv in zip(corners, quad_uvs):
            positions.append(corner)
            uvs.append(uv)
            normals.append(normal)
        indices.extend((base, base + 1, base + 2, base, base + 2, base + 3))
    data = _pack_mesh(positions, uvs, normals, indices)
    assert len(data) == 840
    return data


def build_unit_sphere() -> bytes:
    """Diameter-1 UV sphere (24x16), 425 vertices, 720 outward CCW triangles (17920 bytes)."""
    slices = 24
    stacks = 16
    radius = 0.5
    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    normals: list[tuple[float, float, float]] = []
    for stack in range(stacks + 1):
        v = stack / stacks
        phi = math.pi * v
        sin_phi = math.sin(phi)
        cos_phi = math.cos(phi)
        for sl in range(slices + 1):
            u = sl / slices
            theta = 2.0 * math.pi * u
            nx = sin_phi * math.cos(theta)
            ny = cos_phi
            nz = sin_phi * math.sin(theta)
            positions.append((radius * nx, radius * ny, radius * nz))
            uvs.append((u, v))
            normals.append((nx, ny, nz))

    ring = slices + 1
    indices: list[int] = []
    for stack in range(stacks):
        for sl in range(slices):
            a = stack * ring + sl
            b = a + 1
            c = a + ring
            d = c + 1
            # Winding chosen so cross(p1 - p0, p2 - p0) aligns with outward normal.
            if stack != 0:
                indices.extend((a, b, c))
            if stack != stacks - 1:
                indices.extend((b, d, c))
    data = _pack_mesh(positions, uvs, normals, indices)
    assert len(data) == 17920
    return data


def _encode_png_rgba(width: int, height: int, rows: list[bytes]) -> bytes:
    assert len(rows) == height
    raw = bytearray()
    for row in rows:
        assert len(row) == width * 4
        raw.append(0)  # Filter type 0 (None)
        raw.extend(row)

    def chunk(chunk_type: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(chunk_type + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + chunk_type + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=9)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def build_white_png() -> bytes:
    return _encode_png_rgba(1, 1, [bytes((255, 255, 255, 255))])


def build_floor_grid_png() -> bytes:
    """64x64 subtle architectural checkerboard tile with crisp tile seams."""
    size = 64
    half = size // 2
    rows: list[bytes] = []
    for y in range(size):
        row = bytearray()
        for x in range(size):
            border = x in (0, half, size - 1) or y in (0, half, size - 1)
            if border:
                pixel = (182, 186, 192, 255)
            elif ((x // half) + (y // half)) % 2 == 0:
                pixel = (224, 226, 230, 255)
            else:
                pixel = (206, 210, 216, 255)
            row.extend(pixel)
        rows.append(bytes(row))
    return _encode_png_rgba(size, size, rows)


def _float_to_rgbe(r: float, g: float, b: float) -> tuple[int, int, int, int]:
    v = max(r, g, b)
    if v < 1e-32:
        return (0, 0, 0, 0)
    mantissa, exp = math.frexp(v)
    scale = mantissa * 256.0 / v
    return (
        min(255, max(0, int(r * scale))),
        min(255, max(0, int(g * scale))),
        min(255, max(0, int(b * scale))),
        min(255, max(0, exp + 128)),
    )


def build_studio_sky_hdr() -> bytes:
    """Deterministic 256x128 Radiance .hdr studio sky dome with >10.0 HDR key light."""
    width = 256
    height = 128
    header = f"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {height} +X {width}\n".encode("ascii")
    out = bytearray(header)
    sun_x, sun_y, sun_z = 0.48, 0.72, 0.50
    sun_len = math.sqrt(sun_x * sun_x + sun_y * sun_y + sun_z * sun_z)
    sun_x /= sun_len
    sun_y /= sun_len
    sun_z /= sun_len
    rim_x, rim_y, rim_z = -0.65, 0.42, -0.63
    rim_len = math.sqrt(rim_x * rim_x + rim_y * rim_y + rim_z * rim_z)
    rim_x /= rim_len
    rim_y /= rim_len
    rim_z /= rim_len

    for y in range(height):
        v = (y + 0.5) / height
        theta = v * math.pi
        sin_t = math.sin(theta)
        cos_t = math.cos(theta)
        for x in range(width):
            u = (x + 0.5) / width
            phi = (u - 0.5) * 2.0 * math.pi
            dx = sin_t * math.cos(phi)
            dy = cos_t
            dz = sin_t * math.sin(phi)

            if dy >= 0.0:
                t = math.pow(dy, 0.55)
                r = 0.62 * (1.0 - t) + 0.20 * t
                g = 0.66 * (1.0 - t) + 0.38 * t
                b = 0.74 * (1.0 - t) + 0.78 * t
            else:
                t = min(1.0, -dy)
                r = 0.34 * (1.0 - t) + 0.09 * t
                g = 0.34 * (1.0 - t) + 0.09 * t
                b = 0.36 * (1.0 - t) + 0.10 * t

            # Primary HDR studio softbox / sun peak (>10.0 linear radiance).
            sun_dot = max(0.0, dx * sun_x + dy * sun_y + dz * sun_z)
            if sun_dot > 0.96:
                disk = (sun_dot - 0.96) / 0.04
                disk_glow = disk * disk
                r += 16.0 * disk_glow
                g += 14.5 * disk_glow
                b += 12.0 * disk_glow
            halo = math.pow(sun_dot, 16.0)
            r += 1.6 * halo
            g += 1.45 * halo
            b += 1.2 * halo

            # Secondary cool rim fill softbox.
            rim_dot = max(0.0, dx * rim_x + dy * rim_y + dz * rim_z)
            rim = math.pow(rim_dot, 24.0)
            r += 2.2 * rim
            g += 3.0 * rim
            b += 4.2 * rim

            out.extend(_float_to_rgbe(r, g, b))
    return bytes(out)


def generate_all(output_dir: Path) -> None:
    output_dir.mkdir(parents=True, exist_ok=True)
    artifacts = {
        "unit_box.bin": build_unit_box(),
        "unit_sphere.bin": build_unit_sphere(),
        "white.png": build_white_png(),
        "floor_grid.png": build_floor_grid_png(),
        "studio_sky.hdr": build_studio_sky_hdr(),
    }
    for name, payload in artifacts.items():
        (output_dir / name).write_bytes(payload)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, required=True, help="Target assets directory")
    args = parser.parse_args()
    generate_all(args.output_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
