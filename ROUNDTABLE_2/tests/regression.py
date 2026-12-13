"""Run the registered C++ regression programs with private temp/log directories."""
from pathlib import Path
import tempfile, shutil, argparse, json, os, subprocess, sys, uuid, time

base=Path(__file__).resolve().parents[1]
build=base/"out"
programs=build/"bin"/"Release"
suites=sorted(set((build/"regression.txt").read_text().split()))
parser=argparse.ArgumentParser()
parser.add_argument("suite",nargs="*",help="Individual test executables")
parser.add_argument("--wait-for-build",action="store_true",help="Start early while suites link")
parser.add_argument("--timeout",type=int,default=None)
parser.add_argument("--trace-ui",action="store_true")
parser.add_argument("--case",default="*")
parser.add_argument("--platform",default="offscreen",choices=("offscreen","windows"))
args=parser.parse_args()
if any(t not in suites for t in args.suite) or not suites: sys.exit("Unknown or empty suite list")
out=base/"validation"/("full-"+uuid.uuid4().hex)
out.mkdir(parents=True)
print(out,flush=True)
tmp=tempfile.TemporaryDirectory(prefix="r2-")
pending=list(dict.fromkeys(args.suite or suites))
results={}
deadline=time.monotonic()+1200
while pending:
    found=False
    for suite in pending.copy():
        exe=programs/(suite+".exe")
        if args.wait_for_build and time.monotonic()<deadline and (not exe.is_file() or time.time()-exe.stat().st_mtime<8):
            continue
        pending.remove(suite)
        found=True
        path=out/suite
        path.mkdir()
        env=os.environ.copy()
        h3=base/"Portable"/"Roundtable 2"/"assets"/"comfy"/"H3 SWAP simple.api.json"
        if suite=="test_comfy_workflow" and h3.is_file():
            env["ROUNDTABLE_H3_WORKFLOW"]=str(h3)
        short=Path(tmp.name)/str(len(results))
        short.mkdir()
        ffmpeg=base/"Portable"/"Roundtable 2"/"ffmpeg.exe"
        if suite in ("test_decoder","test_comfy_panel","test_render_policy") and ffmpeg.is_file():
            video=short/"motion.mp4"
            subprocess.run([ffmpeg,"-v","error","-nostdin","-f","lavfi","-i","testsrc2=size=640x360:rate=24",
                "-f","lavfi","-i","sine=frequency=440:sample_rate=48000","-t","10","-c:v","h264_nvenc","-g","24",
                "-c:a","aac",video],check=True,creationflags=subprocess.CREATE_NO_WINDOW)
            if suite=="test_decoder":
                env["ROUNDTABLE_TEST_VIDEO"]=str(video)
            elif suite=="test_render_policy":
                env.update(ROUNDTABLE_FORMAT_PROFILE_FILE=str(video),ROUNDTABLE_EXPORT_PROFILE_FILE=str(video),
                    ROUNDTABLE_EXPORT_PROFILE_FRAMES="96",ROUNDTABLE_EXPORT_PROFILE_CODEC="nvenc")
            else:
                env["ROUNDTABLE_TEST_SOURCE_AUDIO"]=str(video)
                recipe=ffmpeg.parent/"assets/comfy/gacha-timeline-template.json"
                if recipe.is_file():
                    env["ROUNDTABLE_TEST_TIMELINE_TEMPLATE"]=str(recipe)
                    env["ROUNDTABLE_TEST_ASSEMBLY_OUTPUT"]=str(path/"review.rtp")
        if args.trace_ui: env["RT_TRACE_UI_TEST"]="1"
        home=str(short)
        if suite=="test_main_window" or suite.startswith(("test_gpu_", "test_compositor", "test_viewport", "test_render_", "test_golden_", "test_rgb_")):
            shutil.copytree(programs/"shaders",path/"shaders")
        env.update(QT_QPA_FONTDIR=str(Path(os.environ["WINDIR"])/"Fonts"),TMP=home,TEMP=home,QT_QPA_PLATFORM=args.platform,HF_HUB_OFFLINE="1",
                   TRANSFORMERS_OFFLINE="1",ROUNDTABLE_LOG_LEVEL="warning")
        report=path/"results.json"
        row={"passed":0,"skipped":0,"failed":[]}
        try:
            with (path/"run.log").open("wb") as log:
                result=subprocess.run([str(exe),"--gtest_color=no","--gtest_filter="+args.case,
                    "--gtest_output=json:"+str(report)],env=env,cwd=path,
                    creationflags=subprocess.CREATE_NO_WINDOW,stdout=log,stderr=subprocess.STDOUT,timeout=args.timeout or (420 if suite in ("test_main_window","test_project_format") else 240))
            row["exit"]=result.returncode
            data=json.loads(report.read_bytes())
            for group in data["testsuites"]:
                for item in group["testsuite"]:
                    name=group["name"]+"."+item["name"]
                    if item.get("failures"): row["failed"].append(name)
                    elif item["result"]=="COMPLETED": row["passed"]+=1
                    else: row["skipped"]+=1
            if not data["tests"]: row["error"]="No tests discovered"
        except (OSError,subprocess.TimeoutExpired,ValueError) as error:
            row["error"]=str(error)
        results[suite]=row
        print(suite,row,flush=True)
        (out/"summary.json").write_text(json.dumps(results,indent=2))
    if not found: time.sleep(3)
bad=[key for key,r in results.items() if r.get("exit")!=0 or r.get("error") or r["failed"]]
print(len(results),"programs",sum(r["passed"] for r in results.values()),"passed",
      sum(r["skipped"] for r in results.values()),"skipped or disabled",bad,flush=True)
sys.exit(bool(bad))
