# vsfs-inspector (`statimg`)

A read-only consistency checker for VSFS, a small teaching file system. Given a
64 KB disk image, `statimg` validates the superblock, walks the directory tree
from the root inode, expands direct and single-indirect block pointers, and
cross-checks every inode and data block against the bitmaps. It reports the
kinds of damage a crash can leave behind (leaked blocks, unmarked blocks,
duplicate block owners, dangling directory entries, orphan inodes, wrong link
counts, directory cycles) without ever writing to the image. Think `fsck -n`
for a 64-block disk.

Built for Project 4 of CSC 139 (Operating Systems) at Sacramento State, Fall 2026.

Case study: https://dena3.github.io/projects/vsfs-inspector.html

## What I built vs. what was provided

| File | Author |
|---|---|
| `statimg.c`: `validate_superblock`, `walk_dir`, `print_inode_blocks`, `check_block_ptr`, `check_all_inodes_and_blocks` | Me |
| `statimg.c`: `fs_ctx_t`, `read_block`, `get_bit`, `type_name`, `main` | Course scaffold |
| `vsfs.h`, `Makefile` | Course scaffold (unmodified) |
| `test_imgs/*.img` | Course scaffold (8 images) |
| `tests/make_edge_images.py`, `tests/run_edge_cases.sh` | Me (extra edge cases) |

The instructor gave written permission to publish course projects and scaffolds.

## Build and run

Requires `gcc` and `make` (Linux or macOS). `valgrind` is optional and Linux-only on most machines.

```sh
make
./statimg test_imgs/clean.img
make test             # all course test images
make test-valgrind    # memory check on clean.img
./tests/run_edge_cases.sh   # extra edge cases (needs python3)
```

Exit status: `0` clean, `1` corruption found, `2` usage or I/O error.

## Sample output

Clean image:

```
$ ./statimg test_imgs/clean.img
SUPERBLOCK blocks=64 inodes=64 data_start=7 data_blocks=57
ENTRY path=/a.txt inode=1 type=FILE size=120 links=2 blocks=[8]
ENTRY path=/docs inode=2 type=DIR size=128 links=2 blocks=[9]
ENTRY path=/docs/a_link.txt inode=1 type=FILE size=120 links=2 blocks=[8]
ENTRY path=/docs/big.bin inode=3 type=FILE size=10240 links=1 blocks=[10,11,12,13,14,15,16,17,18,19,20] indirect=18
STATUS clean
```

A directory entry that loops back to the root:

```
$ ./statimg test_imgs/cycle.img
...
ENTRY path=/docs/loop inode=0 type=DIR size=128 links=4 blocks=[7]
ERROR dir_cycle path=/docs/loop inode=0
STATUS corrupt errors=1
```

## How it works

Three passes, because orphans and leaks can only be detected after the whole tree has been seen:

1. **Load and validate** (scaffold): read the superblock, both bitmaps, and all 64 inodes into memory.
2. **Directory walk** (`walk_dir`): recursive descent from inode 0. Counts every valid entry,
   including `.` and `..`, toward the target inode's reference count. Reports dangling entries and
   uses a visited set to turn a cycle into `ERROR dir_cycle` instead of infinite recursion.
3. **Cross-check** (`check_all_inodes_and_blocks`): once per allocated inode, check bitmap agreement,
   validate every block pointer (range, data bitmap, single owner), compare `link_count` with the
   counted references, then scan the data bitmap for leaked blocks.

Block ownership is checked once per inode in pass 3, not per path in pass 2. A hard-linked file is
reached through two paths, so checking during the walk would report it as a duplicate of itself.

## Test results

| Image | Result |
|---|---|
| `clean` | `STATUS clean`, exit 0 |
| `leak_block` | `leaked_block` 25 |
| `unmarked_block` | `unmarked_block` inode 3, block 20 |
| `dup_block` | `duplicate_block` 10, inodes 1 and 3 |
| `dir_links` | `dangling_dirent` + `link_count_mismatch` |
| `orphan` | `inode_bitmap_mismatch` + `orphan_inode` |
| `cycle` | `dir_cycle` |
| `bad_magic` | `bad_superblock` |
| edge: `bad_indirect` | `invalid_block_ptr` 200; indirect block is not read |
| edge: `meta_ptr` | `invalid_block_ptr` 3 (points into the inode table) |
| edge: `long_name` | 28-byte name with no NUL prints correctly, clean |
| edge: truncated image | stderr message, exit 2 |

Valgrind (`--leak-check=full`) reports 0 errors on all 12 images.

## Limitations

- Directory contents are read from direct blocks only; a directory that used its indirect block would be partly skipped.
- The geometry is fixed by `vsfs.h`, so other disk sizes are rejected as a bad superblock.
- It reports problems but does not repair them, by design.
