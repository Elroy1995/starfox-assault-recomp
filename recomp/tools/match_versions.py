#!/usr/bin/env python3
"""Pair the US program (GF7E01) with another version (GF7P01, Europe) function by function, and from the
paired code pair up the data addresses as well.

The two programs are the same source built twice, so the functions come in the same order and, apart from
addresses, mostly the same instructions. This aligns the two function lists on a fingerprint of each
function (its instructions with every address field blanked out), then walks each matched pair instruction
by instruction: where both load an address (lis + addi/load, or r13/r2-relative), the two addresses are
the same variable, and where both call a function, the two callees are the same function.

Writes config/<version>/from_GF7E01.txt:
    func <US addr> <EU addr> <size US> <size EU> <US name>
    data <US addr> <EU addr> <votes>
and for each REL module the same for its functions as "mfunc <module> <US offset> <EU offset> ...".

Usage: python recomp/tools/match_versions.py [GF7P01]
"""
import difflib
import os
import re
import struct
import sys
from collections import Counter, defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SYM = re.compile(r"^(\S+) = \.(\w+):0x([0-9A-Fa-f]+); // type:(\w+)(?: size:0x([0-9A-Fa-f]+))?")
LOADSTORE = set(range(32, 56)) | {48, 49, 50, 51, 52, 53, 54, 55}


def load_dol(path):
    b = open(path, "rb").read()
    u = lambda o: struct.unpack_from(">I", b, o)[0]
    return [(u(0x48 + i * 4), b[u(i * 4):u(i * 4) + u(0x90 + i * 4)]) for i in range(18) if u(0x90 + i * 4)]


def word_at(segs, a):
    for base, data in segs:
        if base <= a < base + len(data) - 3:
            return struct.unpack_from(">I", data, a - base)[0]
    return None


def load_funcs(path, sections=None):
    out = []
    for line in open(path, encoding="utf-8"):
        m = SYM.match(line)
        if m and m.group(4) == "function" and m.group(5) and (sections is None or m.group(2) in sections):
            out.append((int(m.group(3), 16), int(m.group(5), 16), m.group(1)))
    out.sort()
    return out


def sda_bases(segs):
    """r13 and r2 as __init_registers sets them (lis/ori pairs)."""
    regs = {}
    for base, data in segs:
        if base != 0x80003100:
            continue
        for i in range(0, len(data) - 4, 4):
            w = struct.unpack_from(">I", data, i)[0]
            op, rd, ra, imm = w >> 26, (w >> 21) & 31, (w >> 16) & 31, w & 0xFFFF
            if op == 15 and ra == 0 and rd in (2, 13):
                regs[rd] = imm << 16
            elif op == 24 and rd == ra and rd in (2, 13) and rd in regs and (w >> 21) & 31 == rd:
                regs[rd] |= imm
            elif op == 24 and ra in (2, 13) and rd == ra:
                regs[ra] = regs.get(ra, 0) | imm
    return regs.get(13), regs.get(2)


def fingerprint(words):
    """Instructions with address fields blanked: branch targets, immediates of lis/addi/ori, the displacement
    of r13/r2-relative loads and stores."""
    out = []
    for w in words:
        op = w >> 26
        ra = (w >> 16) & 31
        if op == 18:
            w &= 0xFC000003
        elif op in (14, 15, 24, 25) or (op in LOADSTORE and ra in (2, 13)):
            w &= 0xFFFF0000
        out.append(w)
    return hash(tuple(out))


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


def walk_pair(wa, wb, aa, ab, sda_a, sda_b, data_votes, call_votes):
    """Pair the addresses two matching functions use. wa/wb are their words, aa/ab their start addresses."""
    hi_a, hi_b = {}, {}
    for i, (x, y) in enumerate(zip(wa, wb)):
        opx, opy = x >> 26, y >> 26
        if opx != opy:
            hi_a.clear(); hi_b.clear()
            continue
        op = opx
        rd, ra = (x >> 21) & 31, (x >> 16) & 31
        if op == 18 and (x & 1) and not (x & 2):  # bl
            tx = (aa + i * 4 + (((x & 0x3FFFFFC) ^ 0x2000000) - 0x2000000)) & 0xFFFFFFFF
            ty = (ab + i * 4 + (((y & 0x3FFFFFC) ^ 0x2000000) - 0x2000000)) & 0xFFFFFFFF
            call_votes[(tx, ty)] += 1
            continue
        if op == 15 and ra == 0:  # lis
            hi_a[rd] = (x & 0xFFFF) << 16
            hi_b[(y >> 21) & 31] = (y & 0xFFFF) << 16
            continue
        if op in (14, 24) or op in LOADSTORE:
            ry = (y >> 16) & 31
            if ra in (2, 13) and ra == ry:
                base_a = sda_a[0] if ra == 13 else sda_a[1]
                base_b = sda_b[0] if ra == 13 else sda_b[1]
                if base_a is not None and base_b is not None:
                    data_votes[((base_a + sx16(x & 0xFFFF)) & 0xFFFFFFFF, (base_b + sx16(y & 0xFFFF)) & 0xFFFFFFFF)] += 1
            elif ra in hi_a and ry in hi_b:
                lo_a = (x & 0xFFFF) if op == 24 else sx16(x & 0xFFFF)
                lo_b = (y & 0xFFFF) if op == 24 else sx16(y & 0xFFFF)
                data_votes[((hi_a[ra] + lo_a) & 0xFFFFFFFF, (hi_b[ry] + lo_b) & 0xFFFFFFFF)] += 1
        # a register written by anything else no longer holds a lis value
        if op not in (36, 37, 38, 39, 44, 45, 52, 53, 54, 55):  # (stores don't write rd)
            hi_a.pop(rd, None); hi_b.pop((y >> 21) & 31, None)


def align(fa, fb, words_a, words_b):
    """Pair two function lists in order on their fingerprints; returns [(ia, ib)]."""
    ka = [(s, fingerprint(words_a(a, s))) for a, s, _ in fa]
    kb = [(s, fingerprint(words_b(a, s))) for a, s, _ in fb]
    sm = difflib.SequenceMatcher(None, ka, kb, autojunk=False)
    pairs = []
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal" or (tag == "replace" and i2 - i1 == j2 - j1):
            pairs += [(i1 + k, j1 + k, tag == "equal") for k in range(i2 - i1)]
        elif tag == "replace":  # different counts: pair what has the same sizes, in order
            sub = difflib.SequenceMatcher(None, [s for s, _ in ka[i1:i2]], [s for s, _ in kb[j1:j2]], autojunk=False)
            for t2, a1, a2, b1, b2 in sub.get_opcodes():
                if t2 == "equal":
                    pairs += [(i1 + a1 + k, j1 + b1 + k, False) for k in range(a2 - a1)]
    return pairs


def main():
    ver = sys.argv[1] if len(sys.argv) > 1 else "GF7P01"
    us_segs = load_dol(os.path.join(ROOT, "orig", "GF7E01", "sys", "main.dol"))
    eu_segs = load_dol(os.path.join(ROOT, "orig", ver, "sys", "main.dol"))
    words = lambda segs: (lambda a, s: [word_at(segs, a + i) or 0 for i in range(0, s, 4)])
    wu, we = words(us_segs), words(eu_segs)
    fu = load_funcs(os.path.join(ROOT, "config", "GF7E01", "symbols.txt"))
    fe = load_funcs(os.path.join(ROOT, "config", ver, "symbols.txt"))
    sda_u, sda_e = sda_bases(us_segs), sda_bases(eu_segs)
    print(f"r13/r2: US {sda_u[0]:08X}/{sda_u[1]:08X}, {ver} {sda_e[0]:08X}/{sda_e[1]:08X}")

    pairs = align(fu, fe, wu, we)
    data_votes, call_votes = Counter(), Counter()
    exact = 0
    for i, j, same in pairs:
        a, s, _ = fu[i]
        b, t, _ = fe[j]
        exact += same
        if s == t:
            walk_pair(wu(a, s), we(b, t), a, b, sda_u, sda_e, data_votes, call_votes)
    func_map = {fu[i][0]: fe[j][0] for i, j, _ in pairs}
    # calls seen in matched code confirm (or add) function pairs
    eu_starts = {a for a, _, _ in fe}
    added = bad = 0
    for (x, y), n in call_votes.items():
        if x in func_map:
            bad += func_map[x] != y
        elif y in eu_starts and y not in set(func_map.values()):
            func_map[x] = y
            added += 1
    print(f"main.dol: {len(fu)} US functions, {len(fe)} {ver}; paired {len(pairs)} ({exact} identical apart from "
          f"addresses), {added} more from calls, {bad} calls disagreeing")

    # data: the address each US address goes with most
    best = {}
    for (x, y), n in data_votes.items():
        if x not in best or n > best[x][1]:
            best[x] = (y, n)
    out = open(os.path.join(ROOT, "config", ver, "from_GF7E01.txt"), "w", newline="\n")
    out.write(f"# US (GF7E01) -> {ver}: written by recomp/tools/match_versions.py\n")
    out.write(f"sda {sda_u[0]:08X} {sda_e[0]:08X} {sda_u[1]:08X} {sda_e[1]:08X}\n")
    sizes_e = {a: s for a, s, _ in fe}
    for a, s, n in fu:
        if a in func_map:
            out.write(f"func {a:08X} {func_map[a]:08X} {s:X} {sizes_e.get(func_map[a], 0):X} {n}\n")
    for x in sorted(best):
        out.write(f"data {x:08X} {best[x][0]:08X} {best[x][1]}\n")
    print(f"data addresses paired: {len(best)}")

    # REL modules: pair functions by offset within the module's .text
    nm = 0
    for mod in sorted(os.listdir(os.path.join(ROOT, "config", "GF7E01"))):
        pu = os.path.join(ROOT, "config", "GF7E01", mod, "symbols.txt")
        pe = os.path.join(ROOT, "config", ver, mod, "symbols.txt")
        if not (os.path.isfile(pu) and os.path.isfile(pe)):
            continue
        ru = open(os.path.join(ROOT, "orig", "GF7E01", "files", mod + ".rel"), "rb").read()
        re_ = open(os.path.join(ROOT, "orig", ver, "files", mod + ".rel"), "rb").read()

        def text_of(rel):
            nsec, secoff = struct.unpack_from(">II", rel, 0x0C)
            for k in range(nsec):
                off, size = struct.unpack_from(">II", rel, secoff + k * 8)
                if off & 1 and size:
                    return rel[off & ~1: (off & ~1) + size]
            return b""
        tu, te = text_of(ru), text_of(re_)
        mw = lambda t: (lambda a, s: [struct.unpack_from(">I", t, a + i)[0] if a + i + 4 <= len(t) else 0
                                      for i in range(0, s, 4)])
        gu = load_funcs(pu, {"text"})
        ge = load_funcs(pe, {"text"})
        mp = align(gu, ge, mw(tu), mw(te))
        for i, j, _ in mp:
            out.write(f"mfunc {mod} {gu[i][0]:X} {ge[j][0]:X} {gu[i][1]:X} {ge[j][1]:X} {gu[i][2]}\n")
        same = "same file" if ru == re_ else f"{len(mp)}/{len(gu)} paired"
        print(f"  {mod}: {len(gu)} US functions, {len(ge)} {ver}: {same}")
        nm += 1
    out.close()


if __name__ == "__main__":
    main()
