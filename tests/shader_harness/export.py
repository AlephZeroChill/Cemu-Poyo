"""Export vertex and pixel shaders from a transferable *_shaders.bin cache into a corpus binary."""
import argparse
import struct
from cemucache import shaders


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("shaders_bin", help="Path to transferable *_shaders.bin file")
    ap.add_argument("output", help="Output corpus binary path")
    args = ap.parse_args()

    items = [s for s in shaders(args.shaders_bin) if s["type"] in "VP"]
    with open(args.output, "wb") as o:
        o.write(struct.pack("<I", len(items)))
        for s in items:
            o.write(struct.pack("<IQQI", 0 if s["type"] == "V" else 1, s["base"], s["aux"], s["extra"]))
            o.write(struct.pack("<1854I", *s["regs"].raw))
            fs = s["other"] or b""
            o.write(struct.pack("<I", len(fs)) + fs + struct.pack("<I", len(s["prog"])) + s["prog"])
    print("exported", len(items))


if __name__ == "__main__":
    main()
