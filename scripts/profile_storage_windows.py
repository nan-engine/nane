"""Measure an isolated game copy via the normal MCP runtime on a private Windows desktop."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
import time

from editor_agent_playtest import run_private


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("game", type=Path, help="Standalone game copy with its manifest")
    parser.add_argument("--audio", help="VFS path of a clip in the isolated project")
    parser.add_argument("--plays", type=int, default=1, help="Number of pinned clip playbacks")
    parser.add_argument("--stream-ms", type=int, default=0, help="Stream once and request stop after this interval")
    parser.add_argument("--warmup", type=float, default=0, help="Delay before the first state query and optional playback")
    parser.add_argument("--idle", type=float, default=0, help="Seconds to hold still before movement")
    parser.add_argument("--route", type=Path, help="JSON array of key, hold_ms, delta_x and delta_y")
    parser.add_argument("--trace-content", action="store_true",
                        help="Include the largest unconfirmed and repeated VFS payloads at each boundary")
    parser.add_argument("--profile-first-frame", action="store_true",
                        help="Requires the matching SPIR-V from compile_content_profile.py")
    parser.add_argument("--profile-route", action="store_true", help="Instrument the whole specified route for an alternate entry")
    parser.add_argument("--measure-route", action="store_true",
                        help="Measure only reads completed between route start and 250 ms after release")
    parser.add_argument("--merge-trace", type=Path, action="append", default=[],
                        help="Union with another measurement of the same snapshot, resolution and profile")
    parser.add_argument("--stream-geometry", action="store_true",
                        help="Stream eligible baked geometry by the finest traced camera or shadow LOD")
    parser.add_argument("--defer-unseen", action="store_true",
                        help="Experimental. Select the tail for textures without a recorded sample")
    parser.add_argument("--capture-first-frame", action="store_true",
                        help="Save RGBA8 inside the disposable project at .nane/work/first_frame.rgba")
    parser.add_argument("--hash-first-frame", action="store_true", help="Separate comparison run with readback")
    parser.add_argument("--texture-budget-mib", type=int, default=0)
    parser.add_argument("--visibility", choices=("auto", "cpu", "gpu"), default="auto")
    parser.add_argument("--timeout", type=float, default=180)
    args = parser.parse_args()
    if sum((args.measure_route, args.profile_route, args.profile_first_frame)) > 1:
        parser.error("Select one capture window")
    root = args.game.resolve(strict=True)
    manifest = json.loads((root / "project.naneproject.json").read_bytes())
    binary = (root / manifest["executable"]).resolve(strict=True)
    if binary.parent != root or binary.suffix.lower() != ".exe":
        parser.error("Expected the executable directly in the game directory")
    if min(args.warmup, args.idle) < 0 or args.timeout <= args.idle+args.warmup or not 0 <= args.texture_budget_mib <= 4096:
        parser.error("Invalid interval or texture budget")
    route = json.loads(args.route.read_bytes()) if args.route else [{"key": "w", "hold_ms": 250}]
    env = dict(os.environ, NANE_PROFILE_STARTUP="1", NANE_PROFILE_IO_WINDOWS="1",
               NANE_PIPELINE_CACHE_DIR=str(root / ".nane/cache/vulkan"),
               NANE_HASH_FIRST_FRAME=str(int(args.hash_first_frame or args.capture_first_frame)),
               NANE_DUMP_FIRST_FRAME=str(int(args.capture_first_frame)))
    if not 0 < args.plays <= 10000 or not 0 <= args.stream_ms <= 3600000 or (args.stream_ms and args.plays != 1):
        parser.error("Invalid audio probe options")
    env.update(NANE_PROFILE_AUDIO=args.audio or "", NANE_PROFILE_PLAYS=str(args.plays),
               NANE_PROFILE_STREAM_MS=str(args.stream_ms))
    for flag in ("NANE_PROFILE_CONTENT", "NANE_PROFILE_FIRST_FRAME", "NANE_PROFILE_MIPS"):
        env[flag] = str(int(args.profile_first_frame))
    if args.profile_route or args.measure_route:
        env["NANE_PROFILE_MIPS"] = "1"
    if args.trace_content or args.profile_route or args.measure_route:
        env["NANE_PROFILE_CONTENT"] = "1"
    command = [sys.executable, "-B", str(Path(__file__).resolve()), "--private", str(binary),
               "--project", str(root), "--mcp-stdio", "--width", "1280", "--height", "720",
               "--present", "immediate", "--no-validation", "--visibility-backend", args.visibility,
               "--texture-budget-mib", str(args.texture_budget_mib)]
    result = {"game": root.name, "route": route, "snapshots": []}
    with tempfile.TemporaryFile(dir=root) as log:
        start = time.perf_counter()
        process = subprocess.Popen(command, cwd=root, env=env, stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=log)
        timeout = threading.Timer(args.timeout, process.kill)
        timeout.start()
        serial = 0

        def rpc(method, params, notification=False):
            nonlocal serial
            serial += 1
            request = {"jsonrpc": "2.0", "method": method, "params": params}
            if not notification:
                request["id"] = serial
            process.stdin.write(json.dumps(request).encode() + b"\n")
            process.stdin.flush()
            if notification:
                return None
            for line in process.stdout:
                try:
                    message = json.loads(line)
                except (ValueError, UnicodeError):
                    continue
                if not isinstance(message, dict) or message.get("id") != serial:
                    continue
                if "error" in message or message["result"].get("isError"):
                    raise RuntimeError(str(message)[:500])
                return message["result"]
            raise RuntimeError("Runtime MCP disconnected")

        def call(tool, **arguments):
            return rpc("tools/call", {"name": tool, "arguments": arguments})

        def sample(label, coverage=False, boundary=None):
            options = {"content_window": boundary} if boundary else {}
            data = call("debug.get_state", model_draws=coverage or (args.trace_content and not args.measure_route),
                        **options)["structuredContent"]
            now = time.perf_counter()
            render = data["render"]
            row = {"label": label, "elapsed_ms": round((now-start)*1000, 3),
                   "camera": data["camera"], "storage": data.get("storage"),
                   "audio": data.get("audio_hardware_output"),
                   "render": {name: render.get(name) for name in ("visibility_backend",
                       "textures_reduced", "texture_budget_bytes", "texture_resident_bytes",
                       "texture_evictions", "upload_high_water_bytes", "assets_pending")}}
            result["snapshots"].append(row)
            return row

        try:
            rpc("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                               "clientInfo": {"name": "storage", "version": "1"}})
            rpc("notifications/initialized", {}, True)
            rpc("tools/list", {})
            time.sleep(args.warmup)
            first = sample("ready")
            if args.idle:
                time.sleep(3)
                a = sample("idle_start")
                time.sleep(args.idle)
                b = sample("idle_end")
                if a["storage"] and b["storage"]:
                    result["idle_delta"] = {k: b["storage"][k]-a["storage"][k]
                                            for k in ("opens", "reads", "bytes")}
            previous = sample("route_start", boundary="begin") if args.measure_route else first
            for index, step in enumerate(route):
                hold = float(step["hold_ms"])/1000
                if not 0 <= hold <= args.timeout:
                    raise ValueError("Invalid step duration")
                if "key" in step:
                    call("input.key", key=step["key"], action="down")
                if "delta_x" in step or "delta_y" in step:
                    call("input.mouse_move", delta_x=step.get("delta_x", 0), delta_y=step.get("delta_y", 0))
                if not index:
                    for attempt in range(10):
                        row = sample("control")
                        if row["camera"] != previous["camera"]:
                            result["camera_response_ms"] = row["elapsed_ms"]
                            break
                time.sleep(hold)
                previous = sample(f"step_{index}")
                call("input.release_all")
            if args.audio:
                while True:
                    row = sample("audio")
                    probe = row["storage"]["playback"]
                    if probe["error"] or probe["failures"]:
                        raise RuntimeError(str(probe))
                    if probe["plays"] == probe["target"]:
                        result["playback"] = probe
                        break
                    result["snapshots"].pop()
                    time.sleep(.1)
            time.sleep(.25)
            settled = (sample("settled", True, "end") if args.measure_route else
                       sample("settled", args.profile_first_frame or args.profile_route))
            # A slow first submission may still be in flight. Ask for its
            # completed feedback without extending the frozen measurement.
            proof = "route_window" if args.measure_route else "launch"
            if args.profile_first_frame or args.measure_route:
                deadline = min(start + args.timeout - 1, time.perf_counter() + 10)
                while time.perf_counter() < deadline:
                    launch = settled["storage"][proof]
                    if launch["through_frame"] and launch["completed_frame"] == launch["through_frame"]:
                        break
                    result["snapshots"].pop()
                    time.sleep(.1)
                    settled = sample("settled", True)
            if args.audio:
                probe = settled["storage"]["playback"]
                result["playback"] = probe
                if (not args.stream_ms and probe["clip_block_reads"]) or probe["clip_bytes_after_stop"]:
                    raise RuntimeError("Unexpected content read: " + str(probe))
            call("engine.quit")
            process.stdin.close()
            if process.wait(20):
                raise RuntimeError("Game did not exit successfully")
        finally:
            timeout.cancel()
            timeout.join()
            if process.poll() is None:
                process.kill()
                process.wait()
            process.stdin.close()
            process.stdout.close()
            log.seek(0)
            report = log.read().decode("utf-8", "replace")
            if process.returncode:
                print(report[-1500:], file=sys.stderr)
        result["startup_ms"] = {stage: float(ms) for ms, stage in
                                re.findall(r"(?m)^startup\s+([\d.]+) ms  ([^\r\n]+)", report)}
        if args.capture_first_frame and "Saved first frame RGBA" not in report:
            raise RuntimeError("The first frame capture was not written")
        if args.hash_first_frame or args.capture_first_frame:
            result["first_frame"] = re.findall(r"First frame RGBA ([^\r\n]+)", report)
        if args.profile_first_frame or args.measure_route:
            launch = result["snapshots"][-1]["storage"][proof]
            if launch["confirmed"] > launch["bytes"]:
                raise RuntimeError("Invalid coverage")
            result[proof] = launch
            if not launch["through_frame"] or launch["completed_frame"] != launch["through_frame"]:
                raise RuntimeError("GPU coverage did not reach the selected frame")
        if args.profile_first_frame or args.profile_route:
            storage = settled["storage"]
            plan = {"version": 1, "width": 1280, "height": 720, "content": storage["content_identity"],
                    "entry_eyes": [first["camera"]["position"]],
                    "defer_unseen": args.defer_unseen, "stream_geometry": args.stream_geometry, "texture_levels": dict(storage["texture_levels"]),
                    "model_levels": dict(storage["model_levels"]), "shared": storage.get("shared", [])}
            for source in args.merge_trace:
                other = json.loads(source.read_bytes())["startup_trace"]
                if any(other[k] != plan[k] for k in ("content", "version", "width", "height")):
                    raise ValueError("Incompatible startup trace")
                for eye in other.get("entry_eyes", []):
                    if eye not in plan["entry_eyes"]:
                        plan["entry_eyes"].append(eye)
                plan["shared"] = list(dict.fromkeys(plan["shared"] + other.get("shared", [])))[:4096]
                for key in ("texture_levels", "model_levels"):
                    for name, levels in other[key].items():
                        plan[key][name] = plan[key].get(name, 0) | levels
            result["startup_trace"] = plan
        print(json.dumps(result, ensure_ascii=True))


if __name__ == "__main__":
    if sys.argv[1:2] == ["--private"]:
        sys.exit(run_private(sys.argv[2:], os.getcwd()))
    main()
