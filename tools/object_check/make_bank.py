"""Step 2 of the object check build (after build_object_check.py): converts clip_vision.onnx
to FP16 OpenVINO IR and writes bank.bin, CLIP embeddings of our own pear/avocado photos.

  py make_bank.py [--per-folder 400] [--extra <folder of *_CROPPED.png, named pear_* / avocado_*>]
"""
import argparse
import json
import os
import random
import sys
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
import build_object_check as b  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--per-folder", type=int, default=400)
    ap.add_argument("--extra", default="")
    a = ap.parse_args()
    import openvino as ov
    import torch
    from PIL import Image

    out = b.OUT
    onnx = out / "clip_vision.onnx"
    if onnx.exists():
        m = ov.convert_model(str(onnx))
        ov.save_model(m, str(out / "clip_vision.xml"), compress_to_fp16=True)
        print("saved", out / "clip_vision.xml")

    model, meta, _ = b.load_for_eval()
    random.seed(3)
    items = []
    for f in ("PEAR", "AVOCADO"):
        for sub in sorted(os.listdir(b.DATASETS / f)):
            d = b.DATASETS / f / sub
            if not d.is_dir() or sub in ("CALIBRATION_RESULT", "NULL", "OUTPUT"):
                continue
            files = [x for x in os.listdir(d) if x.lower().endswith((".jpg", ".jpeg", ".png"))]
            orig = [x for x in files if "_mirrored" not in x and "_rot" not in x] or files
            items += [(f.lower(), d / x) for x in random.sample(orig, min(a.per_folder, len(orig)))]
    if a.extra:
        for p in sorted(Path(a.extra).glob("*_CROPPED.png")):
            fruit = "pear" if p.name.lower().startswith("pear") else "avocado" if p.name.lower().startswith("avocado") else ""
            if fruit:
                items.append((fruit, p))
    embs = []
    with torch.no_grad():
        for i in range(0, len(items), 32):
            x = np.concatenate([b.preprocess(Image.open(p)) for _, p in items[i:i + 32]])
            e = b.image_features(model, torch.from_numpy(x))
            embs.append((e / e.norm(dim=-1, keepdim=True)).numpy().astype(np.float32))
    emb = np.concatenate(embs)
    order = np.argsort([0 if f == "pear" else 1 for f, _ in items], kind="stable")
    emb = emb[order]
    fruits = [items[i][0] for i in order]
    emb.tofile(out / "bank.bin")
    meta["bank"] = {"file": "bank.bin", "dim": int(emb.shape[1]), "pear": fruits.count("pear"),
                    "avocado": fruits.count("avocado"),
                    "note": "float32 rows, pear rows first, then avocado; CLIP embeddings of SmartShelf's own photos"}
    meta["thresholds"] = {"min_similarity": 0.84, "unknown_probability": 0.5}
    (out / "classes.json").write_text(json.dumps(meta), encoding="utf-8")
    print(f"bank: {fruits.count('pear')} pear + {fruits.count('avocado')} avocado embeddings -> {out / 'bank.bin'}")


if __name__ == "__main__":
    main()
