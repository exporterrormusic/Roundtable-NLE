"""Test relocated local runtimes with no developer environment or network models."""
from pathlib import Path
import os, subprocess, sys, tempfile, json, shutil
app=Path(__file__).resolve().parents[1]/"Portable"/"Roundtable 2"
locations={
    "omnivoice": (".voice-runtime/omnivoice-src/.venv","from omnivoice import OmniVoice; import soundfile, torchaudio"),
    "fish": (".voice-runtime/fish-speech/.venv","import soundfile, torchaudio; from fish_speech.models.text2semantic import inference"),
    "key": ("runtimes/corridorkey/venv","from corridorkey import runtime; from corridorkey.video_io import WriterConfig"),
}
render="--render" in sys.argv
checks=[arg for arg in sys.argv[1:] if arg!="--render"] or list(locations)

def exercise(name,exe,env,folder):
    root=(app/folder).parent
    work=Path(env["TMP"])/name
    work.mkdir()
    if name=="key":
        frames=work/"frames"
        frames.mkdir()
        sources=sorted((app.parents[1]/"validation").glob("scail-*/frame00.png"), key=lambda x:x.stat().st_mtime)
        if not sources: raise RuntimeError("Run scail-check.ps1 -Render to prepare synthetic frames")
        for i in range(4):
            shutil.copyfile(sources[-1].with_name(f"frame{i:02}.png"),frames/f"{i:06}.png")
        out=work/"key.mov"
        cmd=[exe,"-X","faulthandler","-B","-s",app/"tools/corridorkey/roundtable_corridorkey.py","--code",app/"third_party/corridorkey",
             "--models",root/"models","--frames",frames,"--fps-num","16","--fps-den","1","--canvas","1280x704",
             "--output",out,"--temp",work,"--ffmpeg",app/"ffmpeg.exe"]
        payload=b""
    else:
        provider="fish-s2" if name=="fish" else name
        model=root/"checkpoints/s2-pro" if name=="fish" else root.parent/"models/omnivoice"
        out=work/"line.wav"
        cmd=[exe,"-X","faulthandler","-B","-s",app/"src/core/ai/voice_generation_worker.py","--provider",provider,"--model",model,
             "--runtime-root",root,"--ffmpeg",app/"ffmpeg.exe","--reference-cache",work/"cache"]
        payload=(json.dumps(dict(op="generate",output=str(out),text="This is a timing test.",seed=42))+"\n").encode()
    result=subprocess.run(cmd,env=env,cwd=work,timeout=480,creationflags=subprocess.CREATE_NO_WINDOW,
                          input=payload,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
    msg=result.stdout.decode(errors="replace").replace("\r","\n")
    if "Windows fatal exception" in msg:
        start=msg.index("Windows fatal exception")
        print(msg[start:start+1450],flush=True)
    else:
        print(msg[-1400:],flush=True)
    if result.returncode or not out.exists(): raise RuntimeError(f"{name} failed {result.returncode}")
    data=subprocess.check_output([app/"ffprobe.exe","-v","error","-show_streams","-of","json",out],env=env,cwd=work)
    stream=json.loads(data)["streams"][0]
    if name=="key":
        if stream.get("nb_frames")!="4" or not stream["pix_fmt"].startswith("yuva"): raise RuntimeError("Expected four alpha frames")
    else:
        pcm=subprocess.check_output([app/"ffmpeg.exe","-v","error","-i",out,"-f","s16le","-"],env=env,cwd=work)
        if len(pcm)<1000 or not any(pcm): raise RuntimeError("Empty timing read")
    print(name,stream["codec_name"],stream["duration"],flush=True)

failed=[]
with tempfile.TemporaryDirectory(prefix="r2-workers-") as home:
    env=dict(os.environ)
    env.update(PATH=os.environ['SystemRoot']+r"\System32;"+os.environ['SystemRoot'],
               PYTHONDONTWRITEBYTECODE="1",HF_HUB_OFFLINE="1",TRANSFORMERS_OFFLINE="1",HF_HOME=home,
               TMP=home,TEMP=home,PYTHONNOUSERSITE="1",TORCH_HOME=home)
    for var in ("PYTHONHOME","PYTHONPATH","VIRTUAL_ENV","CONDA_PREFIX","CUDA_PATH","HF_TOKEN"):
        env.pop(var,None)
    for name in checks:
        folder,probe=locations[name]
        exe=app/folder/"Scripts/python.exe"
        print(name,flush=True)
        code="""import sys,ssl,sqlite3,ctypes,os
from pathlib import Path
base=Path(sys.argv[1]).resolve()
for path in sys.path:
    if path and not Path(path).resolve().is_relative_to(base):
        raise RuntimeError("External path: "+path)
import torch
print(torch.__version__,torch.cuda.is_available(),flush=True)
"""+probe+"""
print("OK",flush=True)
"""
        try:
            result=subprocess.run([str(exe),"-B","-s","-c",code,str(app)],env=env,cwd=home,
                timeout=240,creationflags=subprocess.CREATE_NO_WINDOW)
            if result.returncode: failed.append(name)
            elif render: exercise(name,exe,env,folder)
        except (OSError,RuntimeError,subprocess.SubprocessError) as error:
            print(error)
            failed.append(name)
print("Failed workers:",failed)
sys.exit(bool(failed))
