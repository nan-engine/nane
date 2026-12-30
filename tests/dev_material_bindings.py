"""Exercise model and material residency beyond the former Vulkan pool sizes."""
import json
from pathlib import Path
import struct
import sys
import tempfile
import time

from dev_reload_smoke import node
from editor_agents_smoke import host
from editor_material_programs import colors


def panel(parts):
    # Adjacent quads use distinct slots. Every binding contributes real draws.
    data = bytearray(struct.pack("<8sIIQQII", b"VCRMESH", 1, 48, 4*parts, 6*parts, parts, 0))
    for i in range(parts):
        data.extend(struct.pack("<QQII", i*6, 6, i, 0))
    for i in range(parts):
        for x, y in [(0, 0), (1, 0), (0, 2), (1, 2)]:
            data.extend(struct.pack("<12f", -1+2*(x+i)/parts, y, 0, 0, 0, 1, y, 0, 1, 0, 0, 1))
    for i in range(parts):
        data.extend(struct.pack("<6I", *(j+4*i for j in (0, 1, 2, 2, 1, 3))))
    return data


def run(exe, root):
    assets = root / "assets"
    (assets / "scenes").mkdir(parents=True)
    (root / "project.naneproject.json").write_text(json.dumps(dict(
        format="nane_project", name="Material bindings", version=2, storage=dict(mode="dev"),
        startup_scene="scenes/test.json")))
    nodes = [node("environment"), node("directional_light"), node("ground")]
    common = dict(schema="nane.asset", version=1)
    models, parts = 1025, 5
    data = panel(parts)

    def material(name, emission):
        path = f"{name}.nanematerial.json"
        pbr = dict(base_color=[.1, .1, .1, 1], metallic=0, roughness=.8,
                   ambient_occlusion=1, emissive=emission)
        (assets / path).write_text(json.dumps(dict(
            **common, kind="material", name=name, textures={}, double_sided=True, pbr=pbr)))
        return path

    shared = material("common", [0, 0, 0])
    for i in range(models):
        name = f"panel{i}"
        slots = [shared]
        for j in range(parts-1):
            # Only the immutable emission vector distinguishes these bindings.
            rgb = [2, 0, 0] if j % 2 else [0, 2, 0]
            rgb[2] = (i*parts+j+1) / 100000
            slots.append(material(f"slot{i}_{j}", rgb))
        (assets / f"{name}.nanemesh").write_bytes(data)
        (assets / f"{name}.naneasset.json").write_text(json.dumps(dict(
            **common, kind="model", name=name, mesh=f"{name}.nanemesh", materials=slots,
            submeshes=[dict(name=f"face{j}", first_index=j*6, index_count=6,
                            material_index=j, material=path) for j, path in enumerate(slots)],
            geometry=dict(vertex_count=4*parts, index_count=6*parts, vertex_stride=48,
                          index_type="uint32", primitive="triangles"))))
        item = node("model", ((i % 33)-16)*.16, asset_path=f"{name}.naneasset.json")
        item["name"] = name
        item["transform"]["translation"][1] = .075*(i//33)
        item["transform"]["scale"] = [.079, .037, 1]
        nodes.append(item)
    (assets / "scenes/test.json").write_text(json.dumps(dict(format="nane_scene", version=1, nodes=nodes)))

    with host(exe, root, shared=False) as client:
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            state = client.tool("debug.get_state")
            render = state["render"]
            if not render["assets_pending"] and render["lighting"]["shadow_passes"]:
                break
            time.sleep(.05)
        else:
            raise TimeoutError("Large scene did not render")
        assert state["storage"]["mounted"] and not state["storage"]["failed"]
        assert render["resident_models"] == models, render["resident_models"]
        assert render["material_bindings"] == 1 + models*(parts-1), render["material_bindings"]
        red, green = colors(client)
        assert red and green, (len(red), len(green))
        print(render["visibility_backend"], render["resident_models"], render["material_bindings"],
              len(red), len(green), flush=True)
        client.tool("engine.quit")
    assert client.proc.returncode == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-dev-bindings-") as directory:
        run(Path(sys.argv[1]).resolve(), Path(directory))
