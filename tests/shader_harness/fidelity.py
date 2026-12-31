"""Verify whether the standalone front-end harness reproduces Cemu's precompiled SPIR-V cache."""
import argparse
import glob
import os
import struct
import zlib


def matching_entries(path, have):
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
            if (n1, n2) not in have or size > 1 << 26 or dataoff + off + size > fsize:
                continue
            f.seek(dataoff + off)
            raw = f.read(size)
            if flags & 1:
                try:
                    raw = zlib.decompress(raw[4:])
                except zlib.error:
                    continue
            yield (n1, n2), raw


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("out_dir", help="Directory containing *.opt.spv produced by shader_oldfe")
    ap.add_argument("spirv_bin", help="Path to precompiled *_spirv.bin cache")
    args = ap.parse_args()

    stage_key = {"V": 0xA16374C, "P": 0x8752DE}
    mask64 = (1 << 64) - 1
    have = {}
    for path in glob.glob(os.path.join(args.out_dir, "*.opt.spv")):
        parts = os.path.basename(path).split(".")[0].split("_")
        stage = parts[0].upper()
        have[(int(parts[1], 16), (int(parts[2], 16) + stage_key[stage]) & mask64)] = (stage, path)

    same = 0
    diff = 0
    examples = []
    for k, raw in matching_entries(args.spirv_bin, have):
        stage, path = have[k]
        with open(path, "rb") as f:
            mine = f.read()
        if mine == raw:
            same += 1
        else:
            diff += 1
            examples.append((stage, hex(k[0]), len(mine), len(raw)))
    print(
        "cached SPIR-V entries that the harness also produced:",
        same + diff,
        "| byte-identical:",
        same,
        "| different:",
        diff,
        examples[:6],
    )


if __name__ == "__main__":
    main()
