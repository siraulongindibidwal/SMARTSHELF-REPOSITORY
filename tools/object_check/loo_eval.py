"""Leave-one-fruit-out test: does adding real rig/vendor crops to the bank help?"""
import re, sys
from pathlib import Path
import numpy as np, torch
from PIL import Image
sys.path.insert(0, str(Path(__file__).parent))
import build_object_check as b

crops = sorted(Path(sys.argv[1]).glob("*_CROPPED.png"))
model, meta, _ = b.load_for_eval()
bank = np.fromfile(b.OUT / "bank.bin", dtype=np.float32).reshape(-1, 512)
npear = meta["bank"]["pear"]
fruit = np.array(["pear"] * npear + ["avocado"] * (len(bank) - npear))
with torch.no_grad():
    E = np.concatenate([(lambda e: (e / e.norm(dim=-1, keepdim=True)).numpy())(
        b.image_features(model, torch.from_numpy(b.preprocess(Image.open(p))))) for p in crops])
ids = [re.match(r"(Avocado|Pear)_(\d+)_", p.name).groups() for p in crops]
kind = np.array([i[0].lower() for i in ids]); num = np.array([i[1] for i in ids])
for i, p in enumerate(crops):
    base = (bank[fruit == kind[i]] @ E[i]).max()
    others = (kind == kind[i]) & (num != num[i])          # same kind, but not this fruit
    loo = max(base, (E[others] @ E[i]).max()) if others.any() else base
    print(f"{p.name[:40]:40s} dataset-only {base:.3f}  +other test fruit {loo:.3f}")
np.save(Path(__file__).parent / "_test_crops.npy", E)
