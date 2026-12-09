"""Build extra VSFS images for edge cases the course test set does not cover.

Each image starts from the same layout as clean.img (root, /a.txt hard-linked
as /docs/a_link.txt, /docs/big.bin with an indirect block) and injects one
defect. Usage: python3 tests/make_edge_images.py <out_dir>
"""
import os
import struct
import sys

BS = 1024


def build(variant):
    img = bytearray(64 * BS)
    struct.pack_into("<9I", img, 0, 0x56534653, 64, 64, 1, 2, 3, 4, 7, 57)
    inodes = {}

    def inode(n, t, size, links, direct=(), ind=0):
        inodes[n] = (t, size, links, list(direct) + [0] * (8 - len(direct)), ind)

    inode(0, 2, 128, 3, [7])
    inode(1, 1, 120, 2, [8])
    inode(2, 2, 128, 2, [9])
    inode(3, 1, 10240, 1, list(range(10, 18)), 18)
    dirs = {7: [(b".", 0), (b"..", 0), (b"a.txt", 1), (b"docs", 2)],
            9: [(b".", 2), (b"..", 0), (b"a_link.txt", 1), (b"big.bin", 3)]}
    used = {7, 8, 9, *range(10, 21)}
    ind_ptrs = [19, 20]

    if variant == "long_name":
        # A 28-byte name fills name[28] with no trailing NUL byte.
        dirs[9][3] = (b"b" * 28, 3)
    elif variant == "bad_indirect":
        # Indirect pointer past the end of the 64-block disk.
        inode(3, 1, 10240, 1, list(range(10, 18)), 200)
        used -= {18, 19, 20}
    elif variant == "meta_ptr":
        # A file pointing into the inode table (block 3).
        inode(1, 1, 120, 2, [8, 3])

    for b, ents in dirs.items():
        for i in range(32):
            struct.pack_into("<I28s", img, b * BS + i * 32, 0xFFFFFFFF, b"")
        for i, (name, n) in enumerate(ents):
            struct.pack_into("<I28s", img, b * BS + i * 32, n, name)
    for i, p in enumerate(ind_ptrs):
        struct.pack_into("<I", img, 18 * BS + i * 4, p)
    for n, (t, s, l, d, ind) in inodes.items():
        struct.pack_into("<3I8II4I", img, 3 * BS + n * 64, t, s, l, *d, ind, 0, 0, 0, 0)
        img[BS + n // 8] |= 1 << (n % 8)
    for b in used:
        img[2 * BS + b // 8] |= 1 << (b % 8)
    return img


if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "tests/edge_imgs"
    os.makedirs(out, exist_ok=True)
    for v in ["long_name", "bad_indirect", "meta_ptr"]:
        with open(os.path.join(out, v + ".img"), "wb") as f:
            f.write(build(v))
