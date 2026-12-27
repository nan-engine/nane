"""Native Windows editor integration. All data and windows belong to this scratch project."""
import argparse
import json
from pathlib import Path
import shutil
import struct
import tempfile
import time
import zlib
import wave

from editor_agents_smoke import host


def run(exe, root):
    assets = root / "assets"
    (assets / "scenes").mkdir(parents=True)
    (root / "project.naneproject.json").write_text(json.dumps({
        "format": "nane_project", "version": 1, "name": "Bindings smoke"}), encoding="utf-8")
    source = Path(__file__).resolve().parents[1] / "assets/validation/lighting-submeshes"
    shutil.copytree(source, assets / "fixture")
    for name in ("first", "second"):
        with wave.open(str(assets / (name + ".wav")), "wb") as sound:
            sound.setparams((1, 2, 48000, 0, "NONE", "NONE"))
            sound.writeframes(bytes(4800))
    def chunk(name, data):
        return struct.pack(">I",len(data)) + name + data + struct.pack(">I",zlib.crc32(name+data))

    source_file = root / "paint.png"
    source_file.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR",struct.pack(">IIBBBBB",4,4,8,2,0,0,0)) +
        chunk(b"IDAT",zlib.compress((b"\0" + b"\x10\x80\xfe"*4)*4)) + chunk(b"IEND",b""))
    texture = {"type":"texture", "index":0, "channel":"base_color", "value":"paint/paint.nanetexture.json"}
    left = {"type": "audio", "value": "first.wav"}
    right = {"type": "audio", "value": "second.wav"}
    model = "fixture/triangles.naneasset.json"
    material = {"type": "material", "index": 0, "value": "fixture/materials/white.nanematerial.json"}
    emitter = {"shape": 2, "columns": 3, "rows": 2, "width": 1.5, "height": 0.35, "profile": 7}
    spec = {"label": "Pulse", "kinds": ["point_light"], "fields": {
        "period": {"type": "float", "min": 1, "max": 10, "value": 2}}}
    def import_file(source_file, target, **options):
        request = dict(source_path=str(source_file), **options)
        assert app.tool("editor.assets.import", request)["queued"]
        deadline = time.monotonic() + 15
        while not (assets / target).is_file():
            assert time.monotonic() < deadline, (target, app.tool("editor.get_state"))
            time.sleep(.05)

    layout = root / "imgui.ini"
    original = b"[Nane][Workspace]\nSnap=1\nAudioInput=0\nPanel.UnloadedTool=1\n"
    layout.write_bytes(original)
    with host(exe, root, shared=False) as app:
        tools = {item["name"] for item in app.request("tools/list", {})["tools"]}
        assert {"editor.bindings.get", "editor.bindings.set", "editor.bindings.reload",
                "editor.component.set"} <= tools
        read, write = "editor.bindings.get", "editor.bindings.set"
        assert app.tool(read)["names"] == []
        assert app.tool(write, dict(name="audio.primary", value=left, expected=None))["changed"]
        assert app.tool(write, dict(name="audio.primary", value=right, expected=left))["changed"]
        app.tool(write, dict(name="audio.primary", value=left, expected=left), error="changed")
        app.tool(write, dict(name="audio.primary", value={"type": "audio", "value": "absent.wav"}),
                 error="Missing")
        app.tool(read, dict(model="../escape.naneasset.json"), error="path")
        assert app.tool(read, dict(name="audio.primary"))["value"] == right
        panel = "editor.bindings.open"
        app.tool(panel, dict(model="fixture/missing.naneasset.json"), error="Missing")
        assert app.tool(panel, dict(model=model))["model"] == model
        group = {"assets": [model], "clips": ["A", "B"]}
        assert app.tool(write, dict(section="animation_sets", name="sample", value=group))["changed"]
        info = app.tool(read, dict(model=model))
        assert info["materials"] == ["0  materials/white.nanematerial.json"] and info["clips"] == []
        assert not info["skinned"] and info["animation_sets"] == {"sample": ["A", "B"]}
        import_file(source_file, texture["value"], image_usage="base_color")
        assert json.loads((assets/texture["value"]).read_text())["color_space"] == "srgb"
        assert app.tool(write, dict(model=model, name="paint", value=texture))["changed"]
        app.tool(write, dict(model=model, name="paint", value=dict(texture, channel="normal")),error="color space")
        assert app.tool(write, dict(model=model, name="finish", value=material))["changed"]
        assert app.tool(read, dict(model=model, name="finish"))["value"] == material
        app.tool("editor.bindings.reload", {"model": model})

        # A model in Assets is enough. No character or animator is placed in this scene.
        rig = "rig/rig.naneasset.json"
        import_file(Path(__file__).parent / "fixtures/rig.gltf", rig)
        assert app.tool(panel, dict(model=rig))["model"] == rig
        metadata = app.tool(read, dict(model=rig))
        assert metadata["skinned"] and metadata["clips"] == ["Lift"], metadata
        rig_file = assets / rig
        manifest = rig_file.read_bytes()
        clip_path = rig_file.parent / json.loads(manifest)["animations"][0]["path"]
        take = root / "alternate.naneanim"
        shutil.copyfile(clip_path, take)
        new_clip = "alternate/alternate.naneanim"
        import_file(take, new_clip)
        assert (assets / new_clip).read_bytes() == clip_path.read_bytes()
        override = {"type": "animation", "value": new_clip, "events": [
            {"name": "marker", "kind": "sound_cue", "phase": .25, "payload": "@audio.primary"}]}
        for role in ("Lift", "Extra take"):
            assert app.tool(write, dict(model=rig, name=role, value=override, expected=None))["changed"]
        assert app.tool(read, dict(model=rig))["clips"] == ["Lift", "Extra take"]
        assert rig_file.read_bytes() == manifest
        assert app.tool(write, dict(section="components", name="sample.pulse", value=spec))["changed"]
        node = app.tool("editor.scene.create_node", {"kind": "point_light", "name": "Emitter"})["node"]
        key = {"id": node["id"], "name": "sample.pulse"}
        edit = "editor.component.set"
        app.tool(edit, dict(key, value={"period": 120}), error="Invalid property")
        assert app.tool(edit, dict(key, value={"period": 3}, expected=None))["changed"]
        app.tool(edit, dict(key, value=None, expected=None), error="changed")
        assert not app.tool(edit, dict(key, value={"period": 3}))["changed"]
        lamp = {"id": node["id"], "name": "nane.emitter"}
        app.tool(edit, dict(lamp, value=dict(emitter, columns=0)), error="Invalid component")
        assert app.tool(edit, dict(lamp, value=emitter))["changed"]
        patch = "editor.scene.update_node"
        spot = app.tool(patch, {"id": node["id"], "use_cone": True, "inner_cone_degrees": 7,
                                "outer_cone_degrees": 27, "night_only": True})["node"]
        assert spot["kind"] == "spot_light" and spot["uuid"] == node["uuid"]
        assert spot["light"]["night_only"] and spot["light"]["outer_cone_degrees"] == 27
        assert spot["project_components"]["nane.emitter"] == emitter
        point = app.tool(patch, {"id": node["id"], "use_cone": False})["node"]
        assert point["kind"] == "point_light" and point["uuid"] == node["uuid"]
        assert layout.read_bytes() == original
        app.tool("editor.selection.set", {"id": node["id"]})
        # A directory in place of the target makes the scene replace fail.
        target = assets / "scenes/editor_scene.json"
        target.mkdir()
        try:
            app.tool("editor.scene.save", error="Unable to replace the scene file")
            assert layout.read_bytes() == original
        finally:
            target.rmdir()
        app.tool("editor.scene.save")
        # Save returns only after publishing the layout. Closing the editor
        # later must not replace it with a different selection or model.
        saved = layout.read_bytes()
        assert b"[Docking][Data]" in saved and b"Panel.UnloadedTool=1" in saved
        assert b"Panel.AudioInput=0" in saved and ("ModelPath=" + rig).encode() in saved
        assert ("SelectedNode=" + node["uuid"]).encode() in saved
        app.tool("editor.selection.set", {"id": None})
        app.tool(panel, dict(model=model))
    assert layout.read_bytes() == saved
    with host(exe, root, shared=False) as app:
        restored = app.tool("editor.get_state")
        assert restored["gizmo"]["snap"] and restored["selection"] == app.tool(
            "editor.scene.find_by_uuid", {"uuid": node["uuid"]})["node"]["id"]
        # Updating a clean scene still saves changed layout. A failed layout
        # publication reports partial success and leaves the old file intact.
        app.tool("editor.selection.set", {"id": None})
        lock = root / "imgui.ini.writing"
        lock.touch(exist_ok=False)
        try:
            app.tool("editor.scene.save", error="Scene saved, but layout")
            assert layout.read_bytes() == saved
        finally:
            lock.unlink()
        app.tool("editor.scene.save")
        assert b"SelectedNode=" not in layout.read_bytes()
        assert ("ModelPath=" + rig).encode() in layout.read_bytes()
        assert app.tool(read)["names"] == ["audio.primary"]
        assert app.tool(read, dict(model=model, name="paint"))["value"] == texture
        assert app.tool(read, dict(model=model, name="finish"))["value"] == material
        assert app.tool(read, dict(model=rig))["clips"] == ["Lift", "Extra take"]
        for role in ("Lift", "Extra take"):
            assert app.tool(read, dict(model=rig, name=role))["value"] == override
            assert app.tool(write, dict(model=rig, name=role, value=None, expected=override))["changed"]
        assert app.tool(read, dict(model=rig))["clips"] == ["Lift"]
        assert rig_file.read_bytes() == manifest
        record = app.tool("editor.scene.find_by_uuid", {"uuid": node["uuid"]})["node"]
        assert record["project_components"] == {"nane.emitter": emitter, "sample.pulse": {"period": 3}}
        assert app.tool(edit, dict(key, id=record["id"], value=None, expected={"period": 3}))["changed"]
        assert app.tool(write, dict(name="audio.primary", value=None, expected=right))["changed"]
        assert not app.tool(read)["names"]
        app.tool("editor.bindings.reload")
    print("Editor bindings, material, rig, clip replacement, stale updates and component round trip passed.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("editor", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="nane-bindings-") as scratch:
        run(args.editor.resolve(strict=True), Path(scratch))
