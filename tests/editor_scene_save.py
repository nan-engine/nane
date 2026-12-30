"""Saving a scene in a Dev store must not retire resident models."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

from editor_agents_smoke import host


def run(editor, cooker, project):
    assets = project / "assets"
    (assets / "scenes").mkdir(parents=True)
    source = Path(__file__).resolve().parents[1] / "assets/validation/lighting-submeshes"
    shutil.copytree(source, assets / "fixture")
    manifest = project / "project.naneproject.json"
    info = dict(format="nane_project", version=1, name="Save test")
    manifest.write_text(json.dumps(info))
    with host(editor, project, shared=False) as app:
        resident = app.tool("editor.scene.create_node", {
            "kind": "model", "name": "Resident", "asset_path": "fixture/triangles.naneasset.json"})["node"]
        patch = "editor.scene.update_node"
        args = {"id": resident["id"], "lod": {"detail_scale": 1.5, "fade": "bayer4", "fade_seconds": .5}}
        assert app.tool(patch, args)["changed"]
        assert not app.tool(patch, args)["changed"]
        app.tool("editor.scene.save")
    info.update(version=2, storage={"mode": "dev"}, startup_scene="scenes/editor_scene.json")
    manifest.write_text(json.dumps(info))
    (project / "pack_rules.json").write_text('{"version":1,"native_access":"vfs","chunks":[]}')
    subprocess.run([cooker, "--migrate-storage", project, "--binary"], cwd=project, check=True)
    layout = project / "imgui.ini"
    with host(editor, project, shared=False) as app:
        deadline = time.monotonic() + 20
        while app.tool("editor.get_state")["assets_pending"]:
            assert time.monotonic() < deadline
            time.sleep(.05)
        model = app.tool("editor.scene.find_by_uuid", {"uuid": resident["uuid"]})["node"]
        assert model["lod"]["fade"] == "bayer4" and model["lod"]["fade_seconds"] == .5
        def edit(fields):
            return app.tool(patch, {"id": model["id"], "lod": fields})["node"]
        assert "fade_seconds" not in edit({"fade_seconds": None})["lod"]
        assert "fade" not in edit({"fade": "inherit"})["lod"]
        assert "lod" not in edit(None)
        edit({"detail_scale": 1.5, "max_level": 3, "fade": "off"})
        final = edit({"fade": "bayer8", "fade_seconds": .25})["lod"]
        assert final == dict(detail_scale=1.5, impostor_scale=1, max_level=3, fade="bayer8", fade_seconds=.25)
        for name in ["First", "Second"]:
            node = app.tool("editor.scene.create_node", {"kind": "folder", "name": name})["node"]
            app.tool("editor.selection.set", {"id": node["id"]})
            before = app.tool("editor.get_state")
            old = before["storage"]
            assert old["mounted"] and old["generation"] and before["triangles"]
            app.tool("editor.scene.save")
            assert "SelectedNode=" + node["uuid"] in layout.read_text()
            assert "SequencePath=" not in layout.read_text()
            # Wait for the watcher to publish the new catalog, not a fixed delay.
            deadline = time.monotonic() + 20
            while True:
                state = app.tool("editor.get_state")
                current = state["storage"]
                assert current["editor_asset_resets"] == old["editor_asset_resets"], current
                assert not state["assets_pending"] and state["triangles"] == before["triangles"]
                assert state["selection"] == before["selection"]
                if current["generation"] > old["generation"]:
                    break
                assert time.monotonic() < deadline, current
                time.sleep(.01)
    with host(editor, project, shared=False) as app:
        assert app.tool("editor.scene.find_by_uuid", {"uuid": resident["uuid"]})["node"]["lod"] == final
        saved = app.tool("editor.scene.find_by_uuid", {"uuid": node["uuid"]})["node"]
        assert saved["name"] == "Second" and app.tool("editor.get_state")["selection"] == saved["id"]
        control = "editor.sequencer.control"
        app.tool(control, {"action": "new", "id": "preview", "duration_seconds": 5})
        app.tool(control, {"action": "scrub", "time_seconds": 1.5})
        app.tool("editor.scene.save")
        preview = app.tool("editor.get_state")["sequencer"]
        assert preview["preview_active"] and preview["playhead_seconds"] == 1.5
        app.tool(control, {"action": "stop_preview"})

        # A project slot published alongside a scene save must retain resident geometry.
        old = app.tool("editor.get_state")["storage"]
        app.tool("editor.scene.create_node", {"kind": "folder", "name": "Mixed"})
        app.tool("editor.scene.save")
        app.tool("editor.bindings.set", {
            "name": "test.asset", "value": {"type": "model", "value": "fixture/triangles.naneasset.json"}})
        deadline = time.monotonic() + 20
        while True:
            current = app.tool("editor.get_state")["storage"]
            if current["generation"] >= old["generation"] + 2:
                assert current["editor_asset_resets"] == old["editor_asset_resets"], current
                break
            assert time.monotonic() < deadline, current
            time.sleep(.02)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-save-") as scratch:
        run(Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2]).resolve(strict=True), Path(scratch))
