"""Contrast numbers for a run's views, to compare lighting setups by more than mean brightness. CPU only.

  python -B tools/cell_viewer/contrast.py <cell> <run> [<cell> <run> ...]

Per view, on display-linear luma (the PNG with the sRGB curve removed):
  range   stops between the 5th and 95th percentile
  local   mean absolute difference, in stops, between a pixel and its 65-pixel neighborhood: shading and shadow
          detail at object scale. Texture detail is blurred away first (9 pixels), so it measures light, not albedo.
"""
import os
import sys

import numpy as np
from PIL import Image
from scipy.ndimage import uniform_filter

HERE = os.path.dirname(os.path.abspath(__file__))


def measure(path):
    a = np.asarray(Image.open(path).convert('RGB')).astype(np.float64) / 255.0
    lin = np.where(a <= 0.04045, a / 12.92, ((a + 0.055) / 1.055) ** 2.4)
    y = lin @ np.array([0.2126, 0.7152, 0.0722])
    s = np.log2(np.maximum(uniform_filter(y, 9), 1e-4))
    p5, p95 = np.percentile(s, [5, 95])
    return p95 - p5, float(np.mean(np.abs(s - uniform_filter(s, 65))))


def main():
    args = sys.argv[1:]
    for cell, run in zip(args[0::2], args[1::2]):
        folder = os.path.join(HERE, 'work', cell, 'runs', run)
        rows = []
        for n in sorted(os.listdir(folder)):
            if n.startswith('view_') and n.endswith('.png'):
                r, l = measure(os.path.join(folder, n))
                rows.append('%s range %.2f local %.3f' % (n[:-4], r, l))
        print('%s %s: %s' % (cell, run, ' | '.join(rows)))


if __name__ == '__main__':
    main()
