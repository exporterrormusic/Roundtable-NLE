"""Prepare only the personal portable copies. The original worker trees stay untouched."""
from pathlib import Path
from ast import parse
root = Path(__file__).resolve().parent / "Portable" / "Roundtable 2"

def adapt(file, before, after):
    path=root / file
    source=path.read_text(encoding="utf-8-sig")
    if after in source: return
    if source.count(before)!=1: raise RuntimeError("Review the worker integration in "+str(path))
    text=source.replace(before,after)
    parse(text)
    path.write_text(text,encoding="utf-8")

# Embedded Python deliberately omits arbitrary installation .pth startup code.
# The packaged C-RADIO model still uses distutils on Python 3.12.
adapt("tools/corridorkey/roundtable_corridorkey.py","def main() -> int:",
      "def main() -> int:\n    import setuptools  # activate the bundled distutils compatibility layer")

# Fish 2 checkpoints supply the parameters through assign=True. Avoid allocating
# and randomising 4.5B temporary float32 weights and a 32K x 32K causal mask.
# The editor already limits the actual KV cache to 4096 in its voice worker.
adapt(".voice-runtime/fish-speech/fish_speech/models/text2semantic/llama.py",
      "        model = model_cls(config)", """        if load_weights and (Path(path) / "model.safetensors.index.json").is_file() and model_cls is DualARTransformer:
            config.max_seq_len = min(config.max_seq_len, 4096)
            with torch.device("meta"):
                model = model_cls(config)
            # Non-persistent buffers are the only values absent from the weights.
            model.freqs_cis = precompute_freqs_cis(config.max_seq_len, config.head_dim, config.rope_base)
            model.fast_freqs_cis = precompute_freqs_cis(config.num_codebooks, config.fast_head_dim, config.rope_base)
            model.causal_mask = torch.ones(config.max_seq_len, config.max_seq_len, dtype=torch.bool).tril_()
        else:
            model = model_cls(config)""")
