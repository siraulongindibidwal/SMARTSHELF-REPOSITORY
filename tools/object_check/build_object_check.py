"""Exports CLIP (ViT-B/32, zero-shot) for the object check and evaluates it on the datasets.
Writes clip_vision.onnx and classes.json to smartshelf_object_check/.

  py build_object_check.py                 export + evaluate on the datasets
  py build_object_check.py --eval-only     evaluate the existing export
"""
import argparse
import json
import os
import random
import sys
from pathlib import Path

import numpy as np
import torch
from PIL import Image

HERE = Path(__file__).resolve().parent
OUT = HERE.parent.parent / "package" / "smartshelf_object_check"
MODEL_ID = "openai/clip-vit-base-patch32"
DATASETS = Path(r"C:\Users\Linuel\Downloads\DATASETS_AUTOENCODER_extracted\DATASETS_AUTOENCODER")

TEMPLATES = ["a photo of {}.", "a close-up photo of {}.", "a photo of {} on a tray.", "a cropped photo of {}."]

# group is supported / fruit / unknown, "name" is what shows on screen
CLASSES = [
    ("pear", "supported", ["a pear", "an asian pear", "a nashi pear", "a round pale yellow asian pear",
                           "a century pear", "a bruised pear", "a rotten pear with brown spots"]),
    ("avocado", "supported", ["an avocado", "a green avocado", "a dark purple avocado", "a ripe avocado",
                              "a rotten avocado", "a hass avocado"]),
    ("apple", "fruit", ["an apple", "a red apple", "a green apple", "a fuji apple"]),
    ("orange", "fruit", ["an orange", "a mandarin orange", "a ponkan orange"]),
    ("banana", "fruit", ["a banana", "a bunch of bananas"]),
    ("mango", "fruit", ["a mango", "a yellow mango", "a green mango"]),
    ("lemon", "fruit", ["a lemon", "a lime", "a calamansi"]),
    ("tomato", "fruit", ["a tomato"]),
    ("guava", "fruit", ["a guava"]),
    ("kiwi", "fruit", ["a kiwi fruit"]),
    ("peach", "fruit", ["a peach", "a nectarine"]),
    ("grapes", "fruit", ["grapes", "a bunch of grapes"]),
    ("papaya", "fruit", ["a papaya"]),
    ("dragon fruit", "fruit", ["a dragon fruit"]),
    ("pomegranate", "fruit", ["a pomegranate"]),
    ("strawberry", "fruit", ["a strawberry"]),
    ("sapodilla", "fruit", ["a sapodilla", "a chico fruit"]),
    ("persimmon", "fruit", ["a persimmon"]),
    ("mangosteen", "fruit", ["a mangosteen"]),
    ("coconut", "fruit", ["a coconut"]),
    ("potato", "fruit", ["a potato"]),
    ("onion", "fruit", ["an onion"]),
    ("person", "unknown", ["a person", "a human face", "a man's face", "a person's head"]),
    ("hand", "unknown", ["a human hand", "fingers", "an arm"]),
    ("leg", "unknown", ["a human leg", "a foot", "a knee", "a leg in pants"]),
    ("shoe", "unknown", ["a shoe", "a slipper"]),
    ("phone", "unknown", ["a mobile phone", "a smartphone"]),
    ("webcam", "unknown", ["a webcam", "a camera", "a laptop", "a computer"]),
    ("cable", "unknown", ["a cable", "a wire", "a charger"]),
    ("bottle", "unknown", ["a bottle", "a water bottle"]),
    ("cup", "unknown", ["a cup", "a mug"]),
    ("ball", "unknown", ["a ball", "a toy"]),
    ("empty", "unknown", ["an empty table", "an empty tray", "a white wall", "a floor"]),
    ("cloth", "unknown", ["a piece of cloth", "a bag", "a towel"]),
    ("paper", "unknown", ["a sheet of paper", "a cardboard box", "a book"]),
    ("tool", "unknown", ["a pen", "a tool", "a remote control"]),
]

MEAN = np.array([0.48145466, 0.4578275, 0.40821073], dtype=np.float32)
STD = np.array([0.26862954, 0.26130258, 0.27577711], dtype=np.float32)


def preprocess(img: Image.Image) -> np.ndarray:
    """Same preprocessing as the C++ app: pad to square, 224x224 bicubic, CLIP normalisation."""
    img = img.convert("RGB")
    w, h = img.size
    side = max(w, h)
    sq = Image.new("RGB", (side, side), (0, 0, 0))
    sq.paste(img, ((side - w) // 2, (side - h) // 2))
    x = np.asarray(sq.resize((224, 224), Image.BICUBIC), dtype=np.float32) / 255.0
    x = (x - MEAN) / STD
    return x.transpose(2, 0, 1)[None]


def text_features(model, batch):
    out = model.text_model(input_ids=batch["input_ids"], attention_mask=batch["attention_mask"])
    return model.text_projection(out.pooler_output)


def image_features(model, pixel_values):
    out = model.vision_model(pixel_values=pixel_values)
    return model.visual_projection(out.pooler_output)


def export():
    from transformers import CLIPModel, CLIPTokenizer

    model = CLIPModel.from_pretrained(MODEL_ID).eval()
    tok = CLIPTokenizer.from_pretrained(MODEL_ID)
    OUT.mkdir(parents=True, exist_ok=True)

    classes = []
    with torch.no_grad():
        for name, group, phrases in CLASSES:
            texts = [t.format(p) for p in phrases for t in TEMPLATES]
            batch = tok(texts, padding=True, return_tensors="pt")
            emb = text_features(model, batch)
            emb = emb / emb.norm(dim=-1, keepdim=True)
            mean = emb.mean(0)
            mean = mean / mean.norm()
            classes.append({"name": name, "group": group, "embedding": [round(float(v), 6) for v in mean]})

    class Vision(torch.nn.Module):
        def __init__(self, m):
            super().__init__()
            self.m = m

        def forward(self, pixel_values):
            e = image_features(self.m, pixel_values)
            return e / e.norm(dim=-1, keepdim=True)

    vision = Vision(model).eval()
    dummy = torch.zeros(1, 3, 224, 224)
    torch.onnx.export(vision, (dummy,), str(OUT / "clip_vision.onnx"), input_names=["pixel_values"],
                      output_names=["image_embeds"], opset_version=17, dynamo=False)
    meta = {
        "model": MODEL_ID + " (zero-shot, image encoder only)",
        "input": [1, 3, 224, 224],
        "mean": MEAN.tolist(),
        "std": STD.tolist(),
        "logit_scale": float(model.logit_scale.exp()),
        "classes": classes,
    }
    (OUT / "classes.json").write_text(json.dumps(meta), encoding="utf-8")
    print("exported to", OUT)
    return model


def load_for_eval():
    from transformers import CLIPModel
    model = CLIPModel.from_pretrained(MODEL_ID).eval()
    meta = json.loads((OUT / "classes.json").read_text(encoding="utf-8"))
    text = torch.tensor([c["embedding"] for c in meta["classes"]])
    return model, meta, text


def classify(model, meta, text, img):
    with torch.no_grad():
        e = image_features(model, torch.from_numpy(preprocess(img)))
        e = e / e.norm(dim=-1, keepdim=True)
        logits = meta["logit_scale"] * (e @ text.T)[0]
        p = torch.softmax(logits, 0).numpy()
    groups = {}
    for c, pi in zip(meta["classes"], p):
        groups[c["group"]] = groups.get(c["group"], 0) + float(pi)
    top = meta["classes"][int(p.argmax())]["name"]
    pear = float(p[[c["name"] for c in meta["classes"]].index("pear")])
    avo = float(p[[c["name"] for c in meta["classes"]].index("avocado")])
    return groups, top, pear, avo


def evaluate():
    model, meta, text = load_for_eval()
    random.seed(7)
    sets = []
    for fruit in ("PEAR", "AVOCADO"):
        for sub in sorted(os.listdir(DATASETS / fruit)):
            d = DATASETS / fruit / sub
            if not d.is_dir() or sub in ("CALIBRATION_RESULT", "NULL", "OUTPUT"):
                continue
            files = [f for f in os.listdir(d) if f.lower().endswith((".jpg", ".jpeg", ".png"))]
            # skip augmented copies (_mirrored/_rot) when there are originals
            orig = [f for f in files if "_mirrored" not in f and "_rot" not in f] or files
            sets.append((fruit.lower(), sub, [d / f for f in random.sample(orig, min(60, len(orig)))]))
    rows = []
    for fruit, sub, paths in sets:
        for pth in paths:
            g, top, pear, avo = classify(model, meta, text, Image.open(pth))
            rows.append((fruit, sub, g["supported"], g.get("fruit", 0), g.get("unknown", 0), top, pear, avo))
    rows_np = rows
    print(f"\n{'set':34s} n   supported>=0.5  >=0.35  right-fruit  median-supported  worst  (most common wrong top)")
    for fruit, sub, _ in sets:
        r = [x for x in rows_np if x[0] == fruit and x[1] == sub]
        sup = np.array([x[2] for x in r])
        right = np.mean([(x[6] > x[7]) == (fruit == "pear") for x in r])
        wrong = {}
        for x in r:
            if x[5] not in ("pear", "avocado"):
                wrong[x[5]] = wrong.get(x[5], 0) + 1
        print(f"{fruit + '/' + sub:34s} {len(r):3d}  {np.mean(sup >= 0.5):6.1%}        {np.mean(sup >= 0.35):6.1%}  "
              f"{right:6.1%}       {np.median(sup):.3f}            {sup.min():.3f}  {sorted(wrong.items(), key=lambda kv: -kv[1])[:3]}")
    allsup = np.array([x[2] for x in rows_np])
    print(f"\nALL fruit images: {len(rows_np)}; supported>=0.5: {np.mean(allsup >= .5):.1%}; >=0.35: {np.mean(allsup >= .35):.1%}; "
          f">=0.25: {np.mean(allsup >= .25):.1%}")
    return rows_np


def classify_files(paths):
    model, meta, text = load_for_eval()
    for p in paths:
        g, top, pear, avo = classify(model, meta, text, Image.open(p))
        print(f"{Path(p).name[:50]:50s} supported {g['supported']:.3f} fruit {g.get('fruit', 0):.3f} "
              f"unknown {g.get('unknown', 0):.3f} top={top} (pear {pear:.2f} avocado {avo:.2f})")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--eval-only", action="store_true")
    ap.add_argument("files", nargs="*", help="only classify these images")
    a = ap.parse_args()
    if a.files:
        classify_files(a.files)
        sys.exit()
    if not a.eval_only:
        export()
    evaluate()
