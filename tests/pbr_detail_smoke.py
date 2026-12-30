"""Windows. Check real Dev V2 editor and runtime shading on a rotated UV chart."""
import base64
import json
import math
import os
from pathlib import Path
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib

from dev_reload_smoke import node
from editor_agents_smoke import host, rpc, SCRIPTS

MATERIAL = "sample/materials/panel.nanematerial.json"
MODEL = "sample/panel.naneasset.json"


def make_project(root, cooker):
    assets = root / "assets"
    for d in ("sample/materials", "sample/textures", "scenes", "config"):
        (assets / d).mkdir(parents=True)
    scene = "scenes/test.json"
    (root / "project.naneproject.json").write_text(json.dumps(dict(
        format="nane_project", version=2, name="Detail", storage=dict(mode="dev"), startup_scene=scene)))
    (root / "pack_rules.json").write_text('{"version":1,"native_access":"vfs","chunks":[]}')
    # The runtime follows a physical player. Support the spawn to prevent
    # falling between captures and aim the unobstructed view at the chart center.
    pad = node("ground")
    pad["transform"].update(translation=[0, 0, 7], scale=[1, 1, 1])
    slots = {
        "nane.player.disable_default_cube": dict(type="bool", value=True),
        "nane.ui.crosshair": dict(type="bool", value=False),
        "nane.ui.hud": dict(type="bool", value=False),
        "nane.camera.target_height": dict(type="float", value=2.0),
        "nane.camera.max_pitch": dict(type="float", value=0.0),
        "nane.camera.default_pitch": dict(type="float", value=0.0),
    }
    (assets / "config/bindings.json").write_text(json.dumps(dict(version=1, slots=slots)))
    rows = [node("environment"), node("directional_light"), node("model", asset_path=MODEL), pad]
    for row in rows:
        row["uuid"] = str(uuid.uuid4())
    (assets / scene).write_text(json.dumps(dict(format="nane_scene", version=1, nodes=rows)))
    common = dict(schema="nane.asset", version=1, name="panel")
    # U along world Y, V along -X. The runtime flips the sampled V coordinate.
    mesh = struct.pack("<8sIIQQIIQQII", b"VCRMESH", 1, 48, 4, 6, 1, 0, 0, 6, 0, 0)
    for x, y in ((0, 0), (1, 0), (0, 1), (1, 1)):
        mesh += struct.pack("<12f", 10*x-5, 10*y-3, 0, 0, 0, 1, y, 1-x, 0, 1, 0, 1)
    (assets / "sample/panel.nanemesh").write_bytes(mesh + struct.pack("<6I", 0, 1, 2, 2, 1, 3))
    mat = "materials/panel.nanematerial.json"
    (assets / MODEL).write_text(json.dumps(dict(
        **common, kind="model", mesh="panel.nanemesh", materials=[mat], generate_lods=False,
        geometry=dict(vertex_count=4, index_count=6, vertex_stride=48, index_type="uint32", primitive="triangles"),
        submeshes=[dict(name="face", first_index=0, index_count=6, material_index=0, material=mat)])))

    def texture(key, usage, pixel, size=32):
        name = f"textures/{key}.nanetexture.json"
        source = f"textures/{key}.rgba8"
        (assets / "sample" / name).write_text(json.dumps(dict(
            **common, kind="texture", usage=usage, color_space="linear", independent_channels=usage == "data",
            storage="rgba8", source=source, dimensions=[size, size])))
        data = bytearray()
        for j in range(size):
            for i in range(size):
                data.extend(pixel((i+.5)*math.tau/size, (j+.5)*math.tau/size))
        (assets / "sample" / source).write_bytes(data)
        return name

    detail = texture("detail", "data", lambda u, v: (128, 128, round(128+60*math.sin(u)+60*math.sin(v)), 128))
    baked = texture("baked", "data", lambda u, v: (128, 128, round(128+60*math.sin(4*u)+60*math.sin(9*v)), 128), 256)
    tilt = texture("tilt", "data", lambda u, v: (128, 204, 128, 128))
    flat = texture("neutral", "data", lambda u, v: (128, 128, 128, 128))
    rough = texture("rough", "data", lambda u, v: (128, 128, 128, 64 if math.sin(u) < 0 else 192))
    # Base (0.6,0,0.8) rotated by the detail normal (0,0.6,0.8).
    composed = texture("composed", "normal", lambda u, v: (189, 204, 209, 255))
    normal = texture("base", "normal", lambda u, v: (204, 128, 230, 255))
    height = texture("height", "displacement", lambda u, v: (0, 0, 0, 255))
    orm = texture("orm", "metallic_roughness", lambda u, v: (255, 210, 60, 255))
    base = dict(**common, kind="material", double_sided=True,
                textures=dict(normal=normal, metallic_roughness=orm, displacement=height),
                pbr=dict(base_color=[.4, .35, .25, 1], metallic=.5, roughness=.55, ambient_occlusion=1))

    def material(tile=None, repeats=(4, 9), center=None, reference=False):
        item = dict(base, textures=dict(base["textures"]))
        if reference:
            item["textures"]["normal"] = composed
        if tile:
            item["textures"]["detail"] = tile
            item["detail"] = dict(repeats_u=repeats[0], repeats_v=repeats[1], normal_strength=1,
                                  brightness_strength=1, roughness_strength=.7)
        if center is not None:
            item["spom"] = dict(enabled=True, displacement_scale=2.4, displacement_center=center)
        return item

    variants = dict(plain=material(), neutral=material(flat), tilt=material(tilt), composed=material(reference=True),
                    rough=material(rough), tiled=material(detail), minified=material(detail, (1024, 1024)),
                    shifted=material(detail, center=.5), anchored=material(detail, center=0),
                    baked=material(baked, (1, 1)))
    (assets / MATERIAL).write_text(json.dumps(variants["shifted"]))
    subprocess.run([cooker, "--migrate-storage", root, "--binary"], cwd=root, check=True)
    for d in ("sample", "scenes", "config"):
        (assets / d).rename(root / d)
    subprocess.run([cooker, "--check-asset-tree", root], cwd=root, check=True)
    return variants


def pixels(app):
    result = app.request("tools/call", {"name": "capture.screenshot", "arguments": {}})
    png = base64.b64decode(next(c["data"] for c in result["content"] if c["type"] == "image"))
    w, h = struct.unpack_from(">II", png, 16)
    chunks = bytearray()
    offset = 8
    while offset < len(png):
        n, kind = struct.unpack_from(">I4s", png, offset)
        if kind == b"IDAT":
            chunks.extend(png[offset+8:offset+8+n])
        offset += 12+n
    data = zlib.decompress(chunks)
    stride = 4*w+1
    assert len(data) == stride*h and not any(data[::stride])
    return [data[y*stride+1+4*(w//2-100):y*stride+1+4*(w//2+100):4] for y in range(h//2-80, h//2+80)]


def run(root, bin_dir):
    cooker = bin_dir / "nane_content_cooker.exe"
    variants = make_project(root, cooker)
    with host(bin_dir / "nane_editor.exe", root, shared=False) as app:
        result = app.tool("editor.material.get", dict(path=MATERIAL))["material"]
        assert result["detail"]["repeats_v"] == 9 and result["spom"]["active"], result
        assert result["detail_texture"] == variants["shifted"]["textures"]["detail"]
        app.tool("engine.quit")
    cli = [sys.executable, "-B", SCRIPTS / "vfs_mcp.py", "--project", root, "--cooker", cooker]
    with rpc(cli, root) as vfs, host(bin_dir / "nane.exe", root, shared=False) as app:
        # Compare the same lighting even if Dev reload times vary.
        gi = app.tool("debug.get_state")["render"]["lighting"]["voxel_gi"]
        app.tool("lighting.set", dict(hour=14.0, cycle=False, gi=gi))

        def capture(key):
            doc = variants[key]
            current = vfs.tool("vfs.read_json", dict(path=MATERIAL))
            saved = vfs.tool("vfs.write_json", dict(path=MATERIAL, expected=current["revision"], value=doc))
            deadline = time.monotonic()+50
            while time.monotonic() < deadline:
                state = app.tool("debug.get_state", {"model_draws": True})
                render = state["render"]
                if (state["storage"]["generation"] >= saved["generation"] and not render["assets_pending"]
                        and render["cpu_model_draws"] and render["spom"]["active_materials"] == int("spom" in doc)):
                    time.sleep(.35)
                    camera = app.tool("debug.get_state")["camera"]["position"]
                    assert math.dist(camera, (0, 2, 13)) < .001, (key, camera)
                    return pixels(app)
                time.sleep(.05)
            raise TimeoutError((key, state["storage"], render["spom"], render["cpu_model_draws"]))

        frames = {key: capture(key) for key in variants}
        # Height zero with midpoint .5 places the hit exactly 1.2 behind the
        # reference plane. Compare to physically moving the ordinary mesh there.
        path = "scenes/test.json"
        scene = vfs.tool("vfs.read_json", dict(path=path))
        model = next(n for n in scene["value"]["nodes"] if n["kind"] == "model")
        model["transform"]["translation"][2] = -1.2
        vfs.tool("vfs.write_json", dict(path=path, expected=scene["revision"], value=scene["value"]))
        frames["moved"] = capture("tiled")
        app.tool("engine.quit")

    def delta(a, b):
        return statistics.mean(abs(x-y) for left, right in zip(frames[a], frames[b]) for x, y in zip(left, right))

    # Moving a mesh also changes the sky coverage and automatic exposure.
    # Compare the spatial pattern independently of an overall tone shift.
    def correlation(a, b):
        return statistics.correlation(*(list(b"".join(frames[k])) for k in (a, b)))

    stats = {k: round(delta(k, "plain"), 3) for k in frames}
    print("Mean red-channel difference", stats, "RNM error", delta("tilt", "composed"),
          "UV error", delta("tiled", "baked"), "SPOM anchor error", delta("tiled", "anchored"),
          "hit shift", delta("shifted", "anchored"), "hit correlation with displaced and original plane",
          correlation("shifted", "moved"), correlation("shifted", "anchored"))
    assert stats["neutral"] < 2 and stats["minified"] < 2 and stats["tiled"] > 4
    assert delta("tiled", "baked") < .35*stats["tiled"]
    assert stats["tilt"] > 2 and delta("tilt", "composed") < .35*stats["tilt"]
    assert stats["rough"] > .2
    assert delta("tiled", "anchored") < 2 and delta("shifted", "anchored") > 2
    assert correlation("shifted", "moved") > .95
    assert correlation("shifted", "moved") > correlation("shifted", "anchored") + .08


if __name__ == "__main__":
    os.environ["VK_LAYER_ENABLES"] = "VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT"
    with tempfile.TemporaryDirectory(prefix="nane-detail-gpu-") as temp:
        run(Path(temp), Path(sys.argv[1]).resolve(strict=True))
