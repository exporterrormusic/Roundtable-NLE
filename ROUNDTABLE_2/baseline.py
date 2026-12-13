"""Record or compare the v1 compatibility surface. Never loads projects."""
import difflib
import re
import sys
from pathlib import Path

here = Path(__file__).resolve().parent
old = here.parent
record = here / "baseline.txt"
def read(path):
    return (old / path).read_text(encoding="utf-8-sig")

def inventory():
    serializer = read("src/core/project/ProjectSerializer.h")
    yield "Project format " + re.search(r"FORMAT_VERSION = (\d+)", serializer)[1]
    for path, groups in [
        ("core/timeline/Clip.h", ["ClipType", "TimeInterpolation"]),
        ("core/effects/Effect.h", ["EffectType"]),
        ("core/timeline/Transition.h", ["TransitionType"]),
        ("export/Encoder.h", ["EncoderCodec", "EncoderPreset", "HardwareAccel",
                              "ProResProfile", "DNxHRProfile", "ImageFormat"]),
        ("export/Muxer.h", ["ContainerFormat"]),
        ("export/AudioMixdown.h", ["AudioCodec"]),
    ]:
        source = re.sub(r"//[^\n]*", "", read("src/" + path))
        for group in groups:
            body = re.search(r"enum class "+group+r"\b[^{]*\{([^}]+)\}", source)[1]
            entries = [s.strip() for s in body.split(",") if s.strip() not in ("Count","")]
            yield f"\n{group} ({len(entries)})   src/{path}"
            yield from entries
    shortcuts = read("src/ui/ShortcutManager.cpp")
    ids = dict(re.findall(r'\b(k\w+)\s*=\s*"([^"]+)"', read("src/ui/ShortcutManager.h")))
    actions = re.findall(r'^\s*registerAction\((k\w+),\s*(.*?)\);', shortcuts, re.M | re.S)
    yield f"\nRegistered shortcuts ({len(actions)})   src/ui/ShortcutManager.cpp"
    for key, action in actions:
        yield ids[key] + "   " + " ".join(action.split())
    suites = []
    for test in sorted((old / "tests").rglob("*.cpp")):
        names = re.findall(r"^\s*TEST(?:_F|_P)?\(\s*(\w+)\s*,\s*(\w+)\s*\)",read(test),re.M)
        if names:
            suites.append((test.relative_to(old).as_posix(), names))
    yield f"\nTest declarations ({sum(len(s) for _,s in suites)})"
    for test, names in suites:
        yield f"\n{test} ({len(names)})"
        yield from (suite+"."+case for suite, case in names)

if __name__ == "__main__":
    text = "\n".join(inventory())+"\n"
    if sys.argv[1:] == ["--capture"]:
        with record.open("x",encoding="utf-8") as out:
            out.write(text)
    elif sys.argv[1:]:
        sys.exit("Expected no arguments for comparison, or --capture for initial snapshot")
    else:
        saved = record.read_text(encoding="utf-8")
        if text != saved:
            print("".join(difflib.unified_diff(saved.splitlines(True), text.splitlines(True),
                                               "reference","working tree")))
            sys.exit(1)
        print("Current v1 declarations match the recorded baseline.")
