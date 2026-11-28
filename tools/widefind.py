"""widefind.py [--gen src/gen] [--width 320] [--subst] [--func HEX ...]

First step of a true widescreen view (a wider 3D view, not a zoom): finds in
the recompiled code (instruction comments of src/gen/<tag>/*.c) the places
that know the screen is 320 wide.

  cull    cmp with 13Fh / 140h (right edge) - the polygon / sprite builders
          drop a shape past x 319.  These become rt_game_var[2] (the wide
          width, 0 = off) - see libs/widescreen/README.md
  centre  a store of A0h (x 160) to memory - candidates for the projection
          centre (OFX; Alien Trilogy: word 4ad614, set by 44e4d4)
  stride  imul / lea / add / shl-like uses of 140h - row pitch of the 320-wide
          frame; listed only, leave them alone (internal resolution handles
          those with rt_hr_w)
  other   the rest (mov reg, 140h ...) - read the function

--width W   the 1x width (default 320; 640 for SVGA games -> 27Fh / 280h / 140h)
--subst     print subst lines for every cull (paste into tools/subst_<tag>.txt
            after checking each function: a cull of the HUD or a menu must stay)
--func      only these functions

Run from the port folder.  Then: tools/substcheck.py, build, tools/cmpwide.py.
"""
import argparse, glob, os, re, sys

INSN = re.compile(r'/\* ([0-9a-f]{6,8}): ([^*]*?) \*/')
FUNC = re.compile(r'^void (\w+?)_([0-9a-f]{6,8})\(void\)\s*$')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gen', default='src/gen')
    ap.add_argument('--width', type=int, default=320)
    ap.add_argument('--subst', action='store_true')
    ap.add_argument('--func', nargs='*', default=[])
    a = ap.parse_args()
    W = a.width
    edge = {W - 1: 'W-1', W: 'W'}
    centre = W // 2
    only = {int(f, 16) for f in a.func}
    files = sorted(glob.glob(os.path.join(a.gen, '*', '*.c')))
    if not files:
        sys.exit('no generated code in %s (run from the port folder)' % a.gen)
    hits = {}   # func -> [(addr, kind, const, asm)]
    seen = set()
    for f in files:
        func = None
        for line in open(f, errors='replace'):
            fm = FUNC.match(line)
            if fm:
                func = int(fm.group(2), 16)
                continue
            for m in INSN.finditer(line):
                ia, asm = int(m.group(1), 16), m.group(2)
                if ia in seen or (only and func not in only):
                    continue
                mn, _, ops = asm.partition(' ')
                consts = [int(h, 16) for h in re.findall(r'(?<![\w-])0x([0-9a-f]+)\b', ops)]
                for c in consts:
                    k = None
                    if c in edge:
                        if mn == 'cmp':
                            k = 'cull'
                        elif mn in ('imul', 'lea', 'add', 'sub') and c == W:
                            k = 'stride'
                        else:
                            k = 'other'
                    elif (c == centre and mn == 'mov' and 'ptr [' in ops.split(',')[0]
                          and ops.rsplit(',', 1)[-1].strip() == hex(c)):   # the immediate, not a displacement
                        k = 'centre'
                    if k:
                        seen.add(ia)
                        hits.setdefault(func, []).append((ia, k, c, asm))
                        break
    tot = {}
    for fn in sorted(hits, key=lambda x: x or 0):
        hs = hits[fn]
        for h in hs:
            tot[h[1]] = tot.get(h[1], 0) + 1
        if a.subst:
            continue
        kinds = sorted({h[1] for h in hs})
        print('%s  %s' % ('%x' % fn if fn else '?', ' '.join('%s:%d' % (k, sum(1 for h in hs if h[1] == k)) for k in kinds)))
        for ia, k, c, asm in hs:
            print('    %x  %-6s %s' % (ia, k, asm))
    if a.subst:
        print('# widescreen culls (tools/widefind.py): the builders drop shapes past x %d - the wide view is rt_game_var[2] wide (0 = %d)' % (W - 1, W))
        for fn in sorted(hits, key=lambda x: x or 0):
            for ia, k, c, asm in hits[fn]:
                if k != 'cull':
                    continue
                e = ('(rt_game_var[2] ? rt_game_var[2] - 1u : 0x%xu)' % c) if c == W - 1 else ('(rt_game_var[2] ? rt_game_var[2] : 0x%xu)' % c)
                print('%x %x %s   # %x: %s' % (ia, c, e, fn or 0, asm))
    else:
        print('\n%d functions; %s' % (len(hits), ', '.join('%s %d' % kv for kv in sorted(tot.items()))))


if __name__ == '__main__':
    main()
