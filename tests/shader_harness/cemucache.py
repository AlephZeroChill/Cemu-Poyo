"""Read-only parser for Cemu's FileCache v3 + transferable shader/pipeline entries."""
import os
import re
import struct
import zlib
import zstandard

REPO = os.environ.get(
    "CEMU_REPO",
    os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")),
)
COMMON = os.path.join(REPO, "src", "Cafe", "HW", "Latte", "Common")


def _load_dict(path, sym, comp_len, raw_len):
    with open(path, encoding="utf-8", errors="replace") as f:
        src = f.read()
    m = re.search(r"const uint8 %s\[[^\]]*\]\s*=" % sym, src)
    i = m.start()
    body = src[src.index("{", i) + 1 : src.index("};", i)]
    body = re.sub(r"//[^\n]*", "", body)
    data = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{1,2})\b", body))
    raw = zstandard.ZstdDecompressor().decompress(data[:comp_len], max_output_size=raw_len)
    return zstandard.ZstdCompressionDict(raw)


REG_DICT = _load_dict(os.path.join(COMMON, "RegisterSerializer.cpp"), "s_regDataDict", 0x5AD2, 0x1B800)
SHD_DICT = _load_dict(os.path.join(COMMON, "ShaderSerializer.cpp"), "s_shaderDict", 0xA985, 0x1B800)

with open(os.path.join(COMMON, "RegisterSerializer.cpp"), encoding="utf-8", errors="replace") as _f:
    _src = _f.read()
_m = _src[_src.index("g_gpuRegSerializerMapping_v1[] =") :]
_m = _m[: _m.index("};")]
REGMAP = [(int(a, 16), int(b, 16)) for a, b in re.findall(r"\{(0x[0-9A-Fa-f]+),\s*(0x[0-9A-Fa-f]+)\}", _m)]
assert sum(c for _, c in REGMAP) == 1854, sum(c for _, c in REGMAP)
REGIDX = {}
_i = 0
for a, c in REGMAP:
    for k in range(c):
        REGIDX[a + k] = _i
        _i += 1


class Regs:
    __slots__ = ("raw",)

    def __init__(self, raw):
        self.raw = raw

    def __getitem__(self, addr):
        return self.raw[REGIDX[addr]]

    def get(self, addr, d=0):
        i = REGIDX.get(addr)
        return self.raw[i] if i is not None else d


class R:
    def __init__(self, b):
        self.b = b
        self.p = 0

    def u8(self):
        v = self.b[self.p]
        self.p += 1
        return v

    def u16(self):
        v = struct.unpack_from(">H", self.b, self.p)[0]
        self.p += 2
        return v

    def u32(self):
        v = struct.unpack_from(">I", self.b, self.p)[0]
        self.p += 4
        return v

    def u64(self):
        v = struct.unpack_from(">Q", self.b, self.p)[0]
        self.p += 8
        return v

    def data(self, n):
        v = self.b[self.p : self.p + n]
        if len(v) != n:
            raise EOFError
        self.p += n
        return v


_regD = zstandard.ZstdDecompressor(dict_data=REG_DICT)
_shdD = zstandard.ZstdDecompressor(dict_data=SHD_DICT)


def read_regs(r):
    assert r.u8() == 1
    n = r.u16()
    rle = _regD.decompress(r.data(n), max_output_size=8192)
    out = []
    q = R(rle)
    while len(out) < 1854:
        pat = q.u8()
        c = pat & 0x7F
        assert c
        if pat & 0x80:
            out.extend([0] * c)
        else:
            out.extend(struct.unpack(">%dI" % c, q.data(c * 4)))
    assert len(out) == 1854
    return Regs(tuple(out))


def read_prog(r):
    assert r.u8() == 1
    size = r.u32()
    csize = r.u32()
    return _shdD.decompress(r.data(csize), max_output_size=size)


def cache_entries(path):
    """Yield (name1, name2, bytes); tolerates sparse/corrupt entries, never reads the whole file."""
    with open(path, "rb") as f:
        fsize = os.fstat(f.fileno()).st_size
        magic, extra = struct.unpack("<II", f.read(8))
        dataoff, tabOff = struct.unpack("<QQ", f.read(16))
        (tabSize,) = struct.unpack("<I", f.read(4))
        assert magic == 0x8371B696, hex(magic)
        f.seek(dataoff + tabOff)
        tab = f.read(tabSize)
        for i in range(0, len(tab) - 31, 32):
            n1, n2, off, size, flags = struct.unpack_from("<QQQIB", tab, i)
            if n1 == 0 and n2 == 0:
                continue
            if n1 == 0xEFEFEFEFEFEFEFEF:
                continue
            if size > 64 << 20 or dataoff + off + size > fsize:
                continue
            f.seek(dataoff + off)
            raw = f.read(size)
            if flags & 1:
                try:
                    raw = zlib.decompress(raw[4:])
                except zlib.error:
                    continue
            yield n1, n2, raw


def shaders(path):
    bad = 0
    for n1, n2, raw in cache_entries(path):
        try:
            r = R(raw)
            vt = r.u8()
            t = vt >> 4
            assert vt & 15 == 1
            base, aux = r.u64(), r.u64()
            extra = r.u16() if t == 1 else r.u8()
            regs = read_regs(r)
            progs = [read_prog(r)]
            if t in (0, 1):
                progs.append(read_prog(r))
            yield dict(
                type="VGP"[t],
                base=base,
                aux=aux,
                extra=extra,
                regs=regs,
                prog=progs[-1],
                other=progs[0] if len(progs) > 1 else None,
            )
        except Exception:
            bad += 1
    if bad:
        print("  (skipped %d unreadable shader entries)" % bad)


def pipelines(path):
    bad = 0
    for n1, n2, raw in cache_entries(path):
        try:
            r = R(raw)
            assert r.u8() == 1
            mask = r.u8()
            h = [None, None, None]
            for b, slot in ((1, 0), (2, 1), (4, 2)):
                if mask & b:
                    h[slot] = (r.u64(), r.u64())
            yield dict(vs=h[0], gs=h[1], ps=h[2], regs=read_regs(r))
        except Exception:
            bad += 1
    if bad:
        print("  (skipped %d unreadable pipeline entries)" % bad)
