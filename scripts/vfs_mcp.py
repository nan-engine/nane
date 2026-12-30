"""Project-scoped Dev V2 MCP. The native process holds no DLL or store handles between calls."""
import argparse
import json
from pathlib import Path
import subprocess
from editor_agents_mcp import serve, schema, TEXT, COUNT

PATH = {"path": dict(TEXT, description="Virtual path relative to assets/, as returned by vfs.list")}
SCOPE = {**PATH, "uuid": dict(TEXT, description="Address a single scene or prefab node by stable UUID")}
READ = {**SCOPE, "pointer": dict(TEXT, description="Optional JSON Pointer relative to the selected document or node")}
WRITE = {**SCOPE, "expected": {"type": ["string", "null"], "description":
         "revision from read_json for the same scope. null is create-only."}}
PATCH = {"type": "array", "maxItems": 1024, "items": {"type": "object",
         "properties": {"op": {"enum": ["add", "remove", "replace", "test"]}, "path": TEXT, "value": {}},
         "required": ["op", "path"], "additionalProperties": False}}
PAGE = {"offset": COUNT, "limit": {"type": "integer", "minimum": 1, "maximum": 1000}}
TOOLS = {
    "list": schema("List typed VFS entries and document revisions. Filter by prefix, substring or kind.",
                   {"prefix": TEXT, "kind": TEXT, "search": TEXT, **PAGE}),
    "read_json": schema("Read persisted JSON with revision. Use pointer /nodes with limit or uuid for large scenes.",
                        {**READ, **PAGE}, ["path"]),
    "diff": schema("Preview JSON Patch from the current value to a proposed value. Does not save.",
                   {**READ, "value": {}}, ["path", "value"]),
    "patch_json": schema("Apply RFC 6902 operations with revision checking. Use uuid and the node revision for independent edits.",
                         {**WRITE, "patch": PATCH}, ["path", "expected", "patch"]),
    "write_json": schema("Replace a document or one UUID node. Use expected null for a new document. Models and textures require import.",
                         {**WRITE, "value": {}}, ["path", "expected", "value"]),
    "transaction": schema("Publish edits together or none. Each edit must include either value or patch, and expected.",
                          {"edits": {"type": "array", "minItems": 1, "maxItems": 256,
                           "items": {"type": "object", "properties": {**WRITE, "value": {}, "patch": PATCH},
                                     "required": ["path", "expected"], "additionalProperties": False}}}, ["edits"]),
}


class Project:
    def __init__(self, root, cooker, projects=False):
        self.projects = projects
        self.root = root.resolve(strict=True)
        self.cooker = cooker.resolve(strict=True)

    def tool(self, action, args):
        if action not in TOOLS or not isinstance(args, dict) or set(args) - TOOLS[action]["inputSchema"]["properties"].keys():
            raise ValueError("Unknown tool or argument")
        project = self.root
        if self.projects:
            name = args.pop("project", None)
            if not isinstance(name, str) or not name or name in (".", "..") or any(c in name for c in "/\\:"):
                raise ValueError("Choose a project directory name under the configured projects root")
            project = (self.root / name).resolve(strict=True)
            if project.parent != self.root or project.name != name:
                raise ValueError("Invalid or redirected project")
        request = json.dumps({"name": "vfs." + action, "arguments": args}, ensure_ascii=False, allow_nan=False).encode()
        if len(request) > 128 * 1024 * 1024:
            raise ValueError("Request exceeds 128 MiB")
        try:
            proc = subprocess.run([self.cooker, "--vfs-json", project], input=request,
                                  capture_output=True, timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
        except subprocess.TimeoutExpired as error:
            raise ValueError("Timeout. Check the persisted revision before retrying.") from error
        if not proc.stdout:
            raise ValueError(f"Native VFS failed ({proc.returncode}): " + proc.stderr[:512].decode(errors="replace"))
        reply = json.loads(proc.stdout)
        if proc.returncode or "error" in reply:
            raise ValueError(reply.get("error", "VFS operation failed"))
        return reply


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--project", type=Path)
    group.add_argument("--projects-root", type=Path)
    engine = Path(__file__).resolve().parents[1]
    installed = engine / "bin/nane_content_cooker.exe"
    parser.add_argument("--cooker", type=Path, default=installed if installed.is_file() else
                        engine / "build/windows-release/bin/nane_content_cooker.exe")
    options = parser.parse_args()
    if options.projects_root:
        for tool in TOOLS.values():
            schema_args = tool["inputSchema"]
            schema_args["properties"]["project"] = dict(TEXT, description="Project folder name under the configured root")
            schema_args["required"].append("project")
    serve(Project(options.project or options.projects_root, options.cooker, bool(options.projects_root)),
          prefix="vfs.", server="nane-vfs", tools=TOOLS)
