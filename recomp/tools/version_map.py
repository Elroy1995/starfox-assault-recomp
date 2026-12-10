"""Translate US (GF7E01) addresses into another version's, from config/<version>/from_GF7E01.txt
(written by match_versions.py) and the two versions' dtk symbols.

    vm = VersionMap("GF7P01")
    vm.addr(0x80072930)  -> the EU address of the same function / variable, or None
"""
import bisect
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SYM = re.compile(r"^(\S+) = \.(\w+):0x([0-9A-Fa-f]+); // type:(\w+)(?: size:0x([0-9A-Fa-f]+))?")


def _symbols(ver):
    funcs, objs = [], []
    for line in open(os.path.join(ROOT, "config", ver, "symbols.txt"), encoding="utf-8"):
        m = SYM.match(line)
        if not m:
            continue
        a, size = int(m.group(3), 16), int(m.group(5) or "0", 16)
        (funcs if m.group(4) == "function" else objs).append((a, size, m.group(1), m.group(2)))
    funcs.sort()
    objs.sort()
    return funcs, objs


class VersionMap:
    def __init__(self, ver):
        self.ver = ver
        self.func, self.fsize, self.data, self.mfunc = {}, {}, {}, {}
        self.us_name = {}
        for line in open(os.path.join(ROOT, "config", ver, "from_GF7E01.txt"), encoding="utf-8"):
            p = line.split()
            if not p or p[0].startswith("#"):
                continue
            if p[0] == "func":
                a, b = int(p[1], 16), int(p[2], 16)
                self.func[a] = b
                self.fsize[a] = (int(p[3], 16), int(p[4], 16))
                self.us_name[b] = p[5]
            elif p[0] == "data":
                self.data[int(p[1], 16)] = (int(p[2], 16), int(p[3]))
            elif p[0] == "mfunc":
                self.mfunc[(p[1], int(p[3], 16))] = (int(p[2], 16), p[6])  # (module, EU off) -> (US off, US name)
            elif p[0] == "sda":
                self.sda = tuple(int(x, 16) for x in p[1:5])
        self.us_funcs, self.us_objs = _symbols("GF7E01")
        self.eu_funcs, self.eu_objs = _symbols(ver)
        self._fkeys = [f[0] for f in self.us_funcs]
        self._okeys = [o[0] for o in self.us_objs]
        self.eu_obj_at = {o[0]: o for o in self.eu_objs}
        # data objects: the EU start of each US object, by the votes of addresses inside it
        self.obj = {}
        votes = {}
        for x, (y, n) in self.data.items():
            i = bisect.bisect_right(self._okeys, x) - 1
            if i >= 0 and self.us_objs[i][0] <= x < self.us_objs[i][0] + max(self.us_objs[i][1], 1):
                s = self.us_objs[i][0]
                votes.setdefault(s, {}).setdefault(y - (x - s), 0)
                votes[s][y - (x - s)] += n
        for s, v in votes.items():
            self.obj[s] = max(v.items(), key=lambda kv: kv[1])[0]
        self._sec_delta()

    def _sec_delta(self):
        """Per US data section: the most common shift, for addresses nothing in the code touches directly."""
        from collections import Counter
        self.sec_shift = {}
        c = {}
        for s, e in self.obj.items():
            i = bisect.bisect_right(self._okeys, s) - 1
            c.setdefault(self.us_objs[i][3], Counter())[e - s] += 1
        for sec, cnt in c.items():
            self.sec_shift[sec] = cnt.most_common(1)[0][0]

    def _words(self, ver):
        if not hasattr(self, "_dols"):
            self._dols = {}
        if ver not in self._dols:
            import struct
            d = open(os.path.join(ROOT, "orig", ver, "sys", "main.dol"), "rb").read()
            u = lambda o: struct.unpack_from(">I", d, o)[0]
            self._dols[ver] = [(u(0x48 + i * 4), d[u(i * 4):u(i * 4) + u(0x90 + i * 4)]) for i in range(18) if u(0x90 + i * 4)]
        return self._dols[ver]

    def _word(self, ver, a):
        import struct
        for base, data in self._words(ver):
            if base <= a < base + len(data) - 3:
                return struct.unpack_from(">I", data, a - base)[0]
        return 0

    def _calls(self, ver, start, size):
        """[(address after the call, call target)] of the bl instructions in a function."""
        out = []
        for pc in range(start, start + size, 4):
            w = self._word(ver, pc)
            if w >> 26 == 18 and (w & 3) == 1:
                out.append((pc + 4, (pc + (((w & 0x3FFFFFC) ^ 0x2000000) - 0x2000000)) & 0xFFFFFFFF))
        return out

    def _after_call(self, s, a):
        """a is just after a call in US function s, whose size differs in the other version: the matching
        call there (the same callee, the same how-manyth call to it)."""
        us = self._calls("GF7E01", s, self.fsize[s][0])
        tgt = dict(us).get(a)
        if tgt is None or tgt not in self.func:
            return None
        k = [x for x, t in us if t == tgt].index(a)
        eu = [x for x, t in self._calls(self.ver, self.func[s], self.fsize[s][1]) if t == self.func[tgt]]
        return eu[k] if len(eu) == len([1 for _, t in us if t == tgt]) else None

    def func_containing(self, a):
        i = bisect.bisect_right(self._fkeys, a) - 1
        if i >= 0 and self.us_funcs[i][0] <= a < self.us_funcs[i][0] + self.us_funcs[i][1]:
            return self.us_funcs[i]
        return None

    def addr(self, a, why=None):
        """The other version's address for US address a (or None). why, a list, gets how it was found."""
        note = why.append if why is not None else (lambda s: None)
        if a < 0x80003100 or a >= self.us_objs[-1][0] + self.us_objs[-1][1]:
            note("fixed")
            return a  # low memory (OS globals) and anything outside the program are the same
        if a in self.func:
            note("function")
            return self.func[a]
        f = self.func_containing(a)
        if f:
            s = f[0]
            if s in self.func and self.fsize[s][0] == self.fsize[s][1]:
                note("inside a function")
                return self.func[s] + (a - s)
            r = self._after_call(s, a) if s in self.func else None
            if r is not None:
                note("return address of a matching call")
                return r
            note("inside an unmatched function")
            return None
        if a in self.data:
            note("data")
            return self.data[a][0]
        i = bisect.bisect_right(self._okeys, a) - 1
        if i >= 0:
            s, size, name, sec = self.us_objs[i]
            if s in self.obj and a < s + max(size, 1):
                note(f"inside {name}")
                return self.obj[s] + (a - s)
            if sec in self.sec_shift and sec in ("bss", "sbss", "sdata", "sdata2", "data", "rodata", "sbss2"):
                note(f"{sec} shift")
                return a + self.sec_shift[sec]
        return None
