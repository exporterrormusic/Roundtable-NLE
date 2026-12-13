"""Compare decoded audio samples and full-resolution frames, independent of MP4 metadata."""
from pathlib import Path
import subprocess
import sys

ffmpeg=Path(__file__).resolve().parents[1]/"Portable"/"Roundtable 2"/"ffmpeg.exe"
def digest(video,kind):
    result=subprocess.check_output([ffmpeg,"-nostdin","-v","error","-xerror","-i",video,"-map","0:"+kind,
        "-f","hash","-hash","sha256","-"])
    return result.strip()
def compare(left,right):
    names=sorted(p.name for p in left.glob("*.mp4"))
    if not names or names!=sorted(p.name for p in right.glob("*.mp4")):
        sys.exit("Different or empty sets of exports")
    different=[]
    for name in names:
        for kind in ("v","a"):
            a=digest(left/name,kind)
            b=digest(right/name,kind)
            print(name,kind,"match" if a==b else "DIFFERENT",flush=True)
            if a!=b: different.append((name,kind))
    return bool(different)
if __name__=="__main__":
    if len(sys.argv)!=3: sys.exit("Expected direct and queue run directories")
    sys.exit(compare(*map(Path,sys.argv[1:])))
