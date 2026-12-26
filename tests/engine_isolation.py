"""Catch literal dependencies on a developer checkout or a sibling game."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE = {".cpp", ".hpp", ".inl", ".h", ".c", ".glsl", ".frag", ".comp", ".vert",
          ".mesh", ".task", ".hlsl", ".py", ".ps1", ".cmd", ".cmake", ".txt"}
# A directory variable or a CLI argument can still name any user's game.
# Check concrete paths only. No game names are needed in this test.
LOCAL = re.compile(r"""(?ix)
    [a-z]:/+(?:users|gdf)/+[a-z0-9_-]
    |(?:["']|/)(?:projects|art)/+[a-z0-9_-]+(?:/+|["'])
""")


def check(root):
    problems = []
    for tree in ("src", "modules", "plugins", "shaders", "scripts", "cmake"):
        for path in (root / tree).rglob("*"):
            if path.suffix.lower() not in SOURCE or "third_party" in path.parts or not path.is_file():
                continue
            for number, line in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
                if LOCAL.search(line.replace("\\", "/")):
                    problems.append(f"{path.relative_to(root)}:{number} contains a fixed workspace path")
    if problems:
        raise SystemExit("\n".join(problems))
    print("No fixed game or developer path in the engine sources, shaders and authoring tools.")


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve(strict=True) if len(sys.argv) > 1 else ROOT)
