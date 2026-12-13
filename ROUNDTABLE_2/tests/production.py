"""Exercise two show-making workflows against the installed editor, with a local SCAIL calibration."""
from pathlib import Path
import argparse
import hashlib
import json
import re
import subprocess
import sys
import numpy as np
import cv2
import uuid

tools = Path(__file__).resolve().parent
studio = tools.parent
checks = studio/"validation"
installed = studio/"Portable"/"Roundtable 2"/"Roundtable2.exe"
compiled = studio/"out"/"bin"/"Release"/"Roundtable2.exe"

def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f,"sha256").hexdigest()

def run(args):
    result = subprocess.run(args,cwd=studio,capture_output=True,encoding="utf-8",
                            errors="replace",timeout=600,creationflags=subprocess.CREATE_NO_WINDOW)
    if result.returncode:
        print(result.stdout[-1700:],result.stderr[-1300:],file=sys.stderr)
        result.check_returncode()
    return result.stdout

def produce(script, *options):
    log = run(["powershell","-NoProfile","-ExecutionPolicy","Bypass","-File",
               tools/script,"-Installed",*options])
    show = checks/re.search(r"show-[a-f0-9]{12}\b",log)[0]
    delivery = checks/re.search(r"delivery-[a-f0-9]{32}\b",log)[0]
    if "1 episodes, 0 delivery failures" not in log:
        raise RuntimeError(log[-1200:])
    output = delivery/"1.mp4"
    continuity = run([sys.executable,tools/"verify-range.py",output])
    if "Delivery result true" not in (delivery/"1.log").read_text(encoding="utf-8",errors="replace"):
        raise RuntimeError("Editor did not confirm delivery")
    print(script,show.name,continuity.strip(),flush=True)
    return {"project":show.name,"delivery":delivery.name,"output_sha256":digest(output),"checks":continuity.strip()}

def check_motion(delivery):
    # The synthetic approved shot has transparency, a moving arm and a 440 Hz tone.
    # It must reveal the dark blue background on each side of both shots.
    cap=cv2.VideoCapture(str(delivery/"1.mp4"))
    frames=[]
    try:
        while True:
            success,frame=cap.read()
            if not success: break
            frames.append(cv2.resize(frame,(320,180),interpolation=cv2.INTER_AREA))
    finally:
        cap.release()
    if len(frames)!=30:
        raise ValueError(f"Expected 30 motion frames, found {len(frames)}")
    for index,frame in enumerate(frames):
        rgb=frame[:,:,::-1].astype(np.int16)
        error=np.max(np.abs(rgb-[36,54,83]),axis=2)
        if np.mean(error<12)<.35 or np.mean(error>35)<.03:
            raise ValueError(f"Unexpected background or empty figure at frame {index}")
    audio=np.fromfile(delivery/"1.pcm",dtype="<i2")
    for start in (0,15):
        diff=cv2.absdiff(frames[start],frames[start+14])
        if np.count_nonzero(diff>30)<200:
            raise ValueError(f"No movement for shot starting at frame {start}")
        signal=audio[start*1600+2400:start*1600+21600].astype(np.float64)
        spectrum=np.abs(np.fft.rfft(signal*np.hanning(len(signal))))
        peak=np.fft.rfftfreq(len(signal),1/48000)[spectrum.argmax()]
        if abs(peak-440)>3 or np.std(signal)<100:
            raise ValueError(f"Missing or wrong audio on shot at frame {start}")
    return "Both shots move over the expected background and retain their 440 Hz test audio"

def main():
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--calibration",required=True,help="scail-... output directory from the local runner under validation")
    cli.add_argument("--underlay",type=Path,help="optional comparison with an earlier export of the same scene without visible text")
    args=cli.parse_args()
    if not re.fullmatch("scail-[a-f0-9]{32}",args.calibration):
        cli.error("Expected the folder name from scail-check.ps1")
    inputs=checks/args.calibration
    for file in ["motion.mp4","motion_s153_16fps.mov"]:
        if not (inputs/file).is_file():
            raise FileNotFoundError(inputs/file)
    build=digest(installed)
    if build!=digest(compiled):
        raise RuntimeError("Installed program differs from the current build")
    dialogue=produce("show.ps1")
    command=[sys.executable,tools/"verify-show.py",checks/dialogue["project"],checks/dialogue["delivery"]]
    if args.underlay: command+=["--without-title",args.underlay.resolve()]
    dialogue["audio_and_graphics"]=run(command).strip()
    print(dialogue["audio_and_graphics"],flush=True)
    motion=produce("motion-show.ps1","-Calibration",args.calibration)
    motion["picture_and_sound"]=check_motion(checks/motion["delivery"])
    print(motion["picture_and_sound"],flush=True)
    if digest(installed)!=build: raise RuntimeError("Executable changed during testing")
    report=checks/("production-"+uuid.uuid4().hex+".json")
    report.write_text(json.dumps({"editor_sha256":build,"dialogue":dialogue,"motion":motion},
                                 indent=2),encoding="utf-8")
    print(report,flush=True)

if __name__=="__main__":
    main()
