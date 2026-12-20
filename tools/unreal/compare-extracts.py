# Pluto - compares the PNGs Pluto's "Extract texture as PNG" wrote next to the test textures (testdata\unreal\ueX\T_*.png)
# with the pictures the generator put into testdata\unreal\expected (needs Pillow + numpy).
#   python -I tools\unreal\compare-extracts.py
import os, sys
import numpy as np
from PIL import Image

root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'testdata', 'unreal')
bad = 0
for d in sorted(os.listdir(root)):
    if not d.startswith('ue'):
        continue
    for f in sorted(os.listdir(os.path.join(root, d))):
        if not f.endswith('.png'):
            continue
        exp = os.path.join(root, 'expected', f'{d}_{f}')
        got = os.path.join(root, d, f)
        if not os.path.exists(exp):
            print(f'{d}/{f}: no expected picture (thumbnail extract?)', Image.open(got).size)
            continue
        a = np.asarray(Image.open(exp).convert('RGBA'), dtype=np.int32)
        b = np.asarray(Image.open(got).convert('RGBA'), dtype=np.int32)
        if a.shape != b.shape:
            print(f'{d}/{f}: SIZE {b.shape} != {a.shape}'); bad += 1; continue
        # compare colour where the expected pixel is visible (fully transparent pixels have no colour)
        vis = a[..., 3] > 0
        diff = np.abs(a - b)
        rgb = diff[..., :3][vis].max() if vis.any() else 0
        alpha = diff[..., 3].max()
        # Pluto keeps premultiplied 8-bit pixels: a colour under alpha a comes back within 255 / a steps.
        tol = (2 + 255.0 / np.maximum(a[..., 3], 1))[..., None]
        over = int(((diff[..., :3] > tol) & vis[..., None]).sum())
        ok = over == 0 and alpha <= 1
        bad += not ok
        print(f'{d}/{f}: {a.shape[1]}x{a.shape[0]} max diff rgb {rgb} alpha {alpha}, {over} over tolerance {"OK" if ok else "MISMATCH"}')
print('all match' if not bad else f'{bad} mismatches')
sys.exit(1 if bad else 0)
