"""Windows Dev reload regression. Run with the path to a native nane.exe."""
import json
from pathlib import Path
import struct
import sys
import tempfile
import time

from editor_agents_smoke import host
from editor_material_programs import colors


def mesh(height):
    data = struct.pack("<8sIIQQIIQQII", b"VCRMESH", 1, 48, 4, 6, 1, 0, 0, 6, 0, 0)
    for x, y in [(-1, 0), (1, 0), (-1, height), (1, height)]:
        data += struct.pack("<12f", x, y, 0, 0, 0, 1, y, 0, 1, 0, 0, 1)
    return data + struct.pack("<6I", 0, 1, 2, 2, 1, 3)


def node(kind, x=0, **fields):
    transform = dict(translation=[x, 0, 0], rotation_degrees=[0, 0, 0],
                     scale=[30, 1, 30] if kind == "ground" else [1, 1, 1])
    return dict(name=f"{kind}{x}", kind=kind, parent=None, visible=True, expanded=True,
                color=[1, 1, 1, 1], transform=transform, **fields)


def run(exe, root):
    assets = root / "assets"
    (assets / "scenes").mkdir(parents=True)
    (root / "project.naneproject.json").write_text(json.dumps(dict(
        format="nane_project", name="Dev reload", version=2, storage=dict(mode="dev"),
        startup_scene="scenes/test.json")))
    common = dict(schema="nane.asset", version=1, name="panel")
    material = "panel.nanematerial.json"
    model = "panel.naneasset.json"
    geometry = dict(vertex_count=4, index_count=6, vertex_stride=48,
                    index_type="uint32", primitive="triangles")
    part = dict(name="face", first_index=0, index_count=6, material_index=0, material=material)
    (assets / model).write_text(json.dumps(dict(
        **common, kind="model", mesh="panel.nanemesh", materials=[material],
        submeshes=[part], geometry=geometry)))

    def set_color(color):
        (assets / material).write_text(json.dumps(dict(
            **common, kind="material", double_sided=True, textures={}, morph_y=1, morph_value=0,
            pbr=dict(base_color=color, metallic=0, roughness=.8, ambient_occlusion=1))))

    def scene(xs, center=model):
        nodes = [node("environment"), node("directional_light"), node("ground")]
        nodes.extend(node("model", x, asset_path=model if x else center) for x in xs)
        (assets / "scenes/test.json").write_text(json.dumps(dict(format="nane_scene", version=1, nodes=nodes)))

    (assets / "panel.nanemesh").write_bytes(mesh(2))
    set_color([1, .01, .01, 1])
    scene([0])
    with host(exe, root, shared=False) as client:
        def snapshot(xs, previous=0):
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                s = client.tool("debug.get_state", {"model_draws": True})
                generation = s["storage"]["generation"]
                r = s["render"]
                draws = r["cpu_model_draws"]
                if (generation > previous and not r["assets_pending"] and
                        sorted(d["node"] for d in draws) == sorted(f"model{x}" for x in xs) and
                        r["lighting"]["shadow_passes"]):
                    assert all(d["material"] == material and d["triangles"] == 2 for d in draws)
                    assert not s["storage"]["failed"]
                    red, green = colors(client)
                    print("Generation", generation, "panels", xs, "red/green samples", len(red), len(green))
                    return generation, len(red), len(green)
                time.sleep(.05)
            raise TimeoutError(f"No Dev generation after {previous}")

        first, red, green = snapshot([0])
        assert red > 10 and green < red
        (assets / "panel.nanemesh").write_bytes(mesh(3))
        set_color([.01, 1, .01, 1])
        scene([-2, 2])
        second, red, green = snapshot([-2, 2], first)
        assert green > 20 and red < green
        scene([-3, 0, 3])
        third, red, tall = snapshot([-3, 0, 3], second)
        assert tall > green and red < tall
        # Mesh only, then material only. Neither edit changes the scene hash.
        (assets / "panel.nanemesh").write_bytes(mesh(1))
        fourth, red, short = snapshot([-3, 0, 3], third)
        assert 10 < short < tall * .6
        set_color([1, .01, .01, 1])
        fifth, red, green = snapshot([-3, 0, 3], fourth)
        assert red > 10 and green < red
        # A newly published model and the existing one share a material.
        # The new path also exercises the batched upload after cache retirement.
        (assets / "tall.nanemesh").write_bytes(mesh(4))
        other = json.loads((assets / model).read_text())
        other.update(name="tall", mesh="tall.nanemesh")
        (assets / "tall.naneasset.json").write_text(json.dumps(other))
        scene([-2, 0, 2], "tall.naneasset.json")
        _, mixed, green = snapshot([-2, 0, 2], fifth)
        assert mixed > red * 1.5 and green < mixed
        client.tool("engine.quit")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-dev-refresh-") as directory:
        run(Path(sys.argv[1]).resolve(), Path(directory))
