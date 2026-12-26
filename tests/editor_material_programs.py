"""Compile two project programs, switch a live material and compare its rendered pixels."""
import base64
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

from editor_agents_smoke import host


def colors(app):
    # The native screenshot encoder writes 8-bit RGBA, filter zero, top to bottom.
    result = app.request("tools/call", {"name": "capture.screenshot", "arguments": {}})
    png = base64.b64decode(next(item["data"] for item in result["content"] if item["type"] == "image"))
    width, height, depth, fmt = struct.unpack_from(">IIBB", png, 16)
    assert depth == 8 and fmt == 6
    chunks = []
    offset = 8
    while offset < len(png):
        size, kind = struct.unpack_from(">I4s", png, offset)
        if kind == b"IDAT":
            chunks.append(png[offset+8:offset+8+size])
        offset += 12 + size
    data = zlib.decompress(b"".join(chunks))
    stride = 4 * width + 1
    assert len(data) == stride * height and not any(data[::stride])
    red, green = set(), set()
    for y in range(height//8, height*7//8, 8):
        for x in range(width//8, width*7//8, 8):
            pos = stride*y + 1 + 4*x
            r, g, b = data[pos:pos+3]
            if r > max(g, b) + 60:
                red.add(pos)
            if g > max(r, b) + 60:
                green.add(pos)
    return red, green


def run(engine, editor, project):
    def cli(*args, fails=False):
        cmd = [sys.executable, "-B", engine / "scripts/compile_project_shaders.py", project, *args]
        proc = subprocess.run(cmd, capture_output=True, text=True)
        assert (proc.returncode != 0) == fails, (proc.stdout[-1600:], proc.stderr[-1600:])

    (project / "project.naneproject.json").write_text(json.dumps({
        "format": "nane_project", "version": 1, "name": "Material programs"}), encoding="utf-8")
    assets = project / "assets"
    for name in ("scenes", "config"):
        (assets / name).mkdir(parents=True)
    fixture = Path(__file__).resolve().parents[1] / "assets/validation/lighting-submeshes"
    shutil.copytree(fixture, assets / "fixture")
    source = project / "shaders/materials"
    source.mkdir(parents=True)
    slots = {"test.first": {"type": "shader", "value": 3}, "test.second": {"type": "shader", "value": 11}}
    (assets / "config/bindings.json").write_text(json.dumps({"version": 1, "slots": slots}), encoding="utf-8")
    for number, rgb in ((3, "1,0,0"), (11, "0,1,0")):
        (source / f"{number}.glsl").write_text("void NANE_MATERIAL(inout NaneMaterial m) {"
            "m.baseColor=vec3(0.); m.emission=vec3(" + rgb + ")*(4.*m.parameter); }", encoding="utf-8")
    cli("--materials")
    cli("--check")
    manifest = assets / "shaders/stages.json"
    stage = "editor_model.frag.spv"
    metadata = json.loads(manifest.read_text(encoding="utf-8"))
    assert metadata["programs"] == [3, 11]
    assert {"batch_shared_editor_model.frag.spv", "mesh_editor_model.frag.spv",
            "resolve_spom_editor_model_aa_sss.frag.spv", stage} <= metadata["stages"].keys()
    binary = assets / "shaders" / metadata["stages"][stage]
    before = binary.read_bytes(), manifest.read_bytes()
    (source / "3.glsl").unlink()
    cli("--materials", fails=True)
    assert not (source / "3.glsl").exists() and (binary.read_bytes(), manifest.read_bytes()) == before
    (source / "3.glsl").write_text("invalid", encoding="utf-8")
    cli("--only", stage, fails=True)
    assert (binary.read_bytes(), manifest.read_bytes()) == before

    material = "fixture/materials/white.nanematerial.json"
    assign = "editor.material.set_shader"
    with host(editor, project, shared=False) as app:
        app.tool(assign, {"path": material, "name": "unknown"}, error="Unknown project shader")
        app.tool("editor.bindings.set", {"name": "test.pending", "value": {"type": "shader", "value": 7}})
        cli("--check", fails=True)
        app.tool(assign, {"path": material, "name": "test.pending"}, error="Missing compiled shader")
        assert not app.tool("editor.material.get", {"path": material})["material"]["shader"]
        # Show both sides of the validation mesh. Its triangles are single sided.
        for angle in (0, 180):
            node = app.tool("editor.scene.create_node", {
                "kind": "model", "name": f"Test {angle}", "asset_path": "fixture/triangles.naneasset.json",
                "translation": [0, 3, 0], "rotation_degrees": [angle, 0, 0], "scale": [2, 2, 2]})["node"]
        app.tool("editor.selection.set", {"id": node["id"]})
        time.sleep(.8)
        app.tool("editor.camera.focus_selection")
        app.tool("editor.selection.set", {"id": None})
        app.tool("window.set_fullscreen", {"enabled": True})

        samples = []
        for i, key in enumerate(("test.first", "test.second", "")):
            saved = app.tool(assign, {"path": material, "name": key, "parameter": .4})["material"]
            assert saved["shader"] == key and abs(saved["shader_parameter"] - (.4 if key else 1)) < .0001
            assert app.tool("editor.material.get", {"path": material})["material"]["shader"] == key
            deadline = time.monotonic() + 10
            while True:
                time.sleep(.4)
                red, green = colors(app)
                if i == 0 and len(red) > 30 or i == 1 and len(red & samples[0]) < len(green & samples[0]):
                    break
                if i == 2 and len((red | green) & samples[0]) < len(samples[0]) // 5:
                    break
                assert time.monotonic() < deadline, (key, len(red), len(green))
            samples.append(red if i == 0 else green)
        assert len(samples[0] & samples[1]) > .8 * len(samples[0])
        app.tool("engine.quit")
    print("Material program variants, rollback, missing bindings and live pixel comparison passed.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-material-programs-") as scratch:
        run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(scratch))
