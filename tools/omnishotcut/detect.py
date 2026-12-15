"""
OmniShotCut wrapper for Roundtable NLE.
Uses system ffmpeg binary + subprocess (no ffmpeg-python dependency).
Usage: python detect.py --input video.mp4 --checkpoint path.pth --output out.json
"""
import os, sys, json, argparse, subprocess, tempfile

_REPO = os.path.join(os.path.dirname(os.path.abspath(__file__)), "repo")
sys.path.insert(0, _REPO)


def find_ffmpeg():
    """Find the ffmpeg binary — prefer Roundtable's bundled one."""
    candidates = [
        os.path.join(os.path.dirname(__file__), "..", "..", "third_party", "ffmpeg", "bin", "ffmpeg.exe"),
        "ffmpeg", "ffmpeg.exe",
    ]
    for c in candidates:
        if os.path.isfile(c):
            return c
    # Try PATH
    for c in ["ffmpeg", "ffmpeg.exe"]:
        if subprocess.call([c, "-version"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) == 0:
            return c
    return None


def read_windows(stream, frame_bytes, window):
    """Read exactly one inference window at a time, padding only the tail."""
    if frame_bytes <= 0 or window <= 0:
        raise ValueError("Invalid frame or window size")
    size = frame_bytes * window
    while True:
        raw = stream.read(size)
        if not raw:
            return
        if len(raw) % frame_bytes:
            raise ValueError("Truncated RGB frame from ffmpeg")
        count = len(raw) // frame_bytes
        yield raw.ljust(size, b"\0"), window - count
        if count != window:
            return


def decode_command(ffmpeg_bin, path, width, height, start, end):
    cmd = [ffmpeg_bin, "-hide_banner", "-loglevel", "error", "-i", path]
    if start or end > 0:
        trim = f"trim=start_frame={start}"
        if end > 0:
            trim += f":end_frame={end}"
        cmd += ["-vf", trim]
    return cmd + ["-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{width}x{height}",
                  "-vsync", "passthrough", "pipe:1"]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", required=True)
    parser.add_argument("--checkpoint", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--start-frame", type=int, default=0)
    parser.add_argument("--end-frame", type=int, default=-1)
    opt = parser.parse_args()

    for p in [opt.input, opt.checkpoint]:
        if not os.path.exists(p):
            with open(opt.output, "w") as f:
                json.dump({"error": f"File not found: {p}"}, f)
            sys.exit(1)

    ffmpeg_bin = find_ffmpeg()
    if not ffmpeg_bin:
        with open(opt.output, "w") as f:
            json.dump({"error": "ffmpeg binary not found"}, f)
        sys.exit(1)

    import torch
    import numpy as np

    device = "cuda" if torch.cuda.is_available() else "cpu"
    print(f"Device: {device}", flush=True)

    from architecture.backbone import build_backbone
    from architecture.transformer import build_transformer
    from architecture.model import OmniShotCut
    from datasets.transforms import Video_Augmentation_Transform
    from test_code.inference import (
        get_video_fps_safe,
        prune_non_context_ranges, merge_ranges,
    )

    # ── Load model ──
    # This legacy checkpoint stores its argument namespace alongside weights.
    # Do not globally change deserialization for the runtime or imported modules.
    ckpt = torch.load(opt.checkpoint, map_location="cpu", weights_only=False)
    args = ckpt["args"]
    backbone = build_backbone(args)
    transformer = build_transformer(args)
    model = OmniShotCut(
        backbone, transformer,
        num_intra_relation_classes=args.num_intra_relation_classes,
        num_inter_relation_classes=args.num_inter_relation_classes,
        num_frames=args.max_process_window_length,
        num_queries=args.num_queries,
        aux_loss=args.aux_loss,
    )
    model.load_state_dict(ckpt["model"], strict=True)
    del ckpt
    model.to(device)
    model.eval()
    print(f"Model loaded on {device}", flush=True)

    # ── Read video frames via ffmpeg CLI → raw rgb24 pipe ──
    fps = get_video_fps_safe(opt.input)
    pw, ph = args.process_width, args.process_height
    cmd = decode_command(ffmpeg_bin, opt.input, pw, ph, opt.start_frame, opt.end_frame)
    video_transform = Video_Augmentation_Transform(set_type="val")
    ctx = 0
    pred_ranges_full, intra_full, inter_full = [], [], []
    window = args.max_process_window_length
    decoded = 0
    total = opt.end_frame - opt.start_frame

    # stderr must not fill a pipe while inference is paused on the GPU.
    with tempfile.TemporaryFile() as errors, subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=errors) as proc:
        try:
            for raw, pad in read_windows(proc.stdout, pw * ph * 3, window):
                clip = np.frombuffer(raw, np.uint8).reshape(window, ph, pw, 3).copy()
                decoded += window - pad
                tensor = video_transform(clip).unsqueeze(0).to(device)
                with torch.inference_mode():
                    out = model(tensor)

                pi = out["intra_clip_logits"].softmax(-1)[0, :, :-1]
                pj = out["inter_clip_logits"].softmax(-1)[0, :, :-1]
                pr = out["pred_shot_logits"].softmax(-1)[0, :, :-1]

                ranges, intras, inters = [], [], []
                start = 0
                for k in range(pi.shape[0]):
                    end = int(pr[k].argmax())
                    if start < end:
                        ranges.append([start, end])
                        intras.append(int(pi[k].argmax()))
                        inters.append(int(pj[k].argmax()))
                    start = end
                    if end >= window - pad:
                        break

                ranges, intras, inters = prune_non_context_ranges(ranges, intras, inters, window, ctx)
                if ranges:
                    merge_ranges(pred_ranges_full, intra_full, inter_full, ranges, intras, inters)

                if total > 0:
                    print(f"Progress: {min(99, decoded * 100 // total)}%", flush=True)
        finally:
            if sys.exc_info()[0] is not None:
                proc.kill()
        if proc.wait() != 0:
            errors.seek(0)
            with open(opt.output, "w") as f:
                json.dump({"error": "ffmpeg failed: " + errors.read(500).decode(errors="replace")}, f)
            sys.exit(1)

    cuts = []
    for r in pred_ranges_full:
        if not 0 < r[0] < decoded:
            continue
        f = int(r[0]) + opt.start_frame
        cuts.append({"frame": f, "time": round(f / fps if fps else 0.0, 3), "score": 1.0})

    result = {"cuts": cuts, "total_frames": decoded, "fps": round(fps, 2)}
    print("Progress: 100%", flush=True)
    with open(opt.output, "w") as f:
        json.dump(result, f, indent=2)
    print(f"Done. {len(cuts)} cuts.", flush=True)


if __name__ == "__main__":
    main()
