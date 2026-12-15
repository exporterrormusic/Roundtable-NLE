"""Export RIFE 4.9 (arch 4.7) weights for the Vulkan port + reference outputs.

usage: python -I export_rife_weights.py <rife49.pth> <rife_arch.py> <weights.bin> <fixture.bin>

<rife_arch.py> is the IFNet reference implementation (e.g. ComfyUI-Frame-
Interpolation vfi_models/rife/rife_arch.py).  Writes the weight file the
app loads (assets/models/rife/rife49.bin) and the PyTorch reference fixture
used by test_compositor (tests/data/rife/fixture_200x120.bin).  Runs on CPU.
"""
import importlib.util, math, struct, sys, types
import numpy as np
import torch

pth, arch_py, out_bin, out_fixture = sys.argv[1:5]

# rife_arch.py imports comfy.model_management.get_torch_device: stub it (CPU).
comfy = types.ModuleType("comfy")
mm = types.ModuleType("comfy.model_management")
mm.get_torch_device = lambda: torch.device("cpu")
comfy.model_management = mm
sys.modules["comfy"] = comfy
sys.modules["comfy.model_management"] = mm
spec = importlib.util.spec_from_file_location("rife_arch", arch_py)
ra = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ra)

sd = torch.load(pth, map_location="cpu")
net = ra.IFNet(arch_ver="4.7")
net.load_state_dict(sd, strict=True)
net.eval()

# ---- weights ---------------------------------------------------------------
chunks = []
def conv_w(t):    # [Co][Ci][3][3] -> [Ci][9][Co]
    co, ci = t.shape[0], t.shape[1]
    chunks.append(t.reshape(co, ci, 9).permute(1, 2, 0).contiguous().numpy().ravel())
def convt_w(t):   # [Ci][Co][4][4] -> [Ci][4][4][24] (co zero-padded to 24)
    ci, co = t.shape[0], t.shape[1]
    w = torch.zeros(ci, 4, 4, 24)
    w[:, :, :, :co] = t.permute(0, 2, 3, 1)
    chunks.append(w.contiguous().numpy().ravel())
def vec(t, pad=None):
    v = t.reshape(-1)
    if pad is not None and v.numel() < pad:
        v = torch.cat([v, torch.zeros(pad - v.numel())])
    chunks.append(v.numpy().ravel())

conv_w(sd["encode.0.weight"]); vec(sd["encode.0.bias"])
convt_w(sd["encode.1.weight"]); vec(sd["encode.1.bias"], 24)
for b in range(4):
    p = f"block{b}."
    conv_w(sd[p + "conv0.0.0.weight"]); vec(sd[p + "conv0.0.0.bias"])
    conv_w(sd[p + "conv0.1.0.weight"]); vec(sd[p + "conv0.1.0.bias"])
    for r in range(8):
        q = p + f"convblock.{r}."
        conv_w(sd[q + "conv.weight"]); vec(sd[q + "conv.bias"]); vec(sd[q + "beta"])
    convt_w(sd[p + "lastconv.0.weight"]); vec(sd[p + "lastconv.0.bias"], 24)
flat = np.concatenate(chunks).astype("<f4")
with open(out_bin, "wb") as f:
    f.write(b"RIFE47W1")
    f.write(struct.pack("<I", flat.size))
    f.write(flat.tobytes())
print("weights floats", flat.size)

# ---- fixture ---------------------------------------------------------------
W, H = 200, 120
rng = np.random.default_rng(7)
def value_noise(h, w, cell, seed):
    r = np.random.default_rng(seed)
    gh, gw = h // cell + 2, w // cell + 2
    g = r.random((gh, gw, 3))
    ys = np.arange(h) / cell; xs = np.arange(w) / cell
    y0 = ys.astype(int); x0 = xs.astype(int)
    fy = (ys - y0)[:, None, None]; fx = (xs - x0)[None, :, None]
    fy = fy * fy * (3 - 2 * fy); fx = fx * fx * (3 - 2 * fx)
    a = g[y0][:, x0]; b = g[y0][:, x0 + 1]; c = g[y0 + 1][:, x0]; d = g[y0 + 1][:, x0 + 1]
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy

big = value_noise(H + 40, W + 40, 9, 1) * 0.55 + value_noise(H + 40, W + 40, 3, 2) * 0.25
tex = value_noise(60, 60, 4, 3)

def frame(t):
    pan = 3.0 * t
    ox = int(round(20 + pan)); img = big[20:20 + H, ox - 0 - 0:ox + W].copy()
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float64)
    # disc moving right 14 px
    cx, cy, r = 60 + 14 * t, 60 - 4 * t, 22
    d = np.sqrt((xx - cx) ** 2 + (yy - cy) ** 2)
    m = np.clip(r - d + 0.5, 0, 1)[..., None]
    u = ((xx - cx) % 60).astype(int); v = ((yy - cy) % 60).astype(int)
    disc = np.stack([tex[v, u, 0] * 0.9 + 0.1, tex[v, u, 1] * 0.4, tex[v, u, 2] * 0.3], -1)
    img = img * (1 - m) + disc * m
    # rotating bar
    ang = 0.15 * t
    bx, by = 150 - 6 * t, 70 + 5 * t
    rx = (xx - bx) * math.cos(ang) + (yy - by) * math.sin(ang)
    ry = -(xx - bx) * math.sin(ang) + (yy - by) * math.cos(ang)
    mb = (np.clip(16 - abs(rx) + 0.5, 0, 1) * np.clip(6 - abs(ry) + 0.5, 0, 1))[..., None]
    img = img * (1 - mb) + np.array([0.15, 0.55, 0.95]) * mb
    return np.clip(np.round(img * 255), 0, 255).astype(np.uint8)

A = frame(0.0); B = frame(1.0)
def to_t(a):
    return torch.from_numpy(a.astype(np.float32) / 255.0).permute(2, 0, 1)[None]
phases = [0.5, 0.25]
refs = []
with torch.no_grad():
    for ph in phases:
        out = net(to_t(A), to_t(B), timestep=ph, scale_list=[8, 4, 2, 1],
                  training=False, fastmode=True, ensemble=False)
        refs.append(out[0].permute(1, 2, 0).numpy().astype("<f4"))
def rgba(a):
    return np.concatenate([a, np.full(a.shape[:2] + (1,), 255, np.uint8)], -1)
with open(out_fixture, "wb") as f:
    f.write(b"RIFEFIX1")
    f.write(struct.pack("<III", W, H, len(phases)))
    f.write(rgba(A).tobytes()); f.write(rgba(B).tobytes())
    for ph, r in zip(phases, refs):
        f.write(struct.pack("<f", ph))
        f.write(np.clip(np.round(r * 255), 0, 255).astype(np.uint8).tobytes())
blend = (A.astype(np.float32) + B.astype(np.float32)) / 2
mid = frame(0.5).astype(np.float32)
print("MAE vs true middle: rife %.2f  blend %.2f" % (
    np.abs(refs[0] * 255 - mid).mean(), np.abs(blend - mid).mean()))
