"""Exercise the physical Dev check separately from the logical VFS inventory."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def run(cooker, root):
    def call(*args, status=0, diagnostic=False, tool=cooker):
        result = subprocess.run([tool, *args], cwd=root.parent, capture_output=True, timeout=30)
        assert result.returncode == status, (args, result.stdout, result.stderr)
        if diagnostic:
            for marker in (b"NANE_DEV_LOOSE_ASSETS", b"assets/store.nane", b"store_document",
                           b"import_binary_assets", b"publish_binary_package", b".nane/work/import-"):
                assert marker in result.stderr, (args, marker, result.stderr)
        return result.stdout

    def snapshot():
        return {p.relative_to(root): (p.stat().st_mtime_ns, p.read_bytes()) if p.is_file() else None
                for p in root.rglob("*")}

    def check(count):
        before = snapshot()
        result = call("--check-asset-tree", root, status=int(count > 0), diagnostic=count > 0)
        tree = json.loads(result)["physical_assets"]
        assert tree["checked"] and tree["loose_count"] == count, tree
        assert bool(tree["diagnostic"]) == bool(count)
        assert snapshot() == before, "Read-only check changed the project"
        return tree

    assets = root / "assets"
    scene = assets / "scenes/test.json"
    scene.parent.mkdir(parents=True)
    scene.write_text('{"format":"nane_scene","version":1,"nodes":[]}')
    manifest = root / "project.naneproject.json"
    info = dict(format="nane_project", name="Store test", version=1, startup_scene="scenes/test.json")
    manifest.write_text(json.dumps(info))
    assert not json.loads(call("--check-asset-tree", root))["physical_assets"]["checked"]
    info.update(version=2, storage=dict(mode="dev"))
    manifest.write_text(json.dumps(info))
    (root / "pack_rules.json").write_text('{"version":1,"native_access":"vfs","chunks":[]}')
    call("--prepare-storage", root)
    call("--migrate-storage", root, "--verify")
    call("--migrate-storage", root, "--binary")
    call("--migrate-storage", root, "--verify-catalog")
    assert check(1)["examples"] == ["assets/scenes/test.json"]
    scene.unlink()  # Simulate retirement of this synthetic input.
    for rel in ("art/test.nanestudio", "sources/image.png", "sources/recipe.json",
                ".nane/work/import-test/assets/model.naneasset.json", "saved/settings/slot.json",
                "assets/saves/slot.nanesave.json", "assets/models/LICENSE.txt",
                "assets/shaders/stages.nane", "assets/shaders/local/test.frag.spv"):
        file = root / rel
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text("fixture")
    check(0)
    call("--migrate-storage", root, "--verify")
    call("--prepare-storage", root)
    report = json.loads(call("--storage-report", root, "--inventory"))
    assert any(item["path"] == "scenes/test.json" for item in report["inventory"])
    before = snapshot()
    call("--encode-texture", assets, "test.json", assets / "bad.nanetex", status=1, diagnostic=True)
    call("cook", assets, "models/box.naneasset.json", tool=cooker.with_name("nane_asset_lod_cooker.exe"),
         status=1, diagnostic=True)
    assert snapshot() == before

    files = [scene, assets / "store.nane/stray.json", assets / "shaders/other.JSON"]
    folder = assets / "models/_studio_versions/v2/_game"
    folder.mkdir(parents=True)
    files.extend(folder / name for name in ("body.nanemesh", "body.naneskin", "body.nanemorph",
                                           "body.nanecluster", "body.nanemeshlets", "body.nanelod",
                                           "skin.nanematerial.json", "base.PNG", "extra.nanetex", "pose.naneanim"))
    for path in files:
        path.write_text("invalid external data")
    tree = check(len(files))
    assert tree["examples"] == sorted(p.relative_to(root).as_posix() for p in files)[:12]
    assert "assets/models/_studio_versions/v2/_game/body.nanelod" in tree["examples"]
    before = snapshot()
    for action in ("--inspect-storage", "--storage-report"):
        assert json.loads(call(action, root, diagnostic=True))["physical_assets"] == tree
    more = [folder / f"extra-{number}.Json" for number in range(20)]
    for path in more:
        path.write_text("{}")
    many = check(len(files) + len(more))
    assert many["examples"] == sorted(p.relative_to(root).as_posix() for p in files + more)[:12]
    for path in more:
        path.unlink()
    for action in ("--prepare-storage", "--bundle-dev", "--compile-dev"):
        call(action, root, status=1, diagnostic=True)
    call("--migrate-storage", root, "--verify", status=1, diagnostic=True)
    assert snapshot() == before
    call("--project", root, "--ticks", "1", tool=cooker.with_name("nane_headless.exe"), diagnostic=True)
    for path in files:
        path.unlink()
    check(0)
    call("--migrate-storage", root, "--verify")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-tree-") as work:
        run(Path(sys.argv[1]).resolve(), Path(work) / "test")
