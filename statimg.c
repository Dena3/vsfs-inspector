#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vsfs.h"

/*
 * Central state for one read-only inspection pass.
 * All bitmaps and inodes are loaded in main() before walk_dir() and
 * check_all_inodes_and_blocks() run.
 */
typedef struct {
    FILE *fp;
    vsfs_superblock_t sb;
    uint8_t inode_bm[VSFS_BLOCK_SIZE];
    uint8_t data_bm[VSFS_BLOCK_SIZE];
    vsfs_inode_t inodes[VSFS_NUM_INODES];
    uint32_t actual_refs[VSFS_NUM_INODES];   /* Actual dir-entry refs per inode */
    uint8_t visited_dir[VSFS_NUM_INODES];    /* Cycle guard for walk_dir() */
    uint32_t block_refs[VSFS_TOTAL_BLOCKS];  /* Number of owners per data block */
    int32_t block_owner[VSFS_TOTAL_BLOCKS];  /* First inode claiming each block */
    uint32_t errors;
} fs_ctx_t;

/* Return bit 'idx' (0 or 1) from a 1024-byte bitmap block. */
int get_bit(const uint8_t *bm, uint32_t idx) {
    return (bm[idx / 8U] >> (idx % 8U)) & 1U;
}

/* Read block 'blk' (1024 bytes) into 'buf'. Returns 0 on success, -1 on error. */
static int read_block(FILE *fp, uint32_t blk, void *buf) {
    if (fseek(fp, (long)blk * (long)VSFS_BLOCK_SIZE, SEEK_SET) != 0) {
        return -1;
    }
    if (fread(buf, VSFS_BLOCK_SIZE, 1, fp) != 1) {
        return -1;
    }
    return 0;
}

/* Human-readable inode type name for ENTRY and ERROR lines. */
const char *type_name(uint32_t type) {
    switch (type) {
    case VSFS_FILE: return "FILE";
    case VSFS_DIR:  return "DIR";
    default:        return "FREE";
    }
}

/*
 * Stage 1: Validate the superblock against the fixed geometry in vsfs.h.
 * Returns 0 if valid, -1 if invalid.
 */
static int validate_superblock(const vsfs_superblock_t *sb) {
    if (sb->magic != VSFS_MAGIC ||
        sb->total_blocks != VSFS_TOTAL_BLOCKS ||
        sb->num_inodes != VSFS_NUM_INODES ||
        sb->inode_bitmap_block != VSFS_INODE_BITMAP_BLK ||
        sb->data_bitmap_block != VSFS_DATA_BITMAP_BLK ||
        sb->inode_table_start != VSFS_INODE_TABLE_START ||
        sb->inode_table_blocks != VSFS_INODE_TABLE_BLKS ||
        sb->data_start != VSFS_DATA_START ||
        sb->data_blocks != VSFS_DATA_BLOCKS) {
        return -1;
    }
    return 0;
}

/* True if 'blk' lies in the data region [data_start, total_blocks - 1]. */
static int in_data_region(const fs_ctx_t *ctx, uint32_t blk) {
    return blk >= ctx->sb.data_start && blk < ctx->sb.total_blocks;
}

/*
 * Stage 3/4: Validate a single data-block pointer 'blk' owned by 'inum':
 * range check, data-bitmap check, and duplicate-ownership check.
 */
void check_block_ptr(fs_ctx_t *ctx, uint32_t inum, uint32_t blk) {
    if (!in_data_region(ctx, blk)) {
        printf("ERROR invalid_block_ptr inode=%u block=%u\n", inum, blk);
        ctx->errors++;
        return;
    }
    if (!get_bit(ctx->data_bm, blk)) {
        printf("ERROR unmarked_block inode=%u block=%u\n", inum, blk);
        ctx->errors++;
    }
    if (ctx->block_refs[blk] > 0) {
        printf("ERROR duplicate_block block=%u first_inode=%d second_inode=%u\n",
               blk, ctx->block_owner[blk], inum);
        ctx->errors++;
    } else {
        ctx->block_owner[blk] = (int32_t)inum;
    }
    ctx->block_refs[blk]++;
}

/*
 * Stage 2/3: Print "blocks=[...]" for inode 'inum': nonzero direct pointers,
 * then the indirect block itself, then nonzero pointers stored inside it.
 * Appends " indirect=<blk>" when the inode has an indirect block.
 */
void print_inode_blocks(fs_ctx_t *ctx, uint32_t inum) {
    const vsfs_inode_t *ino = &ctx->inodes[inum];
    int first = 1;

    printf("blocks=[");
    for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
        if (ino->direct[d] != 0) {
            printf("%s%u", first ? "" : ",", ino->direct[d]);
            first = 0;
        }
    }
    if (ino->indirect != 0) {
        printf("%s%u", first ? "" : ",", ino->indirect);
        first = 0;
        if (in_data_region(ctx, ino->indirect)) {
            uint32_t ptrs[VSFS_INDIRECT_PTRS];
            if (read_block(ctx->fp, ino->indirect, ptrs) == 0) {
                for (uint32_t p = 0; p < VSFS_INDIRECT_PTRS; p++) {
                    if (ptrs[p] != 0) {
                        printf(",%u", ptrs[p]);
                    }
                }
            }
        }
    }
    printf("]");
    if (ino->indirect != 0) {
        printf(" indirect=%u", ino->indirect);
    }
}

/*
 * Stage 2: Recursively walk directory 'dir_inum' at 'dir_path', printing
 * ENTRY lines, counting references, and catching dangling entries and cycles.
 */
static void walk_dir(fs_ctx_t *ctx, uint32_t dir_inum, const char *dir_path) {
    const vsfs_inode_t *dir = &ctx->inodes[dir_inum];
    ctx->visited_dir[dir_inum] = 1;

    for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
        uint32_t blk = dir->direct[d];
        if (blk == 0 || !in_data_region(ctx, blk)) {
            continue; /* bad pointers are reported in the cross-check pass */
        }

        vsfs_dirent_t ents[VSFS_DIRENTS_PER_BLK];
        if (read_block(ctx->fp, blk, ents) != 0) {
            fprintf(stderr, "statimg: failed to read directory block %u\n", blk);
            continue;
        }

        for (uint32_t e = 0; e < VSFS_DIRENTS_PER_BLK; e++) {
            uint32_t target = ents[e].inode;
            if (target == VSFS_INVALID_INODE) {
                continue;
            }

            char name[VSFS_NAME_MAX + 1];
            memcpy(name, ents[e].name, VSFS_NAME_MAX);
            name[VSFS_NAME_MAX] = '\0';

            char full_path[512];
            if (strcmp(dir_path, "/") == 0) {
                snprintf(full_path, sizeof(full_path), "/%s", name);
            } else {
                snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, name);
            }

            if (target >= ctx->sb.num_inodes ||
                ctx->inodes[target].type == VSFS_FREE) {
                printf("ERROR dangling_dirent path=%s inode=%u\n", full_path, target);
                ctx->errors++;
                continue;
            }

            ctx->actual_refs[target]++;

            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
                continue;
            }

            const vsfs_inode_t *ino = &ctx->inodes[target];
            printf("ENTRY path=%s inode=%u type=%s size=%u links=%u ",
                   full_path, target, type_name(ino->type),
                   ino->size, ino->link_count);
            print_inode_blocks(ctx, target);
            printf("\n");

            if (ino->type == VSFS_DIR) {
                if (ctx->visited_dir[target]) {
                    printf("ERROR dir_cycle path=%s inode=%u\n", full_path, target);
                    ctx->errors++;
                } else {
                    walk_dir(ctx, target, full_path);
                }
            }
        }
    }
}

/*
 * Stage 4: Inode/bitmap agreement, block-pointer validation, orphan and
 * link-count checks, then a scan of the data bitmap for leaked blocks.
 */
static void check_all_inodes_and_blocks(fs_ctx_t *ctx) {
    for (uint32_t i = 0; i < ctx->sb.num_inodes; i++) {
        const vsfs_inode_t *ino = &ctx->inodes[i];
        int bm = get_bit(ctx->inode_bm, i);
        int used = (ino->type != VSFS_FREE);

        if (bm != used) {
            printf("ERROR inode_bitmap_mismatch inode=%u bitmap=%d type=%s\n",
                   i, bm, type_name(ino->type));
            ctx->errors++;
        }

        if (!used) {
            continue;
        }

        for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
            if (ino->direct[d] != 0) {
                check_block_ptr(ctx, i, ino->direct[d]);
            }
        }

        if (ino->indirect != 0) {
            check_block_ptr(ctx, i, ino->indirect);
            if (in_data_region(ctx, ino->indirect)) {
                uint32_t ptrs[VSFS_INDIRECT_PTRS];
                if (read_block(ctx->fp, ino->indirect, ptrs) == 0) {
                    for (uint32_t p = 0; p < VSFS_INDIRECT_PTRS; p++) {
                        if (ptrs[p] != 0) {
                            check_block_ptr(ctx, i, ptrs[p]);
                        }
                    }
                } else {
                    fprintf(stderr, "statimg: failed to read indirect block %u\n",
                            ino->indirect);
                }
            }
        }

        if (ctx->actual_refs[i] == 0) {
            printf("ERROR orphan_inode inode=%u\n", i);
            ctx->errors++;
        } else if (ino->link_count != ctx->actual_refs[i]) {
            printf("ERROR link_count_mismatch inode=%u expected=%u actual=%u\n",
                   i, ino->link_count, ctx->actual_refs[i]);
            ctx->errors++;
        }
    }

    for (uint32_t b = ctx->sb.data_start; b < ctx->sb.total_blocks; b++) {
        if (get_bit(ctx->data_bm, b) && ctx->block_refs[b] == 0) {
            printf("ERROR leaked_block block=%u\n", b);
            ctx->errors++;
        }
    }
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <disk.img>\n", argv[0]);
        return 2;
    }

    fs_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    for (uint32_t b = 0; b < VSFS_TOTAL_BLOCKS; b++) {
        ctx.block_owner[b] = -1;
    }

    ctx.fp = fopen(argv[1], "rb");
    if (!ctx.fp) {
        fprintf(stderr, "statimg: cannot open '%s': %s\n",
                argv[1], strerror(errno));
        return 2;
    }

    if (read_block(ctx.fp, 0, &ctx.sb) != 0) {
        fprintf(stderr, "statimg: failed to read superblock from '%s'\n", argv[1]);
        fclose(ctx.fp);
        return 2;
    }

    int sb_rc = validate_superblock(&ctx.sb);
    if (sb_rc == -2) {
        fclose(ctx.fp);
        return 1;
    }
    if (sb_rc != 0) {
        printf("ERROR bad_superblock magic=0x%08x\n", ctx.sb.magic);
        printf("STATUS corrupt errors=1\n");
        fclose(ctx.fp);
        return 1;
    }

    if (read_block(ctx.fp, ctx.sb.inode_bitmap_block, ctx.inode_bm) != 0 ||
        read_block(ctx.fp, ctx.sb.data_bitmap_block, ctx.data_bm) != 0) {
        fprintf(stderr, "statimg: failed to read bitmaps\n");
        fclose(ctx.fp);
        return 2;
    }

    for (uint32_t b = 0; b < ctx.sb.inode_table_blocks; b++) {
        if (read_block(ctx.fp, ctx.sb.inode_table_start + b,
                       &ctx.inodes[b * VSFS_INODES_PER_BLK]) != 0) {
            fprintf(stderr, "statimg: failed to read inode table\n");
            fclose(ctx.fp);
            return 2;
        }
    }

    printf("SUPERBLOCK blocks=%u inodes=%u data_start=%u data_blocks=%u\n",
           ctx.sb.total_blocks, ctx.sb.num_inodes,
           ctx.sb.data_start, ctx.sb.data_blocks);

    walk_dir(&ctx, VSFS_ROOT_INODE, "/");
    check_all_inodes_and_blocks(&ctx);

    if (ctx.errors == 0) {
        printf("STATUS clean\n");
    } else {
        printf("STATUS corrupt errors=%u\n", ctx.errors);
    }

    fclose(ctx.fp);
    return ctx.errors == 0 ? 0 : 1;
}
