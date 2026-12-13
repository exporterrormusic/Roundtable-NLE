"""Report transfer sizes and unexpected dependencies on filesystem links."""
import os
import sys
from collections import Counter
from pathlib import Path

base=Path(__file__).resolve().parents[1]/"Portable"/"Roundtable 2"
if len(sys.argv)>1: base=Path(sys.argv[1]).resolve()
if not (base/"Roundtable2.exe").is_file(): raise SystemExit("Expected a Roundtable 2 installation")
sizes=Counter()
counts=Counter()
links=[]
def inventory(folder,relative):
    with os.scandir(folder) as items:
        for item in items:
            key=relative+(item.name,)
            meta=item.stat(follow_symlinks=False)
            if getattr(meta,"st_file_attributes",0)&0x400 or item.is_symlink():
                links.append("/".join(key))
                continue
            if item.is_dir(follow_symlinks=False):
                inventory(item.path,key)
                continue
            group="editor"
            if key[0] in ("data","projects","logs","settings") or "__pycache__" in key or item.name.endswith((".log",".dmp")):
                group="local"
            elif key[0] in (".voice-runtime",".venv","runtimes") or key[:2] in (("third_party","corridorkey"),("tools","corridorkey")):
                group="tools"
                if key[:2]==("runtimes","MiniMaxH3"): group="h3"
                if key[2:4] in (("ComfyUI","user"),("ComfyUI","output"),("ComfyUI","input"),("ComfyUI","temp")) or key[:3]==("runtimes","corridorkey","jobs"):
                    group="local"
            sizes[group]+=meta.st_size
            counts[group]+=1

path=str(base)
if os.name=="nt" and not path.startswith("\\\\"): path="\\\\?\\"+path
inventory(path,())
for profile,groups in (("Editor",("editor",)),("Standard",("editor","tools")),("Full",("editor","tools","h3")),("Installed",tuple(sizes))):
    print(profile,sum(counts[g] for g in groups),"files",round(sum(sizes[g] for g in groups)/2**30,2),"GiB")
print(len(links),"filesystem links",links[:4])
sys.exit(bool(links))
