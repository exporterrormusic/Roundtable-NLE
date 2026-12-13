"""Exercise the real compositor and scheduler using a private copy of an episode."""
from pathlib import Path
import argparse, hashlib, os, shutil, subprocess, tempfile, uuid

base=Path(__file__).resolve().parents[1]
programs=base/"out/bin/Release"
parser=argparse.ArgumentParser()
parser.add_argument("--filter",default="*AUGUST*")
parser.add_argument("--quality",choices=["half","full"],default="half")
parser.add_argument("--start",type=int,default=45)
args=parser.parse_args()
out=base/"validation"/("playback-"+uuid.uuid4().hex)
out.mkdir()
print(out,flush=True)
shutil.copytree(programs/"shaders",out/"shaders")
episodes=[p/(p.name+".rtp") for p in (base.parent/"projects").glob(args.filter) if p.is_dir() and (p/(p.name+".rtp")).is_file()]
if not episodes: raise SystemExit("No matching episodes")
def fingerprint(path):
    return hashlib.sha256(path.read_bytes()).digest()
failed=0
for i,source in enumerate(episodes):
    before=fingerprint(source)
    with tempfile.TemporaryDirectory(prefix="rt-play-") as folder:
        copy=Path(folder)/source.name
        shutil.copyfile(source,copy)
        assert before==fingerprint(copy)
        env=dict(os.environ,TMP=folder,TEMP=folder,QT_QPA_PLATFORM="offscreen",
                 ROUNDTABLE_PLAYBACK_PROFILE_PROJECT=str(copy),
                 ROUNDTABLE_PLAYBACK_PROFILE_QUALITY=args.quality,
                 ROUNDTABLE_PLAYBACK_PROFILE_START_SECONDS=str(args.start))
        log=out/(str(i)+".log")
        with log.open("wb") as stream:
            proc=subprocess.run([programs/"test_render_policy.exe","--gtest_filter=RenderPolicyTest.OptionalRealProjectPlaybackProfile"],
                cwd=base/"Portable"/"Roundtable 2",env=env,creationflags=subprocess.CREATE_NO_WINDOW,timeout=330,stdout=stream,stderr=subprocess.STDOUT)
        if before!=fingerprint(source): raise RuntimeError("Source project changed")
        report=[line for line in log.read_text(errors="replace").splitlines() if "_PROFILE " in line]
        print(source.stem,args.quality,args.start,*report,flush=True)
        if proc.returncode or len(report)<2:
            print("Inspect",log,flush=True)
            failed+=1
raise SystemExit(bool(failed))
