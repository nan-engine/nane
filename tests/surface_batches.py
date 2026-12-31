"""Build a disposable project surface and compare direct and compacted Vulkan draws."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile


def run(exe, root):
    engine = Path(__file__).resolve().parents[1]
    shared = engine / "shaders"
    sdk = runpy.run_path(str(engine / "scripts/compile_project_shaders.py"))
    table = (engine / "src/surface_shader.hpp").read_text(encoding="utf-8")
    names = re.findall(r'"([a-z_]+\.(?:frag|vert)\.spv)"', table)
    variants = {name for name in names if name.startswith("surface_batch_")}
    stock = exe.parent / "shaders"
    assert variants and variants == {"surface_" + p.name for p in stock.glob("batch_*.frag.spv")}
    assert len(names) == len(set(names))
    direct = {name.removeprefix("surface_").removeprefix("batch_").removeprefix("shared_")
              for name in variants}
    folder = root / "assets/shaders"
    full, legacy, partial = folder / "full", folder / "legacy", folder / "partial"
    full.mkdir(parents=True)
    legacy.mkdir()
    partial.mkdir()
    (root / "project_surface.glsl").write_text("""
float shadeProjectSurface(float layer, vec2 world, vec2 uv, vec2 dx, vec2 dy, vec2 ux, vec2 uy,
                          vec3 geom, inout vec3 color, inout vec3 normal, inout float roughness,
                          inout float variance) {
    color *= vec3(layer == 1.0 ? 1.0 : 0.05, layer == 2.0 ? 1.0 : 0.05, layer >= 3.0 ? 1.0 : 0.05);
    return 1.0;
}
""", encoding="utf-8")

    def compile_one(key):
        target = full / key
        if key in variants or key in direct:
            source, flags = sdk["material_recipe"](key)
            flags.remove("-DNANE_PROJECT_MATERIALS=1")
            subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.3", "--target-env", "spirv1.5",
                            "--spirv-val", f"-I{shared}", f"-I{root}", "-DNANE_PROJECT_SURFACE=1", *flags,
                            "-o", target, shared / source], check=True)
            subprocess.run(["spirv-opt", "-O", target, "-o", target], check=True)
            subprocess.run(["spirv-val", "--target-env", "vulkan1.3", target], check=True)
        else:
            shutil.copyfile(stock / key, target)
        if key not in variants:
            shutil.copyfile(target, legacy / key)
        # Advertise indexed textures for temporal AA only. Non-temporal
        # pipelines must keep all original draws when the companion is absent.
        if not key.startswith("surface_batch_editor_model") or "_aa" in key:
            shutil.copyfile(target, partial / key)

    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(compile_one, names))
    return subprocess.run([exe, "--surface-batches", folder], cwd=root).returncode


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="nane-surface-batches-") as scratch:
        sys.exit(run(Path(sys.argv[1]).resolve(strict=True), Path(scratch)))
