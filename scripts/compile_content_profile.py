"""Compile optional sample feedback for a disposable Ship snapshot using its matching shader sources."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import shutil
import re
import tempfile
import subprocess
from compile_project_shaders import PROGRAM_STAGE, material_recipe, local


def surface_sources(source, target):
    """Wrap explicit gradients on the public lighting surface array, in a private copy."""
    texts = {}
    for path in source.rglob("*.glsl"):
        if not path.resolve(strict=True).is_relative_to(source):
            raise ValueError("Surface include escaped its root")
        texts[path.relative_to(source)] = path.read_text(encoding="utf-8")
    pattern = r"layout\s*\(\s*set\s*=\s*LIGHTING_SET\s*,\s*binding\s*=\s*21\s*\)\s*uniform\s+sampler2D\s+(\w+)\s*\[\s*3\s*\]"
    symbols = {name for text in texts.values() for name in re.findall(pattern, text)}
    count = 0
    for path, text in texts.items():
        for name in symbols:
            call = r"\btextureGrad\s*\(\s*(" + re.escape(name) + r"\s*\[\s*([012])\s*\])\s*,"
            text, changed = re.subn(call, r"profileSurfaceGrad(\2u,\1,", text)
            count += changed
        dest = target / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text(text, encoding="utf-8")
    print("Instrumented surface gradient sites", count)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path)
    parser.add_argument("--stream", action="store_true",
                        help="Build the optional runtime demand variants under assets/shaders/stream_mips/slots")
    parser.add_argument("--surface-source", type=Path, help="Project directory containing project_surface.glsl")
    options = parser.parse_args()
    root = options.game.resolve(strict=True)
    shared = Path(__file__).resolve().parents[1] / "shaders"
    manifest = json.loads(local(root, "project.naneproject.json").read_bytes())
    surface = manifest.get("surface_shader")
    if surface and not options.surface_source:
        parser.error("The project surface requires --surface-source")
    source = local(root, "engine/shaders")
    if not source.is_dir():
        source = shared / "spv"
    folder_name = "assets/shaders/stream_mips" if options.stream else ".nane/cache/profile"
    # Dynamic feedback records use the descriptor range in each frame.
    # Keep these shaders separate from binaries with fixed slot addresses.
    folder_name += "/slots"
    output = local(root, folder_name)
    output.mkdir(parents=True, exist_ok=True)
    stages = {file.name: False for file in source.glob("*.frag.spv") if PROGRAM_STAGE.fullmatch(file.name)}
    if surface:
        folder = local(root, "assets/shaders/" + surface)
        stages.update({file.name: True for file in folder.glob("*.frag.spv") if PROGRAM_STAGE.fullmatch(file.name)})
        # Old caches contain stock batch shaders even for a custom surface.
        # Keep its own variants distinct so the renderer never substitutes those.
        stages.update({file.name: True for file in folder.glob("surface_batch_*.frag.spv")
                       if PROGRAM_STAGE.fullmatch(file.name.removeprefix("surface_"))})

    depth = {"spom_depth.frag.spv": ("spom_depth.frag", []),
             "spom_shadow.frag.spv": ("spom_depth.frag", ["-DNANE_SPOM_SHADOW=1"]),
             "spom_point.frag.spv": ("spom_depth.frag", ["-DNANE_SPOM_POINT=1"]),
             "spom_visibility.frag.spv": ("spom_depth.frag", ["-DNANE_SPOM_VISIBILITY=1"]),
             "editor_model_depth.frag.spv": ("editor_model_depth.frag", []),
             "editor_model_depth_temporal.frag.spv": ("editor_model_depth.frag", ["-DNANE_TEMPORAL_COVERAGE=1"])}
    if stages:
        stages.update(dict.fromkeys(depth, False))

    def compile_stage(key):
        if key in depth:
            name, flags = depth[key]
        else:
            name, flags = material_recipe(key)
            flags.remove("-DNANE_PROJECT_MATERIALS=1")
        if stages[key]:
            flags.extend(["-DNANE_PROJECT_SURFACE=1", "-I" + str(options.surface_source.resolve(strict=True))])
        if options.stream:
            flags.append("-DNANE_MIP_STREAM=1")
        target = local(root, folder_name + "/" + key)
        if target.exists() and target.stat().st_nlink != 1:
            raise ValueError("Unexpected link in diagnostic cache")
        subprocess.run(["glslangValidator", "-V", "--target-env", "vulkan1.3", "--target-env", "spirv1.5",
                        "--spirv-val", "-DNANE_PROFILE_MIPS=1", *flags, "-I" + str(shared), "-o", target,
                        shared / name], check=True)
        if shutil.which("spirv-opt"):
            subprocess.run(["spirv-opt", "-O", target, "-o", target], check=True)
        subprocess.run(["spirv-val", "--target-env", "vulkan1.3", target], check=True)

    if not stages:
        raise ValueError("No model shaders found")
    with tempfile.TemporaryDirectory(dir=output, prefix="profile-") as scratch:
        if surface and not options.stream:
            surface_sources(options.surface_source.resolve(strict=True), Path(scratch))
            options.surface_source = Path(scratch)
        with ThreadPoolExecutor(max_workers=6) as pool:
            list(pool.map(compile_stage, stages))
    print("Validated", len(stages), "profile variants in", output)


if __name__ == "__main__":
    main()
