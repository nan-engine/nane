"""Aggregate non-overlapping measurement windows from profile_storage_windows.py."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path


def summarize(windows):
    totals = Counter()
    groups = defaultdict(Counter)
    unassigned = Counter()
    scenarios = defaultdict(Counter)
    identity = None
    fields = ("bytes", "confirmed", "repeated", "completed")

    def accumulate(target, row):
        if any(type(row[key]) is not int or row[key] < 0 for key in fields):
            raise ValueError("Invalid byte count")
        if max(row["confirmed"], row["repeated"]) > row["bytes"]:
            raise ValueError("Invalid coverage")
        target.update({k: row[k] for k in fields})

    for sample in windows:
        if ("launch" in sample) == ("route_window" in sample):
            raise ValueError("Expected a single frozen interval")
        launch = "launch" in sample
        proof = sample["launch" if launch else "route_window"]
        if not proof["through_frame"] or proof["completed_frame"] != proof["through_frame"]:
            raise ValueError("Incomplete GPU feedback")
        keys = ("build", "content", "rules", "profile")
        signature = {key: proof[key] for key in keys}
        if identity is None:
            identity = signature
        if identity != signature or (totals["runs"] and groups.keys() != proof["chunks"].keys()):
            raise ValueError("Content, layout, profile or chunk set changed")
        for key, row in proof["chunks"].items():
            accumulate(groups[key], row)
        accumulate(unassigned, proof["unassigned"])
        rows = [*proof["chunks"].values(), proof["unassigned"]]
        if proof["overhead"] < proof["index_bytes"] or proof["index_bytes"] < 0:
            raise ValueError("Invalid shared overhead")
        for key in ("bytes", "confirmed", "repeated"):
            expected = sum(row[key] for row in rows)
            if key == "bytes":
                expected += proof["overhead"]
            if proof[key] != expected:
                raise ValueError("Unbalanced " + key)
        name = "launch" if launch else json.dumps(sample["route"], sort_keys=True, separators=(",", ":"))
        data = {key: proof[key] for key in ("bytes", "confirmed", "overhead", "index_bytes", "reads", "repeated")}
        totals.update(data, runs=1)
        scenarios[name].update(data, runs=1)
    if identity is None:
        raise ValueError("No samples")

    def metrics(values):
        size = values["bytes"]
        return dict(values, ratio=values["confirmed"] / size if size else None, unknown=size-values["confirmed"])

    measured = {k: metrics(v) for k, v in groups.items() if v["bytes"]}
    passed = sum(v["confirmed"] * 5 >= v["bytes"] * 3 for v in measured.values())
    return dict(identity, passed=passed, measured=len(measured),
                majority=passed * 2 > len(measured) if measured else None,
                weighted=metrics(totals), unassigned=metrics(unassigned),
                chunks=measured, memory_only=[k for k, v in groups.items() if not v["bytes"] and v["completed"]],
                inactive=[k for k, v in groups.items() if not v["bytes"] and not v["completed"]],
                exceptions=sorted((k for k,v in measured.items() if v["confirmed"] * 5 < v["bytes"] * 3),
                                  key=lambda k: -measured[k]["unknown"]),
                scenarios={k: metrics(v) for k, v in scenarios.items()})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path)
    args = parser.parse_args()
    paths = [p.resolve(strict=True) for p in args.files]
    if len(paths) != len(set(paths)):
        parser.error("Duplicate result path")
    print(json.dumps(summarize(json.loads(path.read_bytes()) for path in paths), indent=2))


if __name__ == "__main__":
    main()
