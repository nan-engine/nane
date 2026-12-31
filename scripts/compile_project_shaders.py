"""Install and validate individual Nane shader stages without a C++ build."""
import argparse
import concurrent.futures
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile


def unique(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"Duplicate shader manifest key: {key}")
        result[key] = value
    return result


def safe(path):
    return isinstance(path, str) and len(path) <= 512 and all(
        re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9_.-]{0,254}", name)
        and not name.endswith(".") and not Path(name).is_reserved()
        for name in path.split("/"))


def local(root, relative):
    path = root / relative
    if path.resolve() != path or path.is_symlink():
        raise ValueError(f"Redirected project path: {path}")
    return path


def shader_manifest(project):
    binary = local(project, "assets/shaders/stages.nane")
    if binary.is_file() or local(project, "assets/store.nane").is_dir():
        return binary
    return local(project, "assets/shaders/stages.json")


def decode_manifest(path, data):
    if len(data) > 256 * 1024:
        raise ValueError("Shader manifest exceeds 256 KiB")
    if path.suffix != ".nane":
        return json.loads(data, object_pairs_hook=unique)
    if len(data) < 14 or data[:8] != b"NANESHD1":
        raise ValueError("Invalid shader index header")
    stages, programs, tones = struct.unpack_from("<HHH", data, 8)
    if stages > 1024 or programs > 16384 or tones > 256:
        raise ValueError("Invalid shader index counts")
    offset = 14

    def number():
        nonlocal offset
        if offset + 2 > len(data):
            raise ValueError("Truncated shader index")
        value, = struct.unpack_from("<H", data, offset)
        offset += 2
        return value

    def token():
        nonlocal offset
        length = number()
        if not 0 < length <= 512 or offset + length > len(data):
            raise ValueError("Invalid shader index string")
        offset += length
        return data[offset - length:offset].decode("utf-8")

    result = {"version": 1, "stages": unique((token(), token()) for _ in range(stages))}
    if programs:
        result["programs"] = [number() for _ in range(programs)]
    if tones:
        result["tone_mappers"] = [token() for _ in range(tones)]
    if offset != len(data):
        raise ValueError("Trailing shader index bytes")
    return result


def encode_manifest(path, data):
    if path.suffix != ".nane":
        return (json.dumps(data, indent=2) + "\n").encode()
    stages = data["stages"]
    programs, tones = data.get("programs", []), data.get("tone_mappers", [])
    if len(stages) > 1024 or len(programs) > 16384 or len(tones) > 256:
        raise ValueError("Invalid shader index counts")
    result = bytearray(struct.pack("<8sHHH", b"NANESHD1", len(stages), len(programs), len(tones)))

    def token(text):
        raw = text.encode("utf-8")
        if not 0 < len(raw) <= 512:
            raise ValueError("Invalid shader index string")
        result.extend(struct.pack("<H", len(raw)))
        result.extend(raw)

    for key, value in sorted(stages.items()):
        token(key)
        token(value)
    for index in programs:
        result.extend(struct.pack("<H", index))
    for name in tones:
        token(name)
    if len(result) > 256 * 1024:
        raise ValueError("Shader index exceeds 256 KiB")
    return bytes(result)


def tool(name):
    executable = shutil.which(name)
    if not executable and "VULKAN_SDK" in os.environ:
        sdk = Path(os.environ["VULKAN_SDK"]) / "Bin" / (name + ".exe")
        if sdk.is_file():
            return str(sdk)
    if not executable:
        raise RuntimeError(f"{name} is required. Install Vulkan SDK or add its Bin to PATH.")
    return executable


def save(path, data):
    # Stage on the destination volume so replace is atomic even for external projects.
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".nane-stage-", delete=False) as tmp:
        temporary = Path(tmp.name)
    try:
        temporary.write_bytes(data)
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def validate_binary(validator, path):
    size = path.stat().st_size
    if size < 20 or size % 4 or size > 16 * 1024 * 1024:
        raise ValueError(f"Invalid SPIR-V size: {path}")
    subprocess.run([validator, "--target-env", "vulkan1.3", path], check=True)
    # A valid module for another stage still cannot replace this pipeline slot.
    models = {".vert": 0, ".frag": 4, ".comp": 5, ".task": 5364, ".mesh": 5365}
    expected = models[path.suffixes[-2]]
    data = path.read_bytes()
    offset = 20
    while offset < len(data):
        word, = struct.unpack_from("<I", data, offset)
        size = (word >> 16) * 4
        if not size or offset + size > len(data):
            break
        if word & 0xffff == 15 and size >= 20:
            model, = struct.unpack_from("<I", data, offset+4)
            if model == expected and data[offset+12:offset+17] == b"main\0":
                return
        offset += size
    raise ValueError(f"Missing matching SPIR-V main entry point in {path}")



# The material library is a set of ordinary fragment stage overrides. Only
# model passes use it. Depth, visibility and shadow pipelines keep their ABI.
PROGRAM_DIRECTORY = "nane_materials/"
PROGRAM_STAGE = re.compile(
    r"(?:(batch_shared|batch|mesh|resolve_spom|spom)_)?"
    r"(editor_model(?:_aa)?)(?:_(transparent|wboit|equal|opaque))?(_sss)?\.frag\.spv$")


def material_slots(project, engine=None):
    if local(project, "assets/store.nane").is_dir():
        engine = engine or Path(__file__).resolve().parents[1]
        tool_name = "nane_content_cooker.exe" if os.name == "nt" else "nane_content_cooker"
        locations = ("bin", "build/windows-release/bin", "build/windows-debug/bin", "build/linux-release/bin")
        cooker = next((engine / folder / tool_name for folder in locations
                       if (engine / folder / tool_name).is_file()), None)
        if cooker is None:
            raise ValueError("The engine content cooker is required for binary project bindings")
        doc = json.loads(subprocess.check_output([cooker, "--shader-slots", project]), object_pairs_hook=unique)
    else:
        path = local(project, "assets/config/bindings.json")
        if not path.is_file():
            return {}
        if path.stat().st_size > 4 * 1024 * 1024:
            raise ValueError("Project bindings exceed 4 MiB")
        doc = json.loads(path.read_bytes(), object_pairs_hook=unique)
    if (not isinstance(doc, dict) or type(doc.get("version")) is not int or doc["version"] != 1
            or not isinstance(doc.get("slots"), dict) or len(doc["slots"]) > 16384):
        raise ValueError("Expected version 1 project bindings with a slots object")
    slots = {}
    for key, spec in doc["slots"].items():
        if not isinstance(spec, dict):
            raise ValueError(f"Invalid binding for {key}")
        if spec.get("type") != "shader":
            continue
        index = spec.get("value")
        if (type(index) is not int or not 1 <= index <= 65535 or index in slots
                or len(key) > 127 or not re.fullmatch(r"[A-Za-z0-9_.-]+", key)):
            raise ValueError(f"Invalid or duplicate shader number for {key}")
        slots[index] = key
    return dict(sorted(slots.items()))


def material_header(project, folder, slots, create=()):
    # Use stable numeric filenames. Renaming a label does not rename source files.
    includes, calls = [], []
    for index, key in slots.items():
        relative = f"materials/{index}.glsl"
        path = local(project, "shaders/" + relative)
        if not path.is_file():
            if index not in create:
                raise ValueError(f"Missing source for {key}. Restore the project file {path}")
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open("x", encoding="utf-8", newline="\n") as script:
                script.write("// " + key + "\nvoid NANE_MATERIAL(inout NaneMaterial m) {\n"
                             "    m.baseColor = mix(m.baseColor, m.baseColor.bgr, clamp(m.parameter, 0.0, 1.0));\n"
                             "}\n")
            print(f"Created {path} for {key}")
        includes.extend([f"#define NANE_MATERIAL naneProgram{index}",
                         f'#include "{relative}"', "#undef NANE_MATERIAL"])
        calls.append(f"    if (id == {index}u) {{ naneProgram{index}(m); return; }}")
    header = folder / "nane_material_programs.glsl"
    header.write_text("\n".join(includes + ["void naneShadeMaterial(uint id, inout NaneMaterial m) {"]
                                + calls + ["}", ""]), encoding="utf-8")
    return header


def material_recipe(key):
    surface_batch = key.startswith("surface_batch_")
    prefix, stem, pass_name, sss = PROGRAM_STAGE.fullmatch(
        key.removeprefix("surface_") if surface_batch else key).groups()
    flags = ["NANE_PROJECT_MATERIALS"]
    if surface_batch:
        stem = "surface_" + prefix + "_" + stem
    elif prefix in ("batch", "batch_shared"):
        flags.append("NANE_STATIC_BATCH")
        if prefix == "batch_shared":
            flags.append("NANE_SHARED_MAPS")
    if prefix == "mesh":
        flags.append("NANE_MESH_FRAGMENT")
    if prefix in ("spom", "resolve_spom"):
        flags.append("NANE_SPOM")
    if prefix == "resolve_spom":
        flags.append("NANE_SPOM_RESOLVE")
    if sss:
        flags.append("NANE_SSS_OUTPUT")
    if pass_name in ("opaque", "equal"):
        flags.append(f"NANE_{pass_name.upper()}_EARLY_Z")
    elif pass_name:
        stem += "_" + pass_name
    return stem + ".frag", [f"-D{flag}=1" for flag in flags]


def select_materials(project, stock, stages, slots):
    owned = {key for key, rel in stages.items() if rel == PROGRAM_DIRECTORY + key and PROGRAM_STAGE.fullmatch(key)}
    if not slots:
        if not owned:
            raise ValueError("Create a shader slot in project bindings first")
        for key in owned:
            del stages[key]
        return
    project_file = local(project, "project.naneproject.json")
    if project_file.is_file() and json.loads(project_file.read_bytes()).get("surface_shader"):
        raise ValueError("Build this project's custom surface family with material_header() instead")
    variants = sorted(p.name for p in stock.glob("*.frag.spv") if PROGRAM_STAGE.fullmatch(p.name))
    if not variants:
        raise ValueError("The SDK has no model fragment stages")
    for key in variants:
        if key in stages and key not in owned:
            raise ValueError(f"Existing stage mapping conflicts with the material library: {key}")
        stages[key] = PROGRAM_DIRECTORY + key


def compile_materials(project, shared, folder, slots, work, compiler, validator, create):
    material_header(project, folder, slots, create=create)
    optimizer = tool("spirv-opt")

    def compile_one(item):
        output, key = item
        source, flags = material_recipe(key)
        target = folder / key
        subprocess.run([compiler, "-V", "--target-env", "vulkan1.3", "--target-env", "spirv1.5",
                        "--spirv-val", f"-I{folder}", f"-I{project / 'shaders'}", f"-I{shared}",
                        *flags, "-o", target, shared / source], check=True)
        subprocess.run([optimizer, "-O", target, "-o", target], check=True)
        validate_binary(validator, target)
        return output, target, shared / source, None

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
        return list(pool.map(compile_one, work.items()))


# The same exposed HDR signal can reach the display through any of these paths.
TONE_DIR = "tone_mappers/"
TONE_STAGES = {
    "composite.frag.spv": ("composite.frag", []),
    "tonemap.frag.spv": ("tonemap.frag", []),
    "tonemap_quad.frag.spv": ("tonemap.frag", ["-DNANE_QUAD=1"]),
    "motion_blur_scene.frag.spv": ("motion_blur.frag", ["-DNANE_MOTION_BLUR_RECONSTRUCTED=0"]),
    "motion_blur_reconstructed.frag.spv": ("motion_blur.frag", ["-DNANE_MOTION_BLUR_RECONSTRUCTED=1"]),
    "smaa_neighborhood.frag.spv": ("smaa_neighborhood.frag", []),
    "smaa_neighborhood_blurred.frag.spv": ("smaa_neighborhood.frag", ["-DNANE_SMAA_BLURRED_SOURCE=1"]),
    "smaa_temporal_resolve.frag.spv": ("smaa_temporal_resolve.frag", []),
}


def tone_sources(project):
    directory = local(project, "shaders/tone_mappers")
    sources = {}
    for source in sorted(directory.glob("*.glsl")):
        if not re.fullmatch(r"[a-z0-9_-]{1,55}", source.stem) or not safe(source.name):
            raise ValueError(f"Invalid tone mapper name: {source.name}")
        path = local(project, source.relative_to(project))
        if not path.is_file():
            raise ValueError(f"Missing tone mapper file: {source}")
        sources["project." + source.stem] = path.read_bytes()
    if not 1 <= len(sources) <= 256:
        raise ValueError("Provide 1 to 256 shaders/tone_mappers/<name>.glsl files, or use --clear-tone-mappers")
    return dict(sorted(sources.items()))


def compile_tones(project, shared, folder, sources, work, compiler, validator):
    includes, cases = [], []
    for index, token in enumerate(sources, 3):
        name = token.removeprefix("project.")
        includes.extend([f"#define NANE_TONE_MAP naneTone{index}",
                         f'#include "tone_mappers/{name}.glsl"', "#undef NANE_TONE_MAP"])
        cases.append(f"    if (id == {index}u) return naneTone{index}(rgb);")
    (folder / "nane_tone_mappers.glsl").write_text("\n".join(
        includes + ["vec3 naneProjectToneMap(uint id, vec3 rgb) {"] + cases +
        ["    return rgb;", "}", ""]), encoding="utf-8")
    completed = []
    for output, key in work.items():
        source, flags = TONE_STAGES[key]
        target = folder / key
        subprocess.run([compiler, "-V", "--target-env", "vulkan1.3", "--target-env", "spirv1.5",
                        "--spirv-val", "-DNANE_PROJECT_TONE_MAPPERS=1", f"-I{folder}",
                        f"-I{project / 'shaders'}", f"-I{shared}", f"-I{shared / 'third_party/smaa'}",
                        *flags, "-o", target, shared / source], check=True)
        validate_binary(validator, target)
        completed.append((output, target, shared / source, None))
    return completed


def run(args):
    project = args.project.resolve(strict=True)
    engine = args.engine.resolve(strict=True)
    shared = engine / "shaders"
    if not (project / "assets").is_dir() or project == engine:
        raise ValueError("Provide a game directory containing assets.")
    stock = next((p for p in (engine / "bin/shaders", shared / "spv") if p.is_dir()), None)
    if stock is None or not shared.is_dir():
        raise ValueError(f"Missing shader SDK in {engine}")
    manifest = shader_manifest(project)
    before = manifest.read_bytes() if manifest.is_file() else None
    if before is not None and len(before)>256*1024:
        raise ValueError("Shader manifest exceeds 256 KiB")
    data = decode_manifest(manifest,before) if before is not None else {"version": 1, "stages": {}}
    if (not isinstance(data, dict) or set(data) - {"programs", "tone_mappers"} != {"version", "stages"}
            or type(data["version"]) is not int or data["version"] != 1 or not isinstance(data["stages"], dict)):
        raise ValueError("Expected version 1 and stages object")
    stages = data["stages"]
    names = data.get("tone_mappers", [])
    if (not isinstance(names, list) or len(names) > 256
            or any(not isinstance(key, str) or not re.fullmatch(r"project\.[a-z0-9_-]{1,55}", key)
                   for key in names) or sorted(set(names)) != names
            or ("tone_mappers" in data and not names)):
        raise ValueError("Invalid project tone mapper registry")
    owns_tones = {k for k in TONE_STAGES if stages.get(k) == TONE_DIR + k}
    if owns_tones != (set(TONE_STAGES) if names else set()):
        raise ValueError("Incomplete tone mapper library")
    sources = {}
    if args.tone_mappers:
        sources = tone_sources(project)
        for key in TONE_STAGES:
            if key in stages and key not in owns_tones:
                raise ValueError(f"Tone mapper conflicts with custom stage: {key}")
            stages[key] = TONE_DIR + key
        data["tone_mappers"] = names = list(sources)
    if args.clear_tone_mappers:
        if not names:
            raise ValueError("No tone mapper library to remove")
        del data["tone_mappers"]
        for key in owns_tones:
            del stages[key]
        names = []
    declared = data.get("programs", [])
    if (not isinstance(declared, list) or len(declared) > 16384
            or any(type(i) is not int or not 1 <= i <= 65535 for i in declared)
            or sorted(set(declared)) != declared):
        raise ValueError("Expected ascending unique program numbers in [1,65535]")
    if args.list:
        for key in sorted(p.name for p in stock.glob("*.spv")
                          if re.search(r"\.(?:vert|frag|comp|mesh|task)\.spv$", p.name)):
            print(f"{key} -> {stages[key]}" if key in stages else key)
        return
    if args.check:
        if declared != list(material_slots(project, engine)):
            raise ValueError("The compiled material programs do not match the catalog. Rebuild the project shaders.")
        if declared and "editor_model.frag.spv" not in stages:
            config = local(project, "project.naneproject.json")
            if not config.is_file() or not json.loads(config.read_bytes()).get("surface_shader"):
                raise ValueError("Material programs require model stage overrides or a custom surface family")
    slots = {}
    if args.materials:
        slots = material_slots(project, engine)
        select_materials(project, stock, stages, slots)
        if slots:
            data["programs"] = list(slots)
        else:
            data.pop("programs", None)
    if args.unbind in owns_tones or args.only in owns_tones:
        raise ValueError("Use --tone-mappers or --clear-tone-mappers for the complete display library")
    if args.unbind:
        if args.unbind not in stages:
            raise ValueError("No such project stage")
        if stages[args.unbind] == PROGRAM_DIRECTORY + args.unbind:
            raise ValueError("Remove shader slots and run --materials to detach the generated library")
        del stages[args.unbind]
        if manifest.read_bytes() != before:
            raise ValueError("Shader manifest changed. Retry.")
        save(manifest, encode_manifest(manifest,data))
        print(f"Removed mapping for {args.unbind}. Project sources and binaries were preserved.")
        return
    if args.bind:
        key, delimiter, source = args.bind.partition("=")
        if not delimiter or not source or key in stages:
            raise ValueError("Use --bind stage.frag.spv=local/file.frag for a new mapping")
        stages[key] = source + ".spv"
    if (not stages and not args.check and not args.materials and not args.clear_tone_mappers) or len(stages)>1024 or (args.only and args.only not in stages):
        raise ValueError("Missing, empty or invalid stage selection")
    updated = encode_manifest(manifest,data)
    if (args.bind or args.materials or args.tone_mappers) and len(updated)>256*1024:
        raise ValueError("Updated manifest would exceed 256 KiB")
    work = {}
    programs = {}
    tone_work = {}
    checked_programs = False
    aliases = {}
    for key, relative in stages.items():
        if (not safe(key) or "/" in key or not (stock / key).is_file() or not safe(relative)
                or not re.search(r"\.(?:vert|frag|comp|mesh|task)\.spv$", key)
                or Path(relative).suffixes[-2:] != Path(key).suffixes[-2:]):
            raise ValueError(f"Unknown stage, invalid path or mismatched extension: {key} -> {relative}")
        if aliases.setdefault(relative.casefold(), relative) != relative:
            raise ValueError(f"Inconsistent output path spelling: {relative}")
        owned = relative == PROGRAM_DIRECTORY + key and PROGRAM_STAGE.fullmatch(key)
        if relative.casefold().startswith(PROGRAM_DIRECTORY) and not owned:
            raise ValueError(f"Directory {PROGRAM_DIRECTORY} is reserved for material stages")
        tone = key in TONE_STAGES and relative == TONE_DIR + key and bool(names)
        if relative.casefold().startswith(TONE_DIR) and not tone:
            raise ValueError("The tone_mappers directory is reserved for generated display stages")
        if args.clear_tone_mappers or (args.tone_mappers and not tone):
            continue
        if args.materials and not owned:
            continue
        if args.only and key != args.only:
            continue
        if args.bind and key != args.bind.partition("=")[0]:
            continue
        output = local(project, "assets/shaders/" + relative)
        if tone and not args.check:
            tone_work[output] = key
            continue
        if owned and not args.materials and not checked_programs:
            if declared != list(material_slots(project, engine)):
                raise ValueError("Material bindings changed. Rebuild using --materials.")
            checked_programs = True
        if owned and not args.check:
            if args.bind:
                raise ValueError("Use --materials to compile the material library")
            programs[output] = key
            continue
        source = local(project, "shaders/" + relative[:-4])
        if args.bind and output.exists() and not source.is_file():
            raise ValueError(f"Cannot replace binary without its project source: {output}")
        work[output] = (source, shared / key[:-4])
    if args.clear_tone_mappers:
        if manifest.read_bytes() != before:
            raise ValueError("Shader manifest changed. Retry.")
        save(manifest, updated)
        return
    validate = tool("spirv-val")
    if args.check:
        for path in work:
            validate_binary(validate, path)
        print(f"Validated {len(work)} project shader(s).")
        return
    compiler = tool("glslangValidator")
    with tempfile.TemporaryDirectory(prefix="nane-shaders-") as folder:
        scratch = Path(folder)
        completed = []
        if programs:
            if not args.materials:
                slots = material_slots(project, engine)
                if not slots:
                    raise ValueError("Missing shader slots. Use --materials to detach the material library.")
            # A lost source must never silently replace a working program with a starter.
            create = slots.keys() - set(declared) if args.materials else ()
            completed = compile_materials(project, shared, scratch, slots, programs, compiler, validate, create)
        if tone_work:
            sources = sources or tone_sources(project)
            if list(sources) != names:
                raise ValueError("Tone mappers changed. Rebuild using --tone-mappers.")
            completed.extend(compile_tones(project, shared, scratch, sources, tone_work, compiler, validate))
        for i, (output, (source, template)) in enumerate(work.items()):
            create = not source.is_file()
            if create and not (args.bind and template.is_file()):
                raise ValueError(f"Provide the project source {source}. Variant stages may require defines.")
            target = scratch / (str(i) + "".join(output.suffixes[-2:]))
            # Compile from a temporary copy to give project includes precedence over SDK defaults.
            candidate = source
            if create:
                candidate = scratch / source.name
                shutil.copyfile(template, candidate)
            subprocess.run([compiler, "-V", "--target-env", "vulkan1.3", "--target-env", "spirv1.5",
                            "--spirv-val", f"-I{project / 'shaders'}", f"-I{shared}",
                            f"-I{shared / 'third_party/smaa'}", "-o", target, candidate], check=True)
            validate_binary(validate, target)
            if args.bind and output.exists() and output.read_bytes() != target.read_bytes():
                raise ValueError(f"Conflicting binary. Choose a new output or edit the manifest: {output}")
            completed.append((output, target, source, candidate if create else None))
        if tone_work and sources != tone_sources(project):
            raise ValueError("Tone mapper sources changed during compilation. Retry.")
        if (programs or args.materials) and slots != material_slots(project, engine):
            raise ValueError("Material slots changed during compilation. Retry.")
        if (manifest.read_bytes() if manifest.exists() else None) != before:
            raise ValueError("Shader manifest changed during compilation. Retry.")
        # Preserve the last good binaries when any source fails to compile or validate.
        for output, target, source, template in completed:
            if template:
                source.parent.mkdir(parents=True, exist_ok=True)
                with source.open("xb") as stream:
                    stream.write(template.read_bytes())
            save(output, target.read_bytes())
            print(f"{source} -> {output}")
        if args.bind or args.materials or args.tone_mappers:
            save(manifest, updated)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("project", type=Path)
    parser.add_argument("--engine", type=Path, default=Path(__file__).resolve().parents[1])
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--bind", metavar="STAGE=SOURCE", help="Add one stage, copying the SDK template if needed")
    group.add_argument("--unbind", metavar="STAGE", help="Restore the built-in stage without deleting files")
    group.add_argument("--list", action="store_true", help="List available stage keys and active mappings")
    group.add_argument("--only", metavar="STAGE", help="Build only this existing stage")
    group.add_argument("--materials", action="store_true", help="Build the model shader variants for all shader slots")
    group.add_argument("--tone-mappers", action="store_true", help="Build all shaders/tone_mappers/*.glsl")
    group.add_argument("--clear-tone-mappers", action="store_true", help="Detach project display stages without deleting files")
    group.add_argument("--check", action="store_true", help="Validate prebuilt project binaries without writing")
    try:
        run(parser.parse_args())
    except (ValueError, OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        print(f"Project shaders: {exc}", file=sys.stderr)
        sys.exit(1)
