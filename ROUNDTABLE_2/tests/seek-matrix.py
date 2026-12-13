"""Exercise the actual decoder on clips with several decode/presentation offsets."""
from pathlib import Path
import os, json, shutil, subprocess, uuid

base=Path(__file__).resolve().parents[1]
out=base/"validation"/("seek-"+uuid.uuid4().hex)
out.mkdir()
print(out,flush=True)
app=base/"Portable"/"Roundtable 2"
programs=base/"out"/"bin"/"Release"
shutil.copytree(programs/"shaders",out/"shaders")
failed=[]
for profile,bframes in (("default",None),("zero",0),("one",1),("two",2),("three",3),("offset1",1),("offset3",3),("still",None)):
    video=out/(profile+(".png" if profile=="still" else ".mp4"))
    args=["-frames:v","1"] if profile=="still" else ["-t","6","-c:v","h264_nvenc","-g","24"]
    if bframes is not None: args+=["-bf",str(bframes)]
    if profile.startswith("offset"):
        args.extend(["-vf","setpts=PTS+"+profile[-1],"-fps_mode","passthrough"])
    subprocess.run([app/"ffmpeg.exe","-nostdin","-v","error","-f","lavfi","-i","testsrc2=size=640x360:rate=24",*args,video],
                   check=True,cwd=out,creationflags=subprocess.CREATE_NO_WINDOW)
    if profile.startswith("offset"):
        stamp = subprocess.check_output([app/"ffprobe.exe","-v","error","-select_streams","v:0","-show_entries",
            "stream=start_time","-of","csv=p=0",video],cwd=out,creationflags=subprocess.CREATE_NO_WINDOW)
        if abs(float(stamp)*24-int(profile[-1]))>0.05:
            raise ValueError(f"Fixture has wrong first PTS: {stamp}")
    if profile!="still":
        with (out/(profile+"-linear.log")).open("wb") as log:
            probe=subprocess.run([programs/"StudioSync.exe","--check-frames",video],
                cwd=out,env=dict(os.environ,QT_QPA_PLATFORM="offscreen"),stdout=log,stderr=subprocess.STDOUT,
                timeout=90,creationflags=subprocess.CREATE_NO_WINDOW)
        if probe.returncode: failed.append(profile+"-linear")
        print(profile,"linear vs seek",probe.returncode,flush=True)
    basefilter="VideoDecoderFileTest."
    cases=["MediaPoolFullTierPreservesStillDimensions"] if profile=="still" else [
        "KeyframeIndexNamesRealKeyframes","ForwardToKeyframeSeekMatchesAFreshSeek"]
    pattern=":".join(basefilter+name for name in cases)
    result=out/(profile+".json")
    with (out/(profile+".log")).open("wb") as stream:
        proc=subprocess.run([programs/"test_decoder.exe","--gtest_filter="+pattern,"--gtest_output=json:"+str(result)],
            cwd=out,env=dict(os.environ,ROUNDTABLE_TEST_VIDEO=str(video),QT_QPA_PLATFORM="offscreen"),
            stdout=stream,stderr=subprocess.STDOUT,timeout=90,creationflags=subprocess.CREATE_NO_WINDOW)
    data=json.loads(result.read_bytes())
    ran=[test for group in data["testsuites"] for test in group["testsuite"] if test["result"]=="COMPLETED" and not test.get("failures")]
    print(profile,len(ran),"of",len(cases),flush=True)
    if proc.returncode or len(ran)!=len(cases): failed.append(profile)
print("Failed variants:",failed)
raise SystemExit(bool(failed))
