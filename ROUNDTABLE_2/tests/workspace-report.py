"""Check and summarize one or more completed portable-check.ps1 runs."""
from pathlib import Path
import argparse
import re
import statistics

ROOT = Path(__file__).resolve().parents[1]


def milliseconds(time):
    hh, mm, ss, ms = map(int, re.split(r"[:.]", time))
    return ((hh * 60 + mm) * 60 + ss) * 1000 + ms


def read(log, columns, startup=False):
    report = log.read_text(encoding="utf-8", errors="replace")
    opened = re.search(r"Working copy open: (\d+) ms", report)
    if not opened or "[error]" in report or "[critical]" in report:
        raise ValueError(f"{log.name} failed to open cleanly")
    transitions = re.findall(r"Workspace (\d+) dispatch and first event pass: (\d+) ms", report)
    if [page for page, _ in transitions] != ["3", "2", "3", "0"]:
        raise ValueError(f"{log.name} did not finish the workspace sequence")
    first = report.split("Workspace 3 dispatch", 1)[0]
    if columns is not None:
        layout = re.findall(r"restoreDockLayout: \d+ bytes, (\d+) edge cols", first)
        if not layout or int(layout[-1]) != columns or "TimelineWorkspace dock layout restored" not in first:
            raise ValueError(f"{log.name} did not restore the expected Timeline columns before first use")
    if "Roundtable 2 workspace check passed" not in report:
        raise ValueError(f"{log.name} did not complete")
    values = [int(opened[1])] + [int(ms) for _, ms in transitions]
    if startup:
        stamps = re.findall(r"^\[(\d\d:\d\d:\d\d\.\d+)\].*?MainWindow::buildPanels\(\)", first, re.M)
        restores = re.findall(r"Dock restore took (\d+) ms", first)
        if len(stamps) != 2 or not restores:
            raise ValueError(f"Missing panel or dock timings in {log}")
        build = (milliseconds(stamps[1]) - milliseconds(stamps[0])) % 86400000
        windows = re.findall(r"restoreDockLayout: \d+ bytes, .*?Dock restore took \d+ ms", first, re.S)
        swapchains = sum(window.count("Swapchain created:") for window in windows)
        values.extend([build, sum(map(int, restores)), first.count("ShotComposer: extractVideoThumbnail called"), swapchains])
    return values


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("runs", nargs="*", type=Path, help="validation/open-* directories, latest by default")
    cli.add_argument("--columns", type=int, help="require this many side columns before entering Timeline")
    cli.add_argument("--startup", action="store_true", help="Include panel construction, dock restore and Compose video thumbnail counts")
    args = cli.parse_args()
    runs = args.runs or [max((ROOT/"validation").glob("open-*"), key=lambda path: path.stat().st_mtime)]
    projects = {}
    for run in runs:
        logs = sorted(run.glob("*.log"))
        if not logs or (projects and set(projects) != {p.stem for p in logs}):
            raise SystemExit(f"Missing or inconsistent set of project logs in {run}")
        for log in logs:
            projects.setdefault(log.stem, []).append(read(log, args.columns, args.startup))
    print(f"Median ms over {len(runs)} run(s), through first event pass")
    print("Project | Open | Timeline | Script Sync | Return | Projects" + (" | Panels | Dock restore | Compose videos | Swapchains during restore" if args.startup else ""))
    for project, values in projects.items():
        print(project, *[f"{statistics.median(col):g}" for col in zip(*values)], sep=" | ")


if __name__ == "__main__":
    main()
