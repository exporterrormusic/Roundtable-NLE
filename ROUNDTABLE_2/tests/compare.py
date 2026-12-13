"""Compare outcomes by test name, including skips, across two complete local runs."""
import json
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1] / "validation"
SUITES = ("timeline timeline_edit project_format audio audiofx audio_mix_stream "
          "audio_sync_match playback_scheduler transport export_plan export comfy_workflow").split()


def load(prefix):
    directory = max(ROOT.glob(prefix + "-*"), key=lambda path: path.stat().st_mtime, default=None)
    if not directory or not (directory / "summary.csv").is_file():
        raise SystemExit(f"Missing or incomplete {prefix} results. Run tests/reference.ps1 first.")
    print(directory.name)
    outcomes = {}
    for suite in SUITES:
        data = json.loads((directory / (suite + ".json")).read_text(encoding="utf-8-sig"))
        count = 0
        for group in data["testsuites"]:
            for test in group["testsuite"]:
                name = f"{suite}/{group['name']}.{test['name']}"
                if name in outcomes or test.get("failures"):
                    raise SystemExit(f"Duplicate or failed test {name}")
                outcomes[name] = (test["status"], test["result"])
                count += 1
        if not count or count != data["tests"] or data["failures"] or data["errors"]:
            raise SystemExit(f"Incomplete or failing suite {suite}")
    return outcomes


def main():
    old = load("reference")
    new = load("studio")
    if old != new:
        for key in sorted(old.keys() | new.keys()):
            if old.get(key) != new.get(key):
                print(key, old.get(key), "->", new.get(key))
        raise SystemExit("Test inventories or results differ.")
    print(f"{len(new)} identical test outcomes across {len(SUITES)} suites.")
    for outcome, count in Counter(new.values()).items():
        print(*outcome, count)


if __name__ == "__main__":
    main()
