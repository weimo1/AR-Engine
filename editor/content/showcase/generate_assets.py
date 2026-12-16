"""Deterministically generate procedural HDR skies, PBR textures, and glTF 2.0 meshes for the
AR Engine Showcase scene.

All generated assets are 100% original procedural math (no third-party copyrighted files or
network downloads) and deployed into the build output directory by CMake.
"""

from __future__ import annotations

import argparse
import json
import math
import struct
import zlib
from pathlib import Path


# ---------------------------------------------------------------------------
# Deterministic noise helpers (pure stdlib, fast enough for build-time gen)
# ---------------------------------------------------------------------------
def _hash2(ix: int, iy: int) -> float:
    n = (ix * 374761393 + iy * 668265263) & 0xFFFFFFFF
    n = ((n ^ (n >> 13)) * 1274126177) & 0xFFFFFFFF
    return ((n ^ (n >> 16)) & 0xFFFFFF) / 16777216.0


def _value_noise2(x: float, y: float) -> float:
    ix = math.floor(x)
    iy = math.floor(y)
    fx = x - ix
    fy = y - iy
    ux = fx * fx * (3.0 - 2.0 * fx)
    uy = fy * fy * (3.0 - 2.0 * fy)
    a = _hash2(ix, iy)
    b = _hash2(ix + 1, iy)
    c = _hash2(ix, iy + 1)
    d = _hash2(ix + 1, iy + 1)
    return (a + (b - a) * ux) * (1.0 - uy) + (c + (d - c) * ux) * uy


def _fbm2(x: float, y: float, octaves: int = 4) -> float:
    val = 0.0
    amp = 0.5
    freq = 1.0
    for _ in range(octaves):
        val += amp * _value_noise2(x * freq, y * freq)
        freq *= 2.03
        amp *= 0.5
    return val


def _clamp(v: float, lo: float, hi: float) -> float:
    return lo if v < lo else (hi if v > hi else v)


def _lerp(a: float, b: float, t: float) -> float:
    return a + (b - a) * t


def _lerp3(
    a: tuple[float, float, float], b: tuple[float, float, float], t: float
) -> tuple[float, float, float]:
    return (a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t)


def _normalize3(x: float, y: float, z: float) -> tuple[float, float, float]:
    length = math.sqrt(x * x + y * y + z * z)
    if length < 1e-8:
        return (0.0, 1.0, 0.0)
    inv = 1.0 / length
    return (x * inv, y * inv, z * inv)


# ---------------------------------------------------------------------------
# PNG & Radiance RGBE (.hdr) encoders
# ---------------------------------------------------------------------------
def _encode_png_rgba(width: int, height: int, rows: list[bytes]) -> bytes:
    raw = bytearray()
    for row in rows:
        raw.append(0)
        raw.extend(row)

    def chunk(ctype: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + ctype + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(bytes(raw), level=6))
        + chunk(b"IEND", b"")
    )


def _rgbe_bytes(r: float, g: float, b: float) -> tuple[int, int, int, int]:
    r = max(0.0, r)
    g = max(0.0, g)
    b = max(0.0, b)
    v = max(r, g, b)
    if v < 1e-32:
        return (0, 0, 0, 0)
    m, e = math.frexp(v)
    scale = (m * 256.0) / v
    return (
        min(255, int(r * scale)),
        min(255, int(g * scale)),
        min(255, int(b * scale)),
        min(255, max(0, e + 128)),
    )


def _write_hdr(path: Path, width: int, height: int, eval_dir) -> None:
    header = (
        f"#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y {height} +X {width}\n".encode("ascii")
    )
    body = bytearray(width * height * 4)
    off = 0
    for y in range(height):
        v = (y + 0.5) / height
        phi = v * math.pi  # 0 = +Y zenith, pi = -Y nadir
        sin_phi = math.sin(phi)
        cos_phi = math.cos(phi)
        for x in range(width):
            u = (x + 0.5) / width
            theta = (u - 0.5) * 2.0 * math.pi
            dx = sin_phi * math.cos(theta)
            dy = cos_phi
            dz = sin_phi * math.sin(theta)
            r, g, b = eval_dir(dx, dy, dz, theta)
            rb, gb, bb, eb = _rgbe_bytes(r, g, b)
            body[off] = rb
            body[off + 1] = gb
            body[off + 2] = bb
            body[off + 3] = eb
            off += 4
    path.write_bytes(header + bytes(body))


# ---------------------------------------------------------------------------
# Procedural LearnOpenGL-inspired HDR Skyboxes
# ---------------------------------------------------------------------------
def build_sky_lake_mountains(path: Path, width: int = 384, height: int = 192) -> None:
    """LearnOpenGL-style crisp blue sky, fluffy cumulus clouds, distant snow mountains, and lake."""
    sun_dir = _normalize3(0.55, 0.42, -0.72)

    def eval_sky_above(dx: float, dy: float, dz: float, theta: float) -> tuple[float, float, float]:
        elev = _clamp(dy, 0.0, 1.0)
        # Rayleigh blue sky gradient
        zenith = (0.14, 0.38, 0.88)
        horizon = (0.72, 0.87, 1.02)
        col = _lerp3(horizon, zenith, pow(elev, 0.55))

        # Sun disk + atmospheric Mie glow
        sun_dot = max(0.0, dx * sun_dir[0] + dy * sun_dir[1] + dz * sun_dir[2])
        mie = pow(sun_dot, 8.0) * 0.55 + pow(sun_dot, 64.0) * 2.4
        disk = 26.0 if sun_dot > 0.9992 else (pow(sun_dot, 512.0) * 14.0)
        col = (
            col[0] + (1.00 * mie + 1.05 * disk),
            col[1] + (0.92 * mie + 0.96 * disk),
            col[2] + (0.78 * mie + 0.82 * disk),
        )

        # Cumulus cloud layer projected onto sky dome
        if dy > 0.04:
            inv_h = 1.0 / (dy + 0.14)
            cx = dx * inv_h * 1.45 + 3.1
            cz = dz * inv_h * 1.45 - 1.7
            n = _fbm2(cx, cz, 4)
            density = _clamp((n - 0.50) * 3.1, 0.0, 1.0) * _clamp((dy - 0.04) * 5.0, 0.0, 1.0)
            density *= 1.0 - 0.35 * elev
            if density > 0.001:
                sun_lit = 0.65 + 0.55 * pow(sun_dot, 2.0)
                cloud_bright = (1.35 * sun_lit, 1.33 * sun_lit, 1.30 * sun_lit)
                cloud_shade = (0.48, 0.56, 0.70)
                cloud_col = _lerp3(cloud_shade, cloud_bright, _clamp(n * 1.35 - 0.15, 0.0, 1.0))
                col = _lerp3(col, cloud_col, density * 0.92)

        # Distant mountain silhouettes with snow caps & atmospheric perspective
        ridge_far = (
            0.035
            + 0.075 * _fbm2(math.cos(theta) * 2.6 + 5.0, math.sin(theta) * 2.6 + 2.0, 4)
            + 0.030 * abs(math.sin(theta * 3.0 + 0.7))
        )
        if dy < ridge_far:
            snow_line = ridge_far - 0.022
            rock = (0.14, 0.18, 0.25)
            snow = (0.85, 0.90, 0.98)
            mcol = _lerp3(rock, snow, _clamp((dy - snow_line) / 0.018, 0.0, 1.0))
            # Atmospheric haze towards horizon
            haze = _clamp(1.0 - dy / max(ridge_far, 1e-4), 0.0, 1.0) * 0.45
            col = _lerp3(mcol, (0.62, 0.78, 0.95), haze)
        return col

    def eval_dir(dx: float, dy: float, dz: float, theta: float) -> tuple[float, float, float]:
        if dy >= 0.0:
            return eval_sky_above(dx, dy, dz, theta)
        # Lake water reflection of the upper hemisphere with subtle ripple tint
        ripple = (_value_noise2(dx * 18.0 + 1.2, dz * 18.0 - 0.7) - 0.5) * 0.025
        refl = eval_sky_above(dx, max(0.002, -dy + ripple), dz, theta)
        fresnel = _clamp(0.28 + 0.62 * pow(1.0 - min(1.0, -dy), 3.0), 0.28, 0.92)
        water_deep = (0.04, 0.11, 0.19)
        return _lerp3(water_deep, (refl[0] * 0.82, refl[1] * 0.88, refl[2] * 0.94), fresnel)

    _write_hdr(path, width, height, eval_dir)


def build_sky_golden_sunset(path: Path, width: int = 384, height: int = 192) -> None:
    """Warm golden-hour sunset over ocean for dramatic HDR Bloom & warm IBL."""
    sun_dir = _normalize3(0.75, 0.14, -0.64)

    def eval_above(dx: float, dy: float, dz: float, theta: float) -> tuple[float, float, float]:
        elev = _clamp(dy, 0.0, 1.0)
        zenith = (0.07, 0.12, 0.30)
        mid = (0.62, 0.26, 0.34)
        horizon = (1.45, 0.62, 0.24)
        if elev < 0.28:
            col = _lerp3(horizon, mid, elev / 0.28)
        else:
            col = _lerp3(mid, zenith, (elev - 0.28) / 0.72)

        sun_dot = max(0.0, dx * sun_dir[0] + dy * sun_dir[1] + dz * sun_dir[2])
        glow = pow(sun_dot, 6.0) * 1.1 + pow(sun_dot, 48.0) * 3.8
        disk = 32.0 if sun_dot > 0.9990 else (pow(sun_dot, 384.0) * 16.0)
        col = (
            col[0] + 1.25 * glow + 1.30 * disk,
            col[1] + 0.68 * glow + 0.88 * disk,
            col[2] + 0.24 * glow + 0.38 * disk,
        )

        if dy > 0.03:
            inv_h = 1.0 / (dy + 0.16)
            n = _fbm2(dx * inv_h * 1.6 - 2.4, dz * inv_h * 1.6 + 4.2, 4)
            dens = _clamp((n - 0.52) * 3.0, 0.0, 1.0) * _clamp((dy - 0.03) * 6.0, 0.0, 1.0)
            if dens > 0.001:
                rim = pow(sun_dot, 3.0)
                c_col = _lerp3((0.28, 0.16, 0.26), (2.10, 0.95, 0.42), _clamp(0.25 + rim * 0.95, 0.0, 1.0))
                col = _lerp3(col, c_col, dens * 0.85)
        return col

    def eval_dir(dx: float, dy: float, dz: float, theta: float) -> tuple[float, float, float]:
        if dy >= 0.0:
            return eval_above(dx, dy, dz, theta)
        wave = (_value_noise2(dx * 24.0, dz * 24.0) - 0.5) * 0.035
        refl = eval_above(dx, max(0.002, -dy + wave), dz, theta)
        fresnel = _clamp(0.25 + 0.68 * pow(1.0 - min(1.0, -dy), 3.0), 0.25, 0.93)
        ocean = (0.03, 0.05, 0.09)
        return _lerp3(ocean, (refl[0] * 0.88, refl[1] * 0.82, refl[2] * 0.78), fresnel)

    _write_hdr(path, width, height, eval_dir)


# ---------------------------------------------------------------------------
# Procedural PBR Textures (Albedo + Tangent-Space Normal)
# ---------------------------------------------------------------------------
def _height_to_normal_png(heights: list[list[float]], strength: float) -> bytes:
    h = len(heights)
    w = len(heights[0])
    rows: list[bytes] = []
    for y in range(h):
        row = bytearray(w * 4)
        ym = (y - 1) % h
        yp = (y + 1) % h
        for x in range(w):
            xm = (x - 1) % w
            xp = (x + 1) % w
            dx = (heights[y][xp] - heights[y][xm]) * strength
            dy = (heights[yp][x] - heights[ym][x]) * strength
            nx, ny, nz = _normalize3(-dx, -dy, 1.0)
            off = x * 4
            row[off] = int(_clamp((nx * 0.5 + 0.5) * 255.0, 0.0, 255.0))
            row[off + 1] = int(_clamp((ny * 0.5 + 0.5) * 255.0, 0.0, 255.0))
            row[off + 2] = int(_clamp((nz * 0.5 + 0.5) * 255.0, 0.0, 255.0))
            row[off + 3] = 255
        rows.append(bytes(row))
    return _encode_png_rgba(w, h, rows)


def build_marble_textures(out_dir: Path, size: int = 256) -> None:
    albedo_rows: list[bytes] = []
    heights: list[list[float]] = []
    tiles = 4
    tile_px = size // tiles
    for y in range(size):
        row = bytearray(size * 4)
        hrow: list[float] = []
        ty = y % tile_px
        tile_row = y // tile_px
        for x in range(size):
            tx = (x + (tile_px // 2 if (tile_row % 2 == 1) else 0)) % tile_px
            grout = (tx < 3) or (ty < 3) or (tx >= tile_px - 2) or (ty >= tile_px - 2)
            u = x / size
            v = y / size
            vein_n = _fbm2(u * 8.0 + 1.5, v * 8.0 - 0.7, 4)
            vein = abs(math.sin((u * 3.0 + v * 2.0 + vein_n * 1.8) * math.pi))
            vein = pow(vein, 0.35)
            base_r = _lerp(156.0, 226.0, vein)
            base_g = _lerp(150.0, 218.0, vein)
            base_b = _lerp(142.0, 206.0, vein)
            if grout:
                base_r *= 0.48
                base_g *= 0.48
                base_b *= 0.50
                hval = 0.15
            else:
                hval = 0.85 + 0.10 * vein_n
            off = x * 4
            row[off] = int(_clamp(base_r, 0.0, 255.0))
            row[off + 1] = int(_clamp(base_g, 0.0, 255.0))
            row[off + 2] = int(_clamp(base_b, 0.0, 255.0))
            row[off + 3] = 255
            hrow.append(hval)
        albedo_rows.append(bytes(row))
        heights.append(hrow)
    (out_dir / "marble_albedo.png").write_bytes(_encode_png_rgba(size, size, albedo_rows))
    (out_dir / "marble_normal.png").write_bytes(_height_to_normal_png(heights, 2.8))


def build_stone_textures(out_dir: Path, size: int = 256) -> None:
    albedo_rows: list[bytes] = []
    heights: list[list[float]] = []
    for y in range(size):
        row = bytearray(size * 4)
        hrow: list[float] = []
        v = y / size
        for x in range(size):
            u = x / size
            grain = _fbm2(u * 14.0 + 7.1, v * 14.0 + 3.4, 4)
            flute = 0.5 + 0.5 * math.cos(u * 16.0 * 2.0 * math.pi)
            shade = 0.72 + 0.22 * grain + 0.08 * flute
            off = x * 4
            row[off] = int(_clamp(216.0 * shade, 0.0, 255.0))
            row[off + 1] = int(_clamp(206.0 * shade, 0.0, 255.0))
            row[off + 2] = int(_clamp(188.0 * shade, 0.0, 255.0))
            row[off + 3] = 255
            hrow.append(grain * 0.45 + flute * 0.55)
        albedo_rows.append(bytes(row))
        heights.append(hrow)
    (out_dir / "stone_albedo.png").write_bytes(_encode_png_rgba(size, size, albedo_rows))
    (out_dir / "stone_normal.png").write_bytes(_height_to_normal_png(heights, 3.2))


def build_wood_textures(out_dir: Path, size: int = 256) -> None:
    albedo_rows: list[bytes] = []
    heights: list[list[float]] = []
    for y in range(size):
        row = bytearray(size * 4)
        hrow: list[float] = []
        v = y / size
        plank_seam = (y % 64) < 3
        for x in range(size):
            u = x / size
            n = _fbm2(u * 4.0 + 2.0, v * 20.0 + 5.0, 3)
            ring = 0.5 + 0.5 * math.sin((v * 18.0 + n * 4.5) * math.pi)
            r = _lerp(92.0, 158.0, ring)
            g = _lerp(56.0, 102.0, ring)
            b = _lerp(34.0, 62.0, ring)
            if plank_seam:
                r *= 0.42
                g *= 0.42
                b *= 0.42
                hval = 0.1
            else:
                hval = 0.75 + 0.2 * ring
            off = x * 4
            row[off] = int(_clamp(r, 0.0, 255.0))
            row[off + 1] = int(_clamp(g, 0.0, 255.0))
            row[off + 2] = int(_clamp(b, 0.0, 255.0))
            row[off + 3] = 255
            hrow.append(hval)
        albedo_rows.append(bytes(row))
        heights.append(hrow)
    (out_dir / "wood_albedo.png").write_bytes(_encode_png_rgba(size, size, albedo_rows))
    (out_dir / "wood_normal.png").write_bytes(_height_to_normal_png(heights, 2.5))


def build_white_png(out_dir: Path) -> None:
    rows = [bytes([255, 255, 255, 255] * 4) for _ in range(4)]
    (out_dir / "white.png").write_bytes(_encode_png_rgba(4, 4, rows))


def build_lattice_textures(out_dir: Path, size: int = 256) -> None:
    """Procedural bronze filigree Alpha-Mask screen (crisp solid bars + open diamond/circle cutouts)."""
    albedo_rows: list[bytes] = []
    heights: list[list[float]] = []
    for y in range(size):
        row = bytearray(size * 4)
        hrow: list[float] = []
        v = (y + 0.5) / size
        for x in range(size):
            u = (x + 0.5) / size
            # Distance inside outer frame
            border = min(u, 1.0 - u, v, 1.0 - v)
            frame_sdf = 0.065 - border

            # Diagonal diamond lattice (4x4 repeats)
            du = (u * 4.0) % 1.0 - 0.5
            dv = (v * 4.0) % 1.0 - 0.5
            diag1 = abs(du + dv) * 0.70710678
            diag2 = abs(du - dv) * 0.70710678
            lattice_sdf = 0.075 - min(diag1, diag2)

            # Central ornamental medallion ring + cross
            cx = u - 0.5
            cy = v - 0.5
            rad = math.sqrt(cx * cx + cy * cy)
            ring_sdf = 0.042 - abs(rad - 0.24)
            inner_ring_sdf = 0.028 - abs(rad - 0.11)
            cross_sdf = (0.026 - min(abs(cx), abs(cy))) if rad < 0.24 else -1.0

            # Smooth signed-distance union (> 0 = solid bronze, < 0 = open cutout)
            sdf = max(frame_sdf, lattice_sdf, ring_sdf, inner_ring_sdf, cross_sdf)
            # Soft transition band so dragging Alpha Cutoff smoothly adjusts bar width & shadow holes
            alpha_f = _clamp(0.5 + sdf * 22.0, 0.0, 1.0)

            grain = _fbm2(u * 18.0 + 1.3, v * 18.0 - 2.1, 3)
            shade = 0.76 + 0.28 * grain
            # Warm architectural brushed bronze
            r = 212.0 * shade
            g = 166.0 * shade
            b = 98.0 * shade
            hval = _clamp(0.2 + alpha_f * 0.75 + 0.08 * grain, 0.0, 1.0)
            off = x * 4
            row[off] = int(_clamp(r, 0.0, 255.0))
            row[off + 1] = int(_clamp(g, 0.0, 255.0))
            row[off + 2] = int(_clamp(b, 0.0, 255.0))
            row[off + 3] = int(_clamp(alpha_f * 255.0, 0.0, 255.0))
            hrow.append(hval)
        albedo_rows.append(bytes(row))
        heights.append(hrow)
    (out_dir / "lattice_albedo.png").write_bytes(_encode_png_rgba(size, size, albedo_rows))
    (out_dir / "lattice_normal.png").write_bytes(_height_to_normal_png(heights, 2.6))


def build_frosted_glass_texture(out_dir: Path, size: int = 256) -> None:
    """Translucent architectural stained-glass texture with crisp frosted border and clear center."""
    rows: list[bytes] = []
    for y in range(size):
        row = bytearray(size * 4)
        v = (y + 0.5) / size
        for x in range(size):
            u = (x + 0.5) / size
            edge = min(u, 1.0 - u, v, 1.0 - v)
            # Frosted border rim around outer 7%, clear tinted glass inside with subtle diagonal bevel
            rim = _clamp((0.075 - edge) / 0.035, 0.0, 1.0)
            sheen = 0.5 + 0.5 * math.sin((u * 2.0 + v * 1.5) * math.pi)
            alpha_f = _lerp(0.36 + 0.07 * sheen, 0.78, rim)
            lum = _lerp(228.0 + 18.0 * sheen, 255.0, rim)
            off = x * 4
            row[off] = int(_clamp(lum, 0.0, 255.0))
            row[off + 1] = int(_clamp(lum, 0.0, 255.0))
            row[off + 2] = int(_clamp(lum, 0.0, 255.0))
            row[off + 3] = int(_clamp(alpha_f * 255.0, 0.0, 255.0))
        rows.append(bytes(row))
    (out_dir / "glass_frosted_albedo.png").write_bytes(_encode_png_rgba(size, size, rows))


# ---------------------------------------------------------------------------
# Procedural glTF 2.0 Mesh Builders
# ---------------------------------------------------------------------------
def _write_gltf_mesh(
    out_dir: Path,
    bin_name: str,
    gltf_name: str,
    positions: list[tuple[float, float, float]],
    uvs: list[tuple[float, float]],
    normals: list[tuple[float, float, float]],
    indices: list[int],
    material: dict,
    images: list[dict],
) -> None:
    vcount = len(positions)
    icount = len(indices)
    assert len(uvs) == vcount and len(normals) == vcount and icount % 3 == 0

    min_p = [min(p[i] for p in positions) for i in range(3)]
    max_p = [max(p[i] for p in positions) for i in range(3)]

    buf = bytearray()
    pos_off = 0
    for x, y, z in positions:
        buf.extend(struct.pack("<3f", x, y, z))
    pos_len = len(buf) - pos_off

    uv_off = len(buf)
    for u, v in uvs:
        buf.extend(struct.pack("<2f", u, v))
    uv_len = len(buf) - uv_off

    norm_off = len(buf)
    for nx, ny, nz in normals:
        nx, ny, nz = _normalize3(nx, ny, nz)
        buf.extend(struct.pack("<3f", nx, ny, nz))
    norm_len = len(buf) - norm_off

    idx_off = len(buf)
    use_u32 = vcount > 65535
    for idx in indices:
        buf.extend(struct.pack("<I" if use_u32 else "<H", idx))
    idx_len = len(buf) - idx_off
    while len(buf) % 4 != 0:
        buf.append(0)

    (out_dir / bin_name).write_bytes(bytes(buf))

    textures = [{"sampler": 0, "source": i} for i in range(len(images))]
    gltf = {
        "asset": {"version": "2.0", "generator": "AR Engine Showcase Generator"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0}],
        "samplers": [{"magFilter": 9729, "minFilter": 9987, "wrapS": 10497, "wrapT": 10497}],
        "images": images,
        "textures": textures,
        "materials": [material],
        "meshes": [
            {
                "primitives": [
                    {
                        "attributes": {"POSITION": 0, "TEXCOORD_0": 1, "NORMAL": 2},
                        "indices": 3,
                        "material": 0,
                    }
                ]
            }
        ],
        "buffers": [{"uri": bin_name, "byteLength": len(buf)}],
        "bufferViews": [
            {"buffer": 0, "byteOffset": pos_off, "byteLength": pos_len, "target": 34962},
            {"buffer": 0, "byteOffset": uv_off, "byteLength": uv_len, "target": 34962},
            {"buffer": 0, "byteOffset": norm_off, "byteLength": norm_len, "target": 34962},
            {"buffer": 0, "byteOffset": idx_off, "byteLength": idx_len, "target": 34963},
        ],
        "accessors": [
            {
                "bufferView": 0,
                "componentType": 5126,
                "count": vcount,
                "type": "VEC3",
                "min": min_p,
                "max": max_p,
            },
            {"bufferView": 1, "componentType": 5126, "count": vcount, "type": "VEC2"},
            {"bufferView": 2, "componentType": 5126, "count": vcount, "type": "VEC3"},
            {
                "bufferView": 3,
                "componentType": 5125 if use_u32 else 5123,
                "count": icount,
                "type": "SCALAR",
            },
        ],
    }
    if "extensions" in material and material["extensions"]:
        gltf["extensionsUsed"] = sorted(material["extensions"].keys())
    (out_dir / gltf_name).write_text(json.dumps(gltf, indent=2) + "\n", encoding="utf-8")


def _make_torus_knot(
    p: int = 2, q: int = 3, segs_u: int = 96, segs_v: int = 20, major: float = 0.55, tube: float = 0.16
):
    def curve(t: float) -> tuple[float, float, float]:
        r = major * (1.0 + 0.36 * math.cos(q * t))
        return (r * math.cos(p * t), major * 0.42 * math.sin(q * t), r * math.sin(p * t))

    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    normals: list[tuple[float, float, float]] = []
    indices: list[int] = []

    eps = 1e-4
    for i in range(segs_u + 1):
        u = i / segs_u
        t = u * 2.0 * math.pi
        c = curve(t)
        c_next = curve(t + eps)
        tx, ty, tz = _normalize3(c_next[0] - c[0], c_next[1] - c[1], c_next[2] - c[2])
        # Build Frenet-like orthonormal frame
        up = (0.0, 1.0, 0.0) if abs(ty) < 0.95 else (1.0, 0.0, 0.0)
        bx, by, bz = _normalize3(
            ty * up[2] - tz * up[1], tz * up[0] - tx * up[2], tx * up[1] - ty * up[0]
        )
        nx, ny, nz = _normalize3(
            by * tz - bz * ty, bz * tx - bx * tz, bx * ty - by * tx
        )
        for j in range(segs_v + 1):
            v = j / segs_v
            ang = v * 2.0 * math.pi
            ca = math.cos(ang)
            sa = math.sin(ang)
            rn = _normalize3(nx * ca + bx * sa, ny * ca + by * sa, nz * ca + bz * sa)
            positions.append((c[0] + rn[0] * tube, c[1] + rn[1] * tube, c[2] + rn[2] * tube))
            uvs.append((u * 6.0, v * 2.0))
            normals.append(rn)

    ring = segs_v + 1
    for i in range(segs_u):
        for j in range(segs_v):
            a = i * ring + j
            b = (i + 1) * ring + j
            c_idx = a + 1
            d = b + 1
            indices.extend((a, c_idx, b, b, c_idx, d))
    return positions, uvs, normals, indices


def _make_sphere(slices: int = 36, stacks: int = 24, radius: float = 0.5):
    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    normals: list[tuple[float, float, float]] = []
    indices: list[int] = []
    for st in range(stacks + 1):
        v = st / stacks
        phi = math.pi * v
        sp = math.sin(phi)
        cp = math.cos(phi)
        for sl in range(slices + 1):
            u = sl / slices
            th = 2.0 * math.pi * u
            nx, ny, nz = sp * math.cos(th), cp, sp * math.sin(th)
            positions.append((radius * nx, radius * ny, radius * nz))
            uvs.append((u, v))
            normals.append((nx, ny, nz))
    ring = slices + 1
    for st in range(stacks):
        for sl in range(slices):
            a = st * ring + sl
            b = a + 1
            c_idx = a + ring
            d = c_idx + 1
            if st != 0:
                indices.extend((a, b, c_idx))
            if st != stacks - 1:
                indices.extend((b, d, c_idx))
    return positions, uvs, normals, indices


def _make_cylinder(segs: int = 32, radius: float = 0.5, height: float = 1.0, uv_tile_u: float = 2.0, uv_tile_v: float = 1.0):
    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    normals: list[tuple[float, float, float]] = []
    indices: list[int] = []
    hh = height * 0.5

    # Side wall
    for i in range(segs + 1):
        u = i / segs
        ang = u * 2.0 * math.pi
        ca = math.cos(ang)
        sa = math.sin(ang)
        positions.append((radius * ca, -hh, radius * sa))
        uvs.append((u * uv_tile_u, 0.0))
        normals.append((ca, 0.0, sa))
        positions.append((radius * ca, hh, radius * sa))
        uvs.append((u * uv_tile_u, uv_tile_v))
        normals.append((ca, 0.0, sa))
    for i in range(segs):
        b0 = i * 2
        t0 = b0 + 1
        b1 = b0 + 2
        t1 = b0 + 3
        indices.extend((b0, t0, b1, b1, t0, t1))

    # Top cap (+Y)
    top_center = len(positions)
    positions.append((0.0, hh, 0.0))
    uvs.append((0.5, 0.5))
    normals.append((0.0, 1.0, 0.0))
    for i in range(segs + 1):
        ang = (i / segs) * 2.0 * math.pi
        ca = math.cos(ang)
        sa = math.sin(ang)
        positions.append((radius * ca, hh, radius * sa))
        uvs.append((0.5 + 0.5 * ca * uv_tile_u, 0.5 + 0.5 * sa * uv_tile_u))
        normals.append((0.0, 1.0, 0.0))
    for i in range(segs):
        indices.extend((top_center, top_center + 1 + i + 1, top_center + 1 + i))

    # Bottom cap (-Y)
    bot_center = len(positions)
    positions.append((0.0, -hh, 0.0))
    uvs.append((0.5, 0.5))
    normals.append((0.0, -1.0, 0.0))
    for i in range(segs + 1):
        ang = (i / segs) * 2.0 * math.pi
        ca = math.cos(ang)
        sa = math.sin(ang)
        positions.append((radius * ca, -hh, radius * sa))
        uvs.append((0.5 + 0.5 * ca, 0.5 + 0.5 * sa))
        normals.append((0.0, -1.0, 0.0))
    for i in range(segs):
        indices.extend((bot_center, bot_center + 1 + i, bot_center + 1 + i + 1))

    return positions, uvs, normals, indices


def _make_box(uv_scale: float = 1.0):
    faces = [
        ((0.0, 0.0, 1.0), ((-0.5, -0.5, 0.5), (0.5, -0.5, 0.5), (0.5, 0.5, 0.5), (-0.5, 0.5, 0.5))),
        ((0.0, 0.0, -1.0), ((0.5, -0.5, -0.5), (-0.5, -0.5, -0.5), (-0.5, 0.5, -0.5), (0.5, 0.5, -0.5))),
        ((1.0, 0.0, 0.0), ((0.5, -0.5, 0.5), (0.5, -0.5, -0.5), (0.5, 0.5, -0.5), (0.5, 0.5, 0.5))),
        ((-1.0, 0.0, 0.0), ((-0.5, -0.5, -0.5), (-0.5, -0.5, 0.5), (-0.5, 0.5, 0.5), (-0.5, 0.5, -0.5))),
        ((0.0, 1.0, 0.0), ((-0.5, 0.5, 0.5), (0.5, 0.5, 0.5), (0.5, 0.5, -0.5), (-0.5, 0.5, -0.5))),
        ((0.0, -1.0, 0.0), ((-0.5, -0.5, -0.5), (0.5, -0.5, -0.5), (0.5, -0.5, 0.5), (-0.5, -0.5, 0.5))),
    ]
    quad_uvs = ((0.0, 0.0), (uv_scale, 0.0), (uv_scale, uv_scale), (0.0, uv_scale))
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
    return positions, uvs, normals, indices


def _make_crystal():
    """Elongated hexagonal bipyramid crystal for crisp emissive Bloom accents."""
    sides = 6
    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    normals: list[tuple[float, float, float]] = []
    indices: list[int] = []
    ring_pts = [
        (0.28 * math.cos(i * 2.0 * math.pi / sides), 0.0, 0.28 * math.sin(i * 2.0 * math.pi / sides))
        for i in range(sides)
    ]
    top = (0.0, 0.72, 0.0)
    bot = (0.0, -0.72, 0.0)

    def add_tri(p0, p1, p2):
        ux, uy, uz = p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]
        vx, vy, vz = p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]
        n = _normalize3(uy * vz - uz * vy, uz * vx - ux * vz, ux * vy - uy * vx)
        base = len(positions)
        positions.extend((p0, p1, p2))
        uvs.extend(((0.5, 1.0), (0.0, 0.0), (1.0, 0.0)))
        normals.extend((n, n, n))
        indices.extend((base, base + 1, base + 2))

    for i in range(sides):
        p_cur = ring_pts[i]
        p_nxt = ring_pts[(i + 1) % sides]
        add_tri(top, p_nxt, p_cur)
        add_tri(bot, p_cur, p_nxt)
    return positions, uvs, normals, indices


def _make_panel(width: float = 1.0, height: float = 1.0):
    """Centered vertical quad facing +Z for double-sided stained glass and Alpha Mask screens."""
    hw = width * 0.5
    hh = height * 0.5
    positions = [(-hw, -hh, 0.0), (hw, -hh, 0.0), (hw, hh, 0.0), (-hw, hh, 0.0)]
    uvs = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)]
    normals = [(0.0, 0.0, 1.0)] * 4
    indices = [0, 1, 2, 0, 2, 3]
    return positions, uvs, normals, indices


def _make_open_cylinder(segs: int = 48, radius: float = 0.5, height: float = 1.0):
    """Open-ended smooth cylindrical glass wall for museum vitrines (no opaque caps)."""
    positions: list[tuple[float, float, float]] = []
    uvs: list[tuple[float, float]] = []
    normals: list[tuple[float, float, float]] = []
    indices: list[int] = []
    hh = height * 0.5
    for i in range(segs + 1):
        u = i / segs
        ang = u * 2.0 * math.pi
        ca = math.cos(ang)
        sa = math.sin(ang)
        positions.append((radius * ca, -hh, radius * sa))
        uvs.append((u, 0.0))
        normals.append((ca, 0.0, sa))
        positions.append((radius * ca, hh, radius * sa))
        uvs.append((u, 1.0))
        normals.append((ca, 0.0, sa))
    for i in range(segs):
        b0 = i * 2
        t0 = b0 + 1
        b1 = b0 + 2
        t1 = b0 + 3
        indices.extend((b0, t0, b1, b1, t0, t1))
    return positions, uvs, normals, indices


def generate_all(output_dir: Path) -> None:
    output_dir.mkdir(parents=True, exist_ok=True)

    # 1. Procedural secondary HDR Skybox (sky_lake_mountains.hdr is deployed from LearnOpenGL source)
    build_sky_golden_sunset(output_dir / "sky_golden_sunset.hdr")

    # 2. PBR Textures
    build_white_png(output_dir)
    build_marble_textures(output_dir)
    build_stone_textures(output_dir)
    build_wood_textures(output_dir)
    build_lattice_textures(output_dir)
    build_frosted_glass_texture(output_dir)

    # 3. Hero & Architectural glTF 2.0 Assets
    tk = _make_torus_knot()
    _write_gltf_mesh(
        output_dir,
        "torus_knot.bin",
        "hero_torus_knot.gltf",
        *tk,
        material={
            "name": "PolishedGold",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [0.96, 0.78, 0.34, 1.0],
                "metallicFactor": 1.0,
                "roughnessFactor": 0.14,
            },
        },
        images=[{"uri": "white.png"}],
    )

    floor_disc = _make_cylinder(segs=48, radius=0.5, height=1.0, uv_tile_u=5.0, uv_tile_v=1.0)
    _write_gltf_mesh(
        output_dir,
        "floor_disc.bin",
        "marble_floor.gltf",
        *floor_disc,
        material={
            "name": "MarbleTiles",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                "metallicFactor": 0.05,
                "roughnessFactor": 0.28,
            },
            "normalTexture": {"index": 1, "scale": 0.85},
        },
        images=[{"uri": "marble_albedo.png"}, {"uri": "marble_normal.png"}],
    )

    pedestal = _make_cylinder(segs=8, radius=0.5, height=1.0, uv_tile_u=2.0, uv_tile_v=1.0)
    _write_gltf_mesh(
        output_dir,
        "pedestal.bin",
        "pedestal.gltf",
        *pedestal,
        material={
            "name": "DarkGranite",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [0.22, 0.24, 0.28, 1.0],
                "metallicFactor": 0.15,
                "roughnessFactor": 0.32,
            },
            "normalTexture": {"index": 1, "scale": 0.45},
        },
        images=[{"uri": "stone_albedo.png"}, {"uri": "stone_normal.png"}],
    )

    column = _make_cylinder(segs=24, radius=0.5, height=1.0, uv_tile_u=1.0, uv_tile_v=2.0)
    _write_gltf_mesh(
        output_dir,
        "column.bin",
        "stone_column.gltf",
        *column,
        material={
            "name": "LimestoneColumn",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [0.95, 0.93, 0.88, 1.0],
                "metallicFactor": 0.0,
                "roughnessFactor": 0.72,
            },
            "normalTexture": {"index": 1, "scale": 1.0},
        },
        images=[{"uri": "stone_albedo.png"}, {"uri": "stone_normal.png"}],
    )

    beam = _make_box(uv_scale=2.0)
    _write_gltf_mesh(
        output_dir,
        "stone_beam.bin",
        "stone_beam.gltf",
        *beam,
        material={
            "name": "LimestoneBeam",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [0.90, 0.88, 0.84, 1.0],
                "metallicFactor": 0.0,
                "roughnessFactor": 0.78,
            },
            "normalTexture": {"index": 1, "scale": 0.75},
        },
        images=[{"uri": "stone_albedo.png"}, {"uri": "stone_normal.png"}],
    )

    crate = _make_box(uv_scale=1.0)
    _write_gltf_mesh(
        output_dir,
        "wood_crate.bin",
        "wood_crate.gltf",
        *crate,
        material={
            "name": "WalnutWood",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                "metallicFactor": 0.0,
                "roughnessFactor": 0.58,
            },
            "normalTexture": {"index": 1, "scale": 0.95},
        },
        images=[{"uri": "wood_albedo.png"}, {"uri": "wood_normal.png"}],
    )

    crystal = _make_crystal()
    _write_gltf_mesh(
        output_dir,
        "crystal.bin",
        "crystal_cyan.gltf",
        *crystal,
        material={
            "name": "CyanCrystal",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [0.35, 0.92, 1.0, 1.0],
                "metallicFactor": 0.2,
                "roughnessFactor": 0.12,
            },
            "emissiveFactor": [0.10, 0.67, 1.0],
            "extensions": {
                "KHR_materials_emissive_strength": {
                    "emissiveStrength": 3.6,
                }
            },
        },
        images=[{"uri": "white.png"}],
    )
    _write_gltf_mesh(
        output_dir,
        "crystal.bin",
        "crystal_amber.gltf",
        *crystal,
        material={
            "name": "AmberCrystal",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [1.0, 0.72, 0.25, 1.0],
                "metallicFactor": 0.2,
                "roughnessFactor": 0.12,
            },
            "emissiveFactor": [1.0, 0.49, 0.10],
            "extensions": {
                "KHR_materials_emissive_strength": {
                    "emissiveStrength": 3.6,
                }
            },
        },
        images=[{"uri": "white.png"}],
    )

    # 4. Curated PBR Material Spheres
    sphere = _make_sphere()
    sphere_specs = [
        ("mat_chrome.gltf", "Chrome", [0.95, 0.96, 0.98, 1.0], 1.0, 0.06),
        ("mat_copper.gltf", "BrushedCopper", [0.95, 0.62, 0.48, 1.0], 1.0, 0.26),
        ("mat_gold.gltf", "BrushedGold", [0.98, 0.80, 0.36, 1.0], 1.0, 0.34),
        ("mat_ceramic_red.gltf", "RedCeramic", [0.78, 0.12, 0.14, 1.0], 0.0, 0.15),
        ("mat_jade.gltf", "EmeraldJade", [0.14, 0.56, 0.42, 1.0], 0.0, 0.24),
        ("mat_obsidian.gltf", "Obsidian", [0.06, 0.07, 0.09, 1.0], 0.15, 0.10),
    ]
    for gltf_name, mat_name, color, metallic, roughness in sphere_specs:
        _write_gltf_mesh(
            output_dir,
            "sphere_hi.bin",
            gltf_name,
            *sphere,
            material={
                "name": mat_name,
                "pbrMetallicRoughness": {
                    "baseColorTexture": {"index": 0},
                    "baseColorFactor": color,
                    "metallicFactor": metallic,
                    "roughnessFactor": roughness,
                },
            },
            images=[{"uri": "white.png"}],
        )

    # 5. E1b Alpha Mask Cutout Screen & Translucent Blend Glass Assets
    panel = _make_panel()
    _write_gltf_mesh(
        output_dir,
        "panel.bin",
        "lattice_screen.gltf",
        *panel,
        material={
            "name": "BronzeFiligreeLattice",
            "alphaMode": "MASK",
            "alphaCutoff": 0.5,
            "doubleSided": True,
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                "metallicFactor": 0.82,
                "roughnessFactor": 0.28,
            },
            "normalTexture": {"index": 1, "scale": 0.85},
        },
        images=[{"uri": "lattice_albedo.png"}, {"uri": "lattice_normal.png"}],
    )

    glass_panel_specs = [
        ("glass_panel_cyan.gltf", "StainedGlassCyan", [0.22, 0.82, 1.0, 0.92], [0.02, 0.08, 0.12]),
        (
            "glass_panel_magenta.gltf",
            "StainedGlassMagenta",
            [1.0, 0.28, 0.58, 0.92],
            [0.10, 0.02, 0.06],
        ),
        (
            "glass_panel_amber.gltf",
            "StainedGlassAmber",
            [1.0, 0.74, 0.22, 0.88],
            [0.10, 0.06, 0.01],
        ),
    ]
    for gltf_name, mat_name, color, emissive in glass_panel_specs:
        _write_gltf_mesh(
            output_dir,
            "panel.bin",
            gltf_name,
            *panel,
            material={
                "name": mat_name,
                "alphaMode": "BLEND",
                "doubleSided": True,
                "pbrMetallicRoughness": {
                    "baseColorTexture": {"index": 0},
                    "baseColorFactor": color,
                    "metallicFactor": 0.05,
                    "roughnessFactor": 0.06,
                },
                "emissiveFactor": emissive,
            },
            images=[{"uri": "glass_frosted_albedo.png"}],
        )

    glass_orb_specs = [
        ("glass_orb_aqua.gltf", "AquaCrystalGlass", [0.26, 0.88, 0.98, 0.34], [0.01, 0.05, 0.07]),
        ("glass_orb_rose.gltf", "RoseCrystalGlass", [1.0, 0.36, 0.56, 0.38], [0.06, 0.01, 0.03]),
    ]
    for gltf_name, mat_name, color, emissive in glass_orb_specs:
        _write_gltf_mesh(
            output_dir,
            "sphere_hi.bin",
            gltf_name,
            *sphere,
            material={
                "name": mat_name,
                "alphaMode": "BLEND",
                "doubleSided": False,
                "pbrMetallicRoughness": {
                    "baseColorTexture": {"index": 0},
                    "baseColorFactor": color,
                    "metallicFactor": 0.04,
                    "roughnessFactor": 0.05,
                },
                "emissiveFactor": emissive,
            },
            images=[{"uri": "white.png"}],
        )

    glass_cyl = _make_open_cylinder()
    _write_gltf_mesh(
        output_dir,
        "glass_cylinder.bin",
        "glass_cylinder_emerald.gltf",
        *glass_cyl,
        material={
            "name": "EmeraldGlassVitrine",
            "alphaMode": "BLEND",
            "doubleSided": True,
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "baseColorFactor": [0.20, 0.88, 0.68, 0.28],
                "metallicFactor": 0.05,
                "roughnessFactor": 0.06,
            },
            "emissiveFactor": [0.01, 0.04, 0.03],
        },
        images=[{"uri": "glass_frosted_albedo.png"}],
    )


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate AR Engine Showcase binary/glTF assets")
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    generate_all(args.output_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
