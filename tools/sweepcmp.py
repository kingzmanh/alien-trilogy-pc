"""sweepcmp.py WIDE_DIR REF_DIR [--n 2] [--top 6] [--out sweepcmp.png] [--tol 24]

Compares AT_SWEEP frames (src/game/hires.c): the middle 320*N columns of each
wide frame against the 4:3 frame of the same view (same file name).  Only the
3D view is compared (1x rows 24-168, columns 8-216: no HUD panels, no gun).
Prints the frames with the most differing pixels and writes a picture of the
worst ones: wide middle | 4:3 | difference.
Frames are raw 15-bit (x:1 r:5 g:5 b:5), width from the file size.
"""
import argparse, os, sys
from PIL import Image


def load(path, n):
    d = open(path, 'rb').read()
    h = 240 * n
    w = len(d) // 2 // h
    im = Image.frombytes('RGB', (w, h), bytes(
        b for i in range(0, w * h * 2, 2)
        for c in [d[i] | d[i + 1] << 8]
        for b in (((c >> 10) & 31) << 3, ((c >> 5) & 31) << 3, (c & 31) << 3)))
    return im


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('wide')
    ap.add_argument('ref')
    ap.add_argument('--n', type=int, default=2)
    ap.add_argument('--top', type=int, default=6)
    ap.add_argument('--tol', type=int, default=24)
    ap.add_argument('--out', default='sweepcmp.png')
    a = ap.parse_args()
    n = a.n
    res = []
    for f in sorted(os.listdir(a.ref)):
        pw = os.path.join(a.wide, f)
        if not os.path.exists(pw):
            continue
        r = load(os.path.join(a.ref, f), n)
        w = load(pw, n)
        off = (w.width - 320 * n) // 2
        box = (8 * n, 24 * n, 216 * n, 168 * n)
        wm = w.crop((off + box[0], box[1], off + box[2], box[3]))
        rm = r.crop(box)
        pa, pb = wm.load(), rm.load()
        bad = 0
        diff = Image.new('RGB', wm.size)
        pd = diff.load()
        for y in range(wm.height):
            for x in range(wm.width):
                p, q = pa[x, y], pb[x, y]
                if max(abs(p[0] - q[0]), abs(p[1] - q[1]), abs(p[2] - q[2])) > a.tol:
                    bad += 1
                    pd[x, y] = (255, 0, 255)
        res.append((bad, f, wm, rm, diff))
    res.sort(key=lambda t: -t[0])
    tot = sum(1 for t in res if t[0] > 50)
    print('%d frames compared, %d with > 50 differing pixels' % (len(res), tot))
    for bad, f, *_ in res[:max(a.top, 12)]:
        print('  %-16s %6d' % (f, bad))
    worst = [t for t in res[:a.top] if t[0] > 50]
    if worst:
        W, H = worst[0][2].size
        out = Image.new('RGB', (W * 3, H * len(worst)))
        for i, (bad, f, wm, rm, diff) in enumerate(worst):
            out.paste(wm, (0, i * H)); out.paste(rm, (W, i * H)); out.paste(diff, (2 * W, i * H))
        out.save(a.out)
        print('picture:', a.out)


if __name__ == '__main__':
    main()
