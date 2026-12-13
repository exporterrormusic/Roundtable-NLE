"""Report the origin of native implementation files in the configured editor targets."""
from pathlib import Path
from collections import Counter
import xml.etree.ElementTree as ET

studio = Path(__file__).resolve().parents[1]
import sys
out = studio / "out" if "--portable" in sys.argv else studio.parent / "build"
def origin(file):
    if file.is_relative_to(studio.parent / "src"):
        return "shared"
    if file.is_relative_to(out / "studio") or (file.parent == out and file.stem.startswith("Review")):
        return "adapted"
    return "other"

def inventory(project):
    items = set()
    for node in ET.parse(project).iter():
        if node.tag.split("}")[-1] not in ("ClCompile", "CudaCompile") or "Include" not in node.attrib:
            continue
        file = project.parent / node.get("Include")
        if file.suffix.lower() not in (".cpp",".cu",".cc",".cxx",".c"):
            continue
        if file.name == "cmake_pch.cxx" or file.name.startswith("mocs_compilation") or "Unity" in file.parts:
            continue
        items.add(file)
    return items

all_files = set()
for name in ("roundtable","roundtable_ui","roundtable_core","roundtable_export","roundtable_gpu"):
    project = out / "src" / "roundtable.vcxproj" if name=="roundtable" else next((out/"src").rglob(name+".vcxproj"))
    files = inventory(project)
    print(name, len(files), dict(Counter(map(origin,files))))
    all_files.update(files)
print("Unique implementation files",len(all_files),dict(Counter(map(origin,all_files))))
for file in sorted(all_files):
    if origin(file)=="other": print("Other:",file.name)
print("Excludes headers, shaders, Python workers, tests and generated Qt, PCH and unity wrappers.")
print("File counts describe reuse, not the share of work completed.")
unexpected = [str(path) for path in sorted(all_files) if origin(path) != "shared"]
if unexpected:
    raise SystemExit("Review sources outside the shared source tree\n" + "\n".join(unexpected))
