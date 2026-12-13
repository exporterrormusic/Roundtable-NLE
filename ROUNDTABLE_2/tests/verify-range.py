"""Audit a 30 fps delivery and optionally compare a second one starting at the same point."""
import argparse
from pathlib import Path
import subprocess


def require(ok, message):
    if not ok:
        raise ValueError(message)


def audit(file):
    ffprobe = Path(__file__).resolve().parents[1] / "Portable" / "Roundtable 2" / "ffprobe.exe"
    def probe(*args):
        return subprocess.check_output(
            [ffprobe, "-v", "error", "-of", "csv=p=0", *args, file],
            text=True).splitlines()
    hashes = []
    longest = 0
    run = 0
    at = 0
    with file.with_suffix(".frames").open(encoding="ascii") as frames:
        for line in frames:
            if line.startswith("#"):
                continue
            stream, dts, pts, duration, size, digest = map(str.strip, line.split(","))
            require(int(pts) == len(hashes) and int(duration) == 1, f"Discontinuous decoded frame at {pts}")
            run = run + 1 if hashes and digest == hashes[-1] else 1
            hashes.append(digest)
            if run > longest:
                longest, at = run, len(hashes) - run
    require(hashes, "Empty frame manifest")
    # Check container timestamps independently of FFmpeg output frame synchronisation.
    for kind in ("v", "a"):
        packets = probe("-select_streams", kind+":0", "-show_packets", "-show_entries",
                        "packet=pts_time,duration_time")
        intervals = sorted((float(fields[0]), float(fields[1])) for fields in
                           (line.split(",") for line in packets if line.strip()))
        require(intervals, f"No {kind} packets")
        if kind == "v":
            require(len(intervals) == len(hashes), "Video packet count differs from decoded count")
            require(all(abs(t-i/30) < 0.0001 for i, (t, _) in enumerate(intervals)), "Video timestamp gap")
        else:
            require(abs(intervals[0][0]) < 0.05, "Audio starts late")
            require(all(abs(a + d - b) < 0.0001 for (a, d), (b, _) in
                        zip(intervals, intervals[1:])), "Audio timestamp gap")
            offset = sum(intervals[-1]) - len(hashes)/30
            require(abs(offset) <= 0.06, "Audio and video ends differ")
    print(f"{file.parent.name}  {len(hashes)} frames, longest identical 160x90 run {longest} at {at}, "
          f"audio end relative to video {offset*1000:.2f} ms")
    return hashes


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("first", type=Path)
    cli.add_argument("second", type=Path, nargs="?")
    cli.add_argument("--same-cut", action="store_true", help="Require the same duration and decoded mono mix, including the final block")
    args = cli.parse_args()
    if args.same_cut and not args.second:
        cli.error("--same-cut needs two exports")
    first = audit(args.first)
    if args.second:
        second = audit(args.second)
        if args.same_cut:
            require(len(first) == len(second), "Duration mismatch")
            tool = Path(__file__).resolve().parents[1] / "Portable" / "Roundtable 2" / "ffmpeg.exe"
            def compressed(file):
                raw = subprocess.check_output([tool, "-v", "error", "-xerror", "-nostdin", "-i", file,
                    "-map", "0:v:0", "-map", "0:a:0", "-c", "copy", "-f", "streamhash", "-hash", "sha256", "-"],
                    text=True).splitlines()
                require(len(raw) == 2, "Missing stream digest")
                return raw
            for label, left, right in zip(("video", "audio"), compressed(args.first), compressed(args.second)):
                print(f"Encoded {label} packets " + ("match" if left == right else "differ"))
        different = [n for n, (a, b) in enumerate(zip(first, second)) if a != b]
        overlap = min(len(first), len(second))
        print(f"Matching scaled frames {overlap-len(different)}/{overlap}, first differences {different[:8]}")
        with args.first.with_suffix(".pcm").open("rb") as left, args.second.with_suffix(".pcm").open("rb") as right:
            # Ignore the final AAC block and any padding at a shorter In/Out cut.
            count = max(0, overlap * 1600 - 2048)
            if args.same_cut:
                bytes_left = args.first.with_suffix(".pcm").stat().st_size
                require(bytes_left == args.second.with_suffix(".pcm").stat().st_size, "Decoded audio length differs")
                count = bytes_left // 2
            for start in range(0, count, 48000):
                size = min(count-start, 48000) * 2
                a, b = left.read(size), right.read(size)
                require(len(a) == len(b) == size, "Missing decoded samples")
                if a != b:
                    require(not args.same_cut, f"Different mono mix at {start/48000:.3f} s")
                    print(f"First different mono audio block at {start/48000:.3f} s")
                    break
            else:
                print(f"Matched {count} mono audio samples")


if __name__ == "__main__":
    main()
