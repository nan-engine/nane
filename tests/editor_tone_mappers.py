"""Project curves in a private editor. Exercise compilation, rendering and save/reopen."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from editor_agents_smoke import host
from editor_material_programs import colors


def run(editor, project, sdk):
    compiler = sdk / "scripts/compile_project_shaders.py"

    def build(*args, fails=False):
        proc = subprocess.run([sys.executable, "-B", compiler, project, *args], capture_output=True, text=True)
        assert (proc.returncode != 0) == fails, (proc.stdout[-1400:], proc.stderr[-1400:])

    (project / "project.naneproject.json").write_text(json.dumps({
        "format": "nane_project", "version": 1, "name": "Display mapping",
        "startup_scene": "scenes/editor_scene.json"}))
    assets = project / "assets"
    (assets / "scenes").mkdir(parents=True)
    source = project / "shaders/tone_mappers"
    source.mkdir(parents=True)
    for name, rgb in (("a", "1,0,0"), ("b", "0,1,0")):
        (source / (name + ".glsl")).write_text(
            "vec3 NANE_TONE_MAP(vec3 rgb) { return vec3(" + rgb + "); }")
    build("--tone-mappers")
    build("--check")
    manifest = assets / "shaders/stages.json"
    meta = json.loads(manifest.read_text())
    assert meta["tone_mappers"] == ["project.a", "project.b"] and len(meta["stages"]) == 8
    files = [manifest] + [assets / "shaders" / p for p in meta["stages"].values()]
    before = [p.read_bytes() for p in files]
    (source / "b.glsl").write_text("syntax error")
    build("--tone-mappers", fails=True)
    build("--unbind", "tonemap.frag.spv", fails=True)
    assert before == [p.read_bytes() for p in files]

    with host(editor, project, shared=False) as app:
        state = app.tool("editor.get_state")
        assert state["tone_mappers"] == ["reinhard", "gt7", "project.a", "project.b"]
        app.tool("window.set_fullscreen", {"enabled": True})
        command = "render.set_tone_mapper"
        app.tool(command, {"mapper": "project.unknown"}, error="Unregistered")
        for i, name in enumerate(meta["tone_mappers"]):
            assert app.tool(command, {"mapper": name})["tone_mapper"] == name
            deadline = time.monotonic() + 10
            while True:
                time.sleep(.25)
                pixels = colors(app)
                if len(pixels[i]) > 500 and len(pixels[i]) > 4 * len(pixels[1-i]):
                    break
                assert time.monotonic() < deadline, (name, [len(p) for p in pixels])
        app.tool("editor.scene.save")
        app.tool("engine.quit")
    scene = assets / "scenes/editor_scene.json"
    assert json.loads(scene.read_bytes())["tone_mapper"] == "project.b"
    with host(editor, project, shared=False) as app:
        assert app.tool("editor.get_state")["tone_mapper"] == "project.b"
        app.tool("engine.quit")
    with host(editor.with_name("nane.exe"), project, shared=False) as game:
        assert game.tool("debug.get_state")["render"]["tone_mapper"] == "project.b"
        game.tool(command, {"mapper": "project.unknown"}, error="Invalid tone mapper")
        assert game.tool("debug.get_state")["render"]["tone_mapper"] == "project.b"
        assert game.tool(command, {"mapper": "project.a"})["tone_mapper"] == "project.a"
        game.tool("engine.quit")
    assert json.loads(scene.read_bytes())["tone_mapper"] == "project.b"
    build("--clear-tone-mappers")
    assert json.loads(manifest.read_text()) == {"version": 1, "stages": {}}
    assert (source / "a.glsl").is_file()
    print("Project tone mapper pixels, rollback, persistence and detach passed.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-display-") as temp:
        root = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else Path(__file__).resolve().parents[1]
        run(Path(sys.argv[1]).resolve(), Path(temp), root)
