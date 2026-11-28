"""substcheck.py [tools/subst_<tag>.txt ...] [--gen src/gen] [--fix]

Checks substitution files before recomp.py reads them (recomp stops at the
first bad line, or crashes with IndexError on a short one).

Line format:  <hex insn addr> <hex old constant> <C expression>   # comment

Checks:
  - CRLF line ends (recomp splits on whitespace, a stray CR ends up in the C
    expression)                                   --fix rewrites the file LF-only
  - fewer than 3 fields, address/constant not hex, empty expression
  - unbalanced () in the expression
  - the same (address, constant) twice (the second never matches - the first
    already replaced the constant)
  - with generated code present (src/gen/<tag>/*.c, from a previous build):
    the address is a recompiled instruction and the constant occurs in it
    (as an immediate or a displacement); a negative displacement
    ([ebp - 0x10]) is shown as a warning - recomp writes it as 0xfffffff0u

Run from the port folder.  Exit code 1 when an error was found.
"""
import argparse, glob, os, re, sys

INSN = re.compile(r'/\* ([0-9a-f]{6,8}): ([^*]*?) \*/')


def load_insns(gen):
    insns = {}
    for f in glob.glob(os.path.join(gen, '*', '*.c')):
        for line in open(f, errors='replace'):
            for m in INSN.finditer(line):
                insns.setdefault(int(m.group(1), 16), m.group(2))
    return insns


def consts_of(asm):
    ops = asm.partition(' ')[2]
    out = set()
    for tok in re.findall(r'(-?\s*0x[0-9a-f]+|(?<![\w])-?\d+(?![\w]))', ops):
        t = tok.replace(' ', '')
        v = int(t, 0)
        out.add(v & 0xffffffff)
        if v < 0:
            out.add(-v)
    return out


def check(path, insns, fix):
    raw = open(path, 'rb').read()
    errs = warns = 0
    if b'\r' in raw:
        if fix:
            open(path, 'wb').write(raw.replace(b'\r\n', b'\n').replace(b'\r', b'\n'))
            print('%s: CRLF line ends -> LF (fixed)' % path)
            raw = open(path, 'rb').read()
        else:
            print('%s: ERROR CRLF line ends (run with --fix)' % path)
            errs += 1
    seen = {}
    for n, line in enumerate(raw.decode('latin-1').split('\n'), 1):
        body = line.split('#')[0].strip()
        if not body:
            continue
        where = '%s:%d' % (path, n)
        w = body.split(None, 2)
        if len(w) < 3 or not w[2].strip():
            print('%s: ERROR needs "<addr> <old const> <C expr>": %s' % (where, body)); errs += 1; continue
        try:
            a, old = int(w[0], 16), int(w[1], 16)
        except ValueError:
            print('%s: ERROR address/constant not hex: %s' % (where, body)); errs += 1; continue
        expr = w[2].strip()
        depth = 0
        for ch in expr:
            depth += (ch == '(') - (ch == ')')
            if depth < 0:
                break
        if depth:
            print('%s: ERROR unbalanced () in %s' % (where, expr)); errs += 1
        if (a, old) in seen:
            print('%s: ERROR %x %x already at line %d (only the first replaces it)' % (where, a, old, seen[(a, old)])); errs += 1
        seen.setdefault((a, old), n)
        if insns:
            asm = insns.get(a)
            if asm is None:
                print('%s: ERROR %x is not a recompiled instruction start' % (where, a)); errs += 1
            elif old not in consts_of(asm):
                neg = (-old) & 0xffffffff
                if ('- 0x%x' % neg) in asm or ('-0x%x' % neg) in asm:
                    print('%s: warning %x: %x is a negative displacement in "%s"' % (where, a, old, asm)); warns += 1
                else:
                    print('%s: ERROR constant %x not in %x "%s"' % (where, old, a, asm)); errs += 1
    print('%s: %d lines, %d errors, %d warnings%s' % (path, len(seen), errs, warns,
          '' if insns else ' (no generated code - instructions not checked)'))
    return errs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('files', nargs='*')
    ap.add_argument('--gen', default='src/gen')
    ap.add_argument('--fix', action='store_true')
    a = ap.parse_args()
    files = a.files or sorted(glob.glob(os.path.join('tools', 'subst_*.txt')))
    if not files:
        sys.exit('no tools/subst_*.txt here (run from the port folder)')
    insns = load_insns(a.gen)
    errs = sum(check(f, insns, a.fix) for f in files)
    sys.exit(1 if errs else 0)


if __name__ == '__main__':
    main()
