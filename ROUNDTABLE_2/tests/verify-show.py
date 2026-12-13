"""Decode a show.ps1 export and check that both recorded sources actually made the mix."""
from pathlib import Path
import argparse
import subprocess
import re
import cv2
import numpy as np

cli = argparse.ArgumentParser(description=__doc__)
cli.add_argument("show", type=Path)
cli.add_argument("delivery", type=Path)
cli.add_argument("--without-title", type=Path, help="Optional earlier export with the title under the background")
args = cli.parse_args()
root = Path(__file__).resolve().parents[1]
ffmpeg = root / "Portable" / "Roundtable 2" / "ffmpeg.exe"
media = args.show / "projects" / "Show"
log = (args.show / "speech.log").read_text(encoding="utf-8", errors="replace")
cut = int(re.search(r"second voice at (\d+)", log)[1])
start = float(re.search(r"Line 1 \[([0-9.]+),", log)[1]) + .02

def sound(source):
    raw = subprocess.check_output([ffmpeg,"-nostdin","-v","error","-xerror","-i",source,
        "-map","0:a:0","-ar","48000","-ac","1","-f","f32le","-"])
    return np.frombuffer(raw, dtype="<f4")

mix = sound(args.delivery / "1.mp4")
for take, offset, where, end in [("Crown", round(start*48000), 0, cut), ("Kilo", 480, cut, len(mix))]:
    raw = sound(media / (take+".wav"))
    # Exclude both edges of the edit so AAC padding/fades do not dominate the score.
    ref = raw[offset+4800:offset+min(len(raw)-offset, end-where)-4800]
    center = where+4800
    if len(ref)<12000 or np.max(np.abs(ref))<.01:
        raise ValueError(f"Missing reference signal for {take}")
    window = mix[center-2400:center+len(ref)+2400]
    scores = cv2.matchTemplate(window.reshape(1,-1),ref.reshape(1,-1),cv2.TM_CCORR_NORMED)[0]
    lag = int(scores.argmax())-2400
    print(f"{take} correlation {scores.max():.4f}, offset {lag} samples ({lag/48:.2f} ms)")
    if scores.max()<.85 or abs(lag)>1600:
        raise ValueError(f"Wrong or mistimed source for {take}")

if args.without_title:
    def read(path):
        capture = cv2.VideoCapture(str(path / "1.mp4"))
        try:
            for n in range(199):
                ok, frame = capture.read()
                if not ok: raise ValueError(f"Missing frame {n}")
                yield frame
        finally:
            capture.release()
    changes = []
    for n,(old,new) in enumerate(zip(read(args.without_title), read(args.delivery))):
        delta = cv2.absdiff(old,new)
        changes.append(int(np.count_nonzero(delta.max(axis=2)>30)))
    inside = changes[10:50]
    outside = changes[:6]+changes[56:]
    print("Median changed pixels during title",np.median(inside),"outside",np.median(outside))
    if np.median(inside)<1000 or np.median(outside)>200:
        raise ValueError("The expected graphic did not appear exclusively over its timeline range")
