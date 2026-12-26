"""Check sparse shader authoring against an installed SDK or this engine tree."""
from pathlib import Path
import json
import subprocess
import sys
import tempfile


def run(engine, project):
    def cli(*args, fails=False):
        result = subprocess.run([sys.executable, "-B", engine / "scripts/compile_project_shaders.py",
                                 project, "--engine", engine, *args], capture_output=True, text=True)
        assert (result.returncode != 0) == fails, (args, result.stdout, result.stderr)
        return result.stdout + result.stderr

    assets = project / "assets"
    assets.mkdir()
    base = assets / "shaders"
    manifest = base / "stages.json"
    compute = "workload.comp.spv"
    fragment = "point_volume.frag.spv"
    assert fragment in cli("--list") and not manifest.exists()
    cli("--bind", f"{fragment}=lighting/volume.frag")
    cli("--bind", f"{compute}=load.comp")
    cli("--only", compute)
    cli("--check")
    assert json.loads(manifest.read_text())["stages"] == {
        fragment: "lighting/volume.frag.spv", compute: "load.comp.spv"}
    first, second = base / "lighting/volume.frag.spv", base / "load.comp.spv"
    before = [p.read_bytes() for p in (first, second, manifest)]
    (project / "shaders/load.comp").write_text("deliberate syntax error")
    cli(fails=True)
    assert [p.read_bytes() for p in (first, second, manifest)] == before
    first.write_bytes(before[1])
    assert "entry point" in cli("--check", fails=True)
    first.write_bytes(before[0])
    cli("--bind", "unknown.frag.spv=local/new.frag", fails=True)
    cli("--bind", "point_volume.vert.spv=../bad.vert", fails=True)
    cli("--bind", "point_volume.vert.spv=wrong.frag", fails=True)
    assert manifest.read_bytes() == before[2]
    cli("--unbind", fragment)
    assert first.is_file() and fragment not in json.loads(manifest.read_text())["stages"]
    cli("--bind", f"{fragment}=lighting/volume.frag")
    cli("--check")
    cli("--bind", "smaa_neighborhood.frag.spv=post/blend.frag")
    cli("--check")
    manifest.write_text('{"version":1, "stages":{}, "stages":{}}')
    assert "Duplicate" in cli("--check", fails=True)
    print("Project stage install, validation, rollback, isolation and unbind passed.")


if __name__ == "__main__":
    root = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="nane-project-stages-") as folder:
        run(root, Path(folder))
