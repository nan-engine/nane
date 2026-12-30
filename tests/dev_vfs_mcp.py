"""Two independent MCP writers and an editor, all using the real binary store."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

from dev_reload_smoke import node
from editor_agents_smoke import host, rpc, SCRIPTS


def run(root, editor, cooker):
    assets = root / "assets"
    (assets / "scenes").mkdir(parents=True)
    fixture = SCRIPTS.parent / "assets/validation/lighting-submeshes"
    for name in ("fixture", "unrelated"):
        shutil.copytree(fixture, assets / name)
    path = "scenes/test.json"
    models = [node("model", i, asset_path=f"{key}/triangles.naneasset.json")
              for i, key in enumerate(("fixture", "unrelated"))]
    rows = [node("environment"), node("directional_light"), node("ground"), *models, node("folder")]
    for row in rows:
        row["uuid"] = str(uuid.uuid4())
    (assets / path).write_text(json.dumps(dict(format="nane_scene", version=1, nodes=rows)))
    (root / "project.naneproject.json").write_text(json.dumps(dict(
        format="nane_project", version=2, name="VFS test", startup_scene=path, storage={"mode": "dev"})))
    (root / "pack_rules.json").write_text('{"version":1,"native_access":"vfs","chunks":[]}')
    subprocess.run([cooker, "--migrate-storage", root, "--binary"], cwd=root, check=True)
    for name in ("fixture", "unrelated", "scenes"):
        if (assets / name).exists():
            (assets / name).rename(root / name)
    subprocess.run([cooker, "--check-asset-tree", root], cwd=root, check=True)

    cmd = [sys.executable, "-B", SCRIPTS / "vfs_mcp.py", "--project", root, "--cooker", cooker]
    with rpc(cmd, root) as a, rpc(cmd, root) as b, host(editor, root, shared=False) as viewer:
        assert {x["name"] for x in a.request("tools/list", {})["tools"]} == {
            "vfs." + k for k in ("list", "read_json", "write_json", "patch_json", "diff", "transaction")}

        def wait(generation):
            deadline = time.monotonic() + 50
            while True:
                snapshot = viewer.tool("editor.get_state")
                s = snapshot["storage"]
                assert not s["failed"] and s["editor_asset_resets"] == 0, s
                if s["generation"] >= generation and not snapshot["assets_pending"] and s["resident_models"] == 2:
                    return s
                assert time.monotonic() < deadline, s
                time.sleep(.025)

        def find(i):
            return viewer.tool("editor.scene.find_by_uuid", {"uuid": rows[i]["uuid"]})["node"]

        def read(client, key=path, **args):
            return client.tool("vfs.read_json", dict(path=key, **args))

        def rename(client, i, value):
            key = dict(path=path, uuid=rows[i]["uuid"])
            return dict(key, expected=read(client, uuid=key["uuid"])["revision"],
                        patch=[dict(op="replace", path="/name", value=value)])

        start = wait(0)
        assert a.tool("vfs.list", {"kind": "scene"})["total"] == 1
        assert read(a, pointer="/nodes", limit=2)["total"] == len(rows)
        a.tool("vfs.read_json", dict(path=path, uuid=""), error="UUID")
        # Two agents hold the same base revision. Only the winner can commit.
        left, right = rename(a, 5, "A"), rename(b, 5, "B")
        with ThreadPoolExecutor(max_workers=2) as pool:
            calls = [pool.submit(app.request, "tools/call", dict(name="vfs.patch_json", arguments=args))
                     for app, args in ((a, left), (b, right))]
            outcomes = [task.result() for task in calls]
        conflicts = [x for x in outcomes if x.get("isError")]
        assert len(conflicts) == 1 and "VFS_CONFLICT" in str(conflicts[0]), outcomes
        start = wait(start["generation"] + 1)
        assert find(5)["name"] == read(a, uuid=rows[5]["uuid"])["value"]["name"]
        assert start["changed_scene_slots"] == 1, start
        handle = find(3)["id"]
        viewer.tool("editor.selection.set", {"id": handle})
        viewer.tool("editor.scene.update_node", {"id": handle, "name": "Local"})
        first, second = rename(a, 1, "Sun"), rename(b, 2, "Ground")
        with ThreadPoolExecutor(max_workers=2) as pool:
            results = [pool.submit(app.tool, "vfs.patch_json", request)
                       for app, request in ((a, first), (b, second))]
            generation = max(task.result()["generation"] for task in results)
        assert generation == start["generation"] + 2
        b.tool("vfs.patch_json", first, error="VFS_CONFLICT")
        merged = wait(generation)
        assert merged["scene_merges"] and not merged["external_conflict"], merged
        assert [find(i)["name"] for i in (1, 2, 3)] == ["Sun", "Ground", "Local"]
        assert find(3)["id"] == handle and viewer.tool("editor.get_state")["selection"] == handle
        viewer.tool("editor.scene.save")
        wait(generation + 1)
        persisted = read(b)
        assert [n["name"] for n in persisted["value"]["nodes"][1:4]] == ["Sun", "Ground", "Local"]
        create = dict(path="config/check.json", expected=None, value={"enabled": False})
        a.tool("vfs.transaction", {"edits": [create, first]}, error="VFS_CONFLICT")
        assert not a.tool("vfs.list", {"prefix": create["path"]})["total"]
        fresh = dict(path="config/other.json", expected=None, value={"limit": 5})
        written = a.tool("vfs.transaction", {"edits": [create, fresh]})
        assert written["generation"] == persisted["generation"] + 1
        assert not wait(written["generation"])["model_updates"]
        a.tool("vfs.write_json", create, error="VFS_CONFLICT")
        diff = b.tool("vfs.diff", {"path": fresh["path"], "value": {"limit": 8}})
        assert diff["patch"] == [{"op": "replace", "path": "/limit", "value": 8}]
        scoped = b.tool("vfs.diff", dict(path=path, uuid=rows[2]["uuid"], pointer="/name", value="Floor"))
        assert scoped["patch"] == [dict(op="replace", path="/name", value="Floor")]
        b.tool("vfs.read_json", dict(path=fresh["path"], uuid=rows[2]["uuid"]), error="UUID")
        b.tool("vfs.patch_json", dict(path=path, expected=persisted["revision"],
                                     patch=[dict(op="replace", path="/nodes/2/parent", value=200)]), error="parent")
        prefab = "prefabs/branch.naneprefab.json"
        prefab_root = node("folder", uuid=str(uuid.uuid4()))
        created = a.tool("vfs.write_json", dict(path=prefab, expected=None,
                         value=dict(format="nane_prefab", version=1, nodes=[prefab_root])))
        item = read(b, prefab, uuid=prefab_root["uuid"])
        assert item["kind"] == "prefab" and item["value"] == prefab_root
        change = dict(path=prefab, uuid=prefab_root["uuid"], expected=item["revision"],
                      patch=[dict(op="replace", path="/name", value="Updated")])
        written = b.tool("vfs.patch_json", change)
        assert written["generation"] == created["generation"] + 1
        assert read(a, prefab)["value"]["nodes"][0]["name"] == "Updated"
        assert wait(written["generation"])["scene_merges"] == merged["scene_merges"]
        material = "fixture/materials/white.nanematerial.json"
        for i in range(3):
            result = a.tool("vfs.patch_json", dict(path=material, expected=read(a, material)["revision"],
                            patch=[dict(op="replace", path="/pbr/roughness", value=.2 + .1*i)]))
            s = wait(result["generation"])
            assert s["material_updates"] == i + 1 and s["model_updates"] == 0, s
        for i in range(3):
            result = b.tool("vfs.patch_json", dict(path=material, expected=read(b, material)["revision"],
                            patch=[dict(op="add", path="/double_sided", value=i % 2 == 0)]))
            s = wait(result["generation"])
            assert s["model_updates"] == i + 1, s
        # Ordinal shift must not change a surviving handle or the selection.
        current = read(a)
        data = current["value"]
        del data["nodes"][2]
        added = node("folder", 7, uuid=str(uuid.uuid4()))
        data["nodes"].append(added)
        saved = a.tool("vfs.write_json", dict(path=path, expected=current["revision"], value=data))
        assert not wait(saved["generation"])["external_conflict"]
        assert find(3)["id"] == handle
        assert viewer.tool("editor.get_state")["selection"] == handle
        assert all(item["uuid"] != rows[2]["uuid"] for item in viewer.tool("editor.scene.list_nodes")["nodes"])
        assert viewer.tool("editor.scene.find_by_uuid", {"uuid": added["uuid"]})["node"]["name"] == added["name"]
        viewer.tool("editor.scene.update_node", {"id": handle, "name": "Local collision"})
        conflict = b.tool("vfs.patch_json", rename(b, 3, "Remote collision"))
        assert wait(conflict["generation"])["external_conflict"]
        assert find(3)["name"] == "Local collision"
        viewer.tool("editor.scene.save", error="VFS_CONFLICT")
        assert read(b, uuid=rows[3]["uuid"])["value"]["name"] == "Remote collision"
        print("Final storage", viewer.tool("editor.get_state")["storage"])
        viewer.tool("engine.quit")
    assert viewer.proc.returncode == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-vfs-mcp-") as directory:
        run(Path(directory), Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
