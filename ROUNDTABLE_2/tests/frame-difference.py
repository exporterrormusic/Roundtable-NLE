"""Measure full-resolution differences for flagged frames in equal-length test exports."""
import argparse
from pathlib import Path
from itertools import groupby
import cv2
import numpy as np


def hashes(file):
    return [s.rsplit(",", 1)[1].strip() for s in file.with_suffix(".frames").read_text().splitlines()
            if s and not s.startswith("#")]


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("before", type=Path)
    cli.add_argument("after", type=Path)
    args = cli.parse_args()
    old, new = hashes(args.before), hashes(args.after)
    if len(old) != len(new) or not old:
        raise ValueError("Expected equal nonempty manifests")
    changes = [i for i, pair in enumerate(zip(old, new)) if pair[0] != pair[1]]
    print(f"{len(changes)} flagged / {len(old)} frames")
    if not changes:
        return
    groups = [list(g) for _, g in groupby(enumerate(changes), lambda v: v[1]-v[0])]
    caps = [cv2.VideoCapture(str(p)) for p in (args.before, args.after)]
    stats = []
    try:
        for group in groups:
            start, end = group[0][1], group[-1][1]
            print(f"Frames {start} to {end}")
            for cap in caps:
                if not cap.set(cv2.CAP_PROP_POS_FRAMES, start):
                    raise ValueError("Cannot seek to flagged frame")
            for n in range(start, end+1):
                pair = []
                for cap in caps:
                    ok, frame = cap.read()
                    if not ok or frame.shape != (1080, 1920, 3) or round(cap.get(cv2.CAP_PROP_POS_FRAMES)) != n+1:
                        raise ValueError(f"Frame {n} not available")
                    pair.append(frame)
                diff = cv2.absdiff(*pair)
                stats.append((n, float(diff.mean()), int(diff.max()), int(np.count_nonzero(diff.max(axis=2)>24))))
    finally:
        for cap in caps:
            cap.release()
    for label, column in [("mean absolute channel error",1), ("channel delta",2), ("pixels over 24",3)]:
        worst = max(stats, key=lambda v: v[column])
        print(f"Max {label} {worst[column]:.6f} at {worst[0]}")


if __name__ == "__main__":
    main()
