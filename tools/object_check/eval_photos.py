"""Runs the app's YOLO model on photos, then the object check on the box crop, and prints the numbers.

  py eval_photos.py <image or folder> ...
"""
import sys
from pathlib import Path

import cv2
import numpy as np
import torch
from PIL import Image

sys.path.insert(0, str(Path(__file__).parent))
import build_object_check as b  # noqa: E402

YOLO_DIR = Path(__file__).resolve().parents[2] / "build" / "Release" / "smartshelf_best_openvino_model"


def box_crop(bgr, box, pad=0.10):
    h, w = bgr.shape[:2]
    x1, y1, x2, y2 = box
    bw, bh = x2 - x1, y2 - y1
    side = max(bw, bh) * (1 + 2 * pad)
    cx, cy = (x1 + x2) / 2, (y1 + y2) / 2
    a, c = int(max(0, cx - side / 2)), int(min(w, cx + side / 2))
    d, e = int(max(0, cy - side / 2)), int(min(h, cy + side / 2))
    return Image.fromarray(cv2.cvtColor(bgr[d:e, a:c], cv2.COLOR_BGR2RGB))


MODE = "box"


def main(args):
    global MODE
    if args and args[0] in ("--soft", "--box"):
        MODE = args.pop(0)[2:]
    from ultralytics import YOLO
    yolo = YOLO(str(YOLO_DIR), task="segment")
    model, meta, text = b.load_for_eval()
    z = np.load(Path(__file__).parent / "embeddings.npz", allow_pickle=True)
    bank, bank_fruit = z["emb"], z["fruit"]
    files = []
    for a in args:
        p = Path(a)
        files += sorted(x for x in p.rglob("*") if x.suffix.lower() in (".jpg", ".jpeg", ".png")) if p.is_dir() else [p]
    cls = [c["name"] for c in meta["classes"]]
    grp = np.array([c["group"] for c in meta["classes"]])
    for f in files:
        bgr = cv2.imdecode(np.fromfile(str(f), np.uint8), cv2.IMREAD_COLOR)
        r = yolo.predict(bgr, conf=0.25, verbose=False, imgsz=640, retina_masks=True)[0]
        if len(r.boxes) == 0:
            print(f"{str(f)[-45:]:45s} YOLO: nothing")
            continue
        i = int(r.boxes.conf.argmax())
        label = r.names[int(r.boxes.cls[i])]
        crop = box_crop(bgr, r.boxes.xyxy[i].tolist())
        if MODE == "soft" and r.masks is not None:
            m = cv2.resize(r.masks.data[i].cpu().numpy().astype(np.float32), (bgr.shape[1], bgr.shape[0]))
            m = cv2.GaussianBlur(m, (15, 15), 0)[..., None]
            cut = (bgr.astype(np.float32) * m).astype(np.uint8)
            crop = box_crop(cut, r.boxes.xyxy[i].tolist(), pad=0.02)
        with torch.no_grad():
            e = b.image_features(model, torch.from_numpy(b.preprocess(crop)))
            e = (e / e.norm(dim=-1, keepdim=True)).numpy()[0]
        sims = bank @ e
        p = torch.softmax(torch.from_numpy(meta["logit_scale"] * (text.numpy() @ e)), 0).numpy()
        nn_p, nn_a = sims[bank_fruit == "pear"].max(), sims[bank_fruit == "avocado"].max()
        print(f"{str(f)[-45:]:45s} YOLO {label:7s} {float(r.boxes.conf[i]):.2f} | nn pear {nn_p:.3f} avocado {nn_a:.3f} | "
              f"unknown {p[grp == 'unknown'].sum():.2f} otherfruit {p[grp == 'fruit'].max():.2f} top={cls[int(p.argmax())]}")


if __name__ == "__main__":
    main(sys.argv[1:])
