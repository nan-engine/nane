"""Exercise the native Hi-Z test with a generated, alpha-tested foliage mesh."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def leaves(root, profile):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    size = 32
    pixels = bytearray()
    for y in range(size):
        pixels.append(0)
        for x in range(size):
            inside = abs(2*x-31) + .75*abs(2*y-31) < 27 or abs(2*x-31) < 2
            pixels.extend((60, 225, 50, 255 if inside else 0))
    (root / "leaf.png").write_bytes(
        b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">2I5B", size, size, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))

    # Keep the same silhouette, UVs and alpha edges in both modes. In the
    # 9.6M stress case the tiny triangles can vary a pixel even across
    # identical frustum-only draws. Use larger triangles for exact RGB checks.
    columns, rows = (20, 10) if profile else (10, 5)
    vertices, indices = bytearray(), []
    for y in range(rows + 1):
        for x in range(columns + 1):
            u, v = x/columns, y/rows
            vertices.extend(struct.pack("<12f", 2*u-1, 2*v-1, 1-abs(2*u-1),
                                        0, 0, 1, u, v, 1, 0, 0, 1))
            if x < columns and y < rows:
                i = (columns + 1)*y + x
                j = i + columns + 1
                indices.extend((i, i+1, j, j, i+1, j+1))
    count = len(indices)
    header = struct.pack("<8sIIQQIIQQII", b"VCRMESH", 1, 48, len(vertices)//48, count, 1, 0, 0, count, 0, 0)
    (root / "leaf.nanemesh").write_bytes(header + vertices + struct.pack(f"<{count}I", *indices))

    def asset(name, **fields):
        (root / name).write_text(json.dumps(dict(schema="nane.asset", version=1, name="leaf", **fields)))

    mat, tex = "leaf.nanematerial.json", "leaf.nanetexture.json"
    asset(tex, kind="texture", source="leaf.png", decode="deferred", usage="base_color", color_space="srgb")
    asset(mat, kind="material", textures=dict(base_color=tex), alpha_mode="mask", alpha_cutoff=.5,
          double_sided=True, pbr=dict(model="subsurface", subsurface_profile="foliage", subsurface_strength=.5,
                                      base_color=[1, 1, 1, 1], roughness=.8, metallic=0, ambient_occlusion=1))
    asset("leaf.naneasset.json", kind="model", vegetation=True, mesh="leaf.nanemesh", generate_lods=False,
          geometry=dict(vertex_count=len(vertices)//48, index_count=count, vertex_stride=48,
                        index_type="uint32", primitive="triangles"), materials=[mat],
          submeshes=[dict(name="leaf", first_index=0, index_count=count, material_index=0, material=mat)])


if __name__ == "__main__":
    exe = Path(sys.argv[1]).resolve(strict=True)
    env = dict(os.environ, VK_LAYER_ENABLES="VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT")
    with tempfile.TemporaryDirectory(prefix="nane-hiz-") as tmp:
        leaves(Path(tmp), "--profile" in sys.argv[2:])
        result = subprocess.run([exe, "--foliage", *sys.argv[2:]], env=env, cwd=tmp,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        print(result.stdout)
        result.check_returncode()
        if any(key in result.stdout for key in ("VUID-", "SYNC-HAZARD", "Validation Error")):
            raise RuntimeError("Vulkan validation failed")
