"""Embeds a sample of the datasets with the exported CLIP model and prints the stats
we used to pick the object-check thresholds. Caches to embeddings.npz next to this script."""
import json
import os
import random
import sys
from pathlib import Path

import numpy as np
import torch
from PIL import Image

sys.path.insert(0, str(Path(__file__).parent))
import build_object_check as b  # noqa: E402

CACHE = Path(__file__).parent / "embeddings.npz"


def base(name):
    stem = Path(name).stem
    for tag in ("_mirrored", "_rot90", "_rot180", "_rot270"):
        stem = stem.split(tag)[0]
    return stem


def embed_all(model, paths):
    out = []
    with torch.no_grad():
        for i in range(0, len(paths), 32):
            x = np.concatenate([b.preprocess(Image.open(p)) for p in paths[i:i + 32]])
            e = b.image_features(model, torch.from_numpy(x))
            out.append((e / e.norm(dim=-1, keepdim=True)).numpy())
    return np.concatenate(out)


def main():
    model, meta, text = b.load_for_eval()
    random.seed(11)
    if CACHE.exists():
        z = np.load(CACHE, allow_pickle=True)
        emb, fruit, group, names = z["emb"], z["fruit"], z["group"], z["names"]
    else:
        paths, fruit, group, names = [], [], [], []
        for f in ("PEAR", "AVOCADO"):
            for sub in sorted(os.listdir(b.DATASETS / f)):
                d = b.DATASETS / f / sub
                if not d.is_dir() or sub in ("CALIBRATION_RESULT", "NULL", "OUTPUT"):
                    continue
                files = [x for x in os.listdir(d) if x.lower().endswith((".jpg", ".jpeg", ".png"))]
                orig = [x for x in files if "_mirrored" not in x and "_rot" not in x] or files
                for x in random.sample(orig, min(150, len(orig))):
                    paths.append(d / x)
                    fruit.append(f.lower())
                    group.append(sub)
                    names.append(f"{f}/{sub}/{base(x)}")
        emb = embed_all(model, paths)
        fruit, group, names = np.array(fruit), np.array(group), np.array(names)
        np.savez(CACHE, emb=emb, fruit=fruit, group=group, names=names)
    T = text.numpy()
    cls = [c["name"] for c in meta["classes"]]
    grp = np.array([c["group"] for c in meta["classes"]])
    p = torch.softmax(torch.from_numpy(meta["logit_scale"] * emb @ T.T), 1).numpy()
    unknown = p[:, grp == "unknown"].sum(1)
    otherfruit = p[:, grp == "fruit"]
    print("positives:", len(emb))
    for q in (50, 90, 95, 99, 99.5, 100):
        print(f"  p_unknown pct{q}: {np.percentile(unknown, q):.3f}   max other-fruit pct{q}: {np.percentile(otherfruit.max(1), q):.3f}")
    # which other-fruit classes steal pears / avocados
    top_other = np.array(cls)[grp == "fruit"][otherfruit.argmax(1)]
    for c in sorted(set(top_other)):
        m = top_other == c
        print(f"  top other-fruit {c:12s} n={m.sum():4d} max p={otherfruit.max(1)[m].max():.3f} pct95={np.percentile(otherfruit.max(1)[m], 95):.3f}")
    # nearest neighbour sim to other dataset images (from a different original photo)
    sims = emb @ emb.T
    same = names[:, None] == names[None, :]
    sims[same] = -1
    nn = sims.max(1)
    for f in ("pear", "avocado"):
        m = fruit == f
        print(f"  {f}: nearest-neighbour cos pct1={np.percentile(nn[m], 1):.3f} pct5={np.percentile(nn[m], 5):.3f} median={np.median(nn[m]):.3f}")
    np.save(Path(__file__).parent / "_tmp_nn.npy", nn)

    # negatives: laptop test captures (raw frames) or any images passed in
    negs = sys.argv[1:]
    if negs:
        e = embed_all(model, negs)
        pn = torch.softmax(torch.from_numpy(meta["logit_scale"] * e @ T.T), 1).numpy()
        s = e @ emb.T
        for i, n in enumerate(negs):
            top = cls[int(pn[i].argmax())]
            print(f"  NEG {Path(n).name[:40]:40s} nn={s[i].max():.3f} unknown={pn[i][grp=='unknown'].sum():.3f} "
                  f"otherfruit={pn[i][grp=='fruit'].max():.3f} supported={pn[i][grp=='supported'].sum():.3f} top={top}")


if __name__ == "__main__":
    main()
