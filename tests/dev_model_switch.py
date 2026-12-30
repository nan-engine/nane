"""Exercise Dev snapshot residency with all models mounted before the first draw."""
import json
from pathlib import Path
import sys
import tempfile
import time

from dev_reload_smoke import mesh, node
from editor_agents_smoke import host
from editor_material_programs import colors


def run(exe, root):
    assets = root / "assets"
    scene = assets / "scenes/test.json"
    scene.parent.mkdir(parents=True)
    (root / "project.naneproject.json").write_text(json.dumps(dict(
        format="nane_project", name="Model switch", version=2, storage=dict(mode="dev"),
        startup_scene="scenes/test.json")))
    # Deliberately include unused slots and two PBR colors with identical
    # texture/UBO bindings. Cache resets must preserve individual colors.
    common = dict(schema="nane.asset", version=1)
    slots = [f"slot{i}.nanematerial.json" for i in range(512)]
    for i, path in enumerate(slots):
        color = [.01, 1, .01, 1] if i == 1 else [1, .01, .01, 1]
        (assets / path).write_text(json.dumps(dict(
            **common, kind="material", name=f"slot{i}", double_sided=True, textures={},
            pbr=dict(base_color=color, metallic=0, roughness=.8, ambient_occlusion=1))))

    for i in range(10):
        name = f"panel{i}"
        materials = slots.copy()
        if i >= 8:
            materials[0], materials[1] = materials[1], materials[0]
        (assets / f"{name}.nanemesh").write_bytes(mesh(2))
        (assets / f"{name}.naneasset.json").write_text(json.dumps(dict(
            **common, kind="model", name=name, mesh=f"{name}.nanemesh", materials=materials,
            submeshes=[dict(name="face", first_index=0, index_count=6,
                            material_index=0, material=materials[0])],
            geometry=dict(vertex_count=4, index_count=6, vertex_stride=48,
                          index_type="uint32", primitive="triangles"))))

    def publish(ids, offset=0):
        nodes = [node("environment"), node("directional_light"), node("ground")]
        if offset:
            nodes[1]["transform"]["rotation_degrees"][1] = 10
            nodes[2]["color"] = [.6, .6, .6, 1]
        for n, i in enumerate(ids):
            panel = node("model", (n - 3.5) * .9 + offset, asset_path=f"panel{i}.naneasset.json")
            panel["transform"]["scale"][0] = .4
            nodes.append(panel)
        scene.write_text(json.dumps(dict(format="nane_scene", version=1, nodes=nodes)))

    first = list(range(8))
    second = [0, 1, 2, 8, 9, 5, 6, 7]
    single = [0, 1, 2, 8, 4, 5, 6, 7]
    publish(first)
    with host(exe, root, shared=False) as client:
        generation = 0
        previous = []
        for ids in [first, second, single, first, first[::-1], second, first]:
            same_models = set(ids) == set(previous)
            if previous:
                publish(ids, .1 if same_models else 0)
            deadline = time.monotonic() + 45
            while time.monotonic() < deadline:
                state = client.tool("debug.get_state", {"model_draws": True})
                storage, render = state["storage"], state["render"]
                if (storage["generation"] > generation and not render["assets_pending"]
                        and render["lighting"]["shadow_passes"] and render["cpu_model_draws"]):
                    break
                time.sleep(.05)
            else:
                raise TimeoutError(f"No generation after {generation}")
            generation = storage["generation"]
            draws = render["cpu_model_draws"]
            print(generation, ids, len(draws), storage["reads"], flush=True)
            assert storage["mounted"] and not storage["failed"]
            assert render["resident_models"] == len(ids), render["resident_models"]
            assert render["material_bindings"] == 1, render["material_bindings"]
            if same_models:
                # Reading even one model's materials would exceed this count.
                assert storage["reads"] < len(slots), storage
            assert sorted(d["material"] for d in draws) == sorted(slots[int(i >= 8)] for i in ids), draws
            assert all(d["triangles"] == 2 for d in draws)
            red, green = colors(client)
            assert red and bool(green) == (8 in ids), (len(red), len(green))
            previous = ids
        client.tool("engine.quit")
    assert client.proc.returncode == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-dev-switch-") as directory:
        run(Path(sys.argv[1]).resolve(), Path(directory))
