#include "arch_ext4.hpp"
#include "../drivers/ahci.hpp"

#include <string.h>

namespace arch_ext4 {
namespace {

constexpr uint32_t MAX_BLOCK = 4096;
constexpr uint16_t EXT4_MAGIC = 0xEF53;
constexpr uint16_t EXT_HDR_MAGIC = 0xF30A;
constexpr uint32_t INCOMPAT_64BIT = 0x80;
constexpr uint32_t INODE_EXTENTS_FL = 0x80000;
constexpr uint16_t S_IFMT = 0xF000;
constexpr uint16_t S_IFREG = 0x8000;
constexpr uint16_t S_IFDIR = 0x4000;
constexpr uint16_t S_IFLNK = 0xA000;
constexpr uint8_t FT_SYMLINK = 7;

bool g_ready = false;
bool g_64bit = false;
uint32_t g_block_size = 0;
uint32_t g_blocks_per_group = 0;
uint32_t g_inodes_per_group = 0;
uint32_t g_inode_size = 256;
uint32_t g_first_data_block = 0;
uint32_t g_desc_size = 32;
uint32_t g_group_count = 0;
uint64_t g_gdt_block = 0;

/* Scratch buffers. Each user owns one so nested calls do not clobber data. */
uint8_t g_sector_buf[512];
uint8_t g_desc_block[MAX_BLOCK];   /* group descriptor block */
uint8_t g_dir_block[MAX_BLOCK];    /* directory listing */
uint8_t g_extent_block[MAX_BLOCK]; /* extent index blocks */
/* Block number currently held in g_extent_block (~0 = none). Index blocks of a
 * deep extent tree are otherwise re-read from disk for every block mapped. */
uint64_t g_extent_block_no = ~0ULL;
uint8_t g_data_block[MAX_BLOCK];   /* file data copy */

inline uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* AHCI port holding the rootfs image; found by probing in mount(). */
uint8_t g_port = 1;

/* DMA target for disk reads. The AHCI driver programs the caller's address as a physical
 * address, and a heap buffer that spans pages is not physically contiguous, so reads never
 * DMA straight into the caller's buffer. This static buffer lives in the kernel image, which
 * is identity-mapped and contiguous, and the data is copied out afterwards. */
alignas(4096) uint8_t g_dma_bounce[65536];

/* Reads a 512-byte-aligned byte range from the rootfs disk (AHCI). */
bool read_aligned(uint64_t off, void* buf, size_t n) {
    if ((off % 512) != 0 || (n % 512) != 0) return false;
    uint8_t* p = static_cast<uint8_t*>(buf);
    uint64_t lba = off / 512;
    while (n) {
        size_t chunk = n > sizeof(g_dma_bounce) ? sizeof(g_dma_bounce) : n;
        if (!ahci::read(g_port, lba, (uint16_t)(chunk / 512), g_dma_bounce)) return false;
        memcpy(p, g_dma_bounce, chunk);
        p += chunk;
        lba += chunk / 512;
        n -= chunk;
    }
    return true;
}

bool read_block(uint64_t blk, uint8_t* buf) {
    return read_aligned(blk * (uint64_t)g_block_size, buf, g_block_size);
}

struct Inode {
    uint16_t mode;
    uint32_t uid;
    uint32_t gid;
    uint64_t size;
    uint32_t flags;
    uint8_t i_block[60];
};

bool read_inode(uint32_t ino, Inode* out) {
    if (!mount()) return false;
    if (ino == 0 || ino > g_inodes_per_group * g_group_count) return false;

    uint32_t group = (ino - 1) / g_inodes_per_group;
    uint32_t index = (ino - 1) % g_inodes_per_group;

    /* Group descriptor: bg_inode_table lo at +8, hi at +0x28 (64bit). */
    uint64_t desc_off = g_gdt_block * g_block_size + (uint64_t)group * g_desc_size;
    uint64_t desc_blk = desc_off / g_block_size;
    uint32_t desc_in_blk = (uint32_t)(desc_off % g_block_size);
    if (!read_block(desc_blk, g_desc_block)) return false;
    const uint8_t* d = g_desc_block + desc_in_blk;
    uint64_t itable = le32(d + 8);
    if (g_64bit && g_desc_size >= 64) itable |= (uint64_t)le32(d + 0x28) << 32;

    uint64_t off = itable * g_block_size + (uint64_t)index * g_inode_size;
    uint64_t sector = off & ~(uint64_t)511;
    uint8_t tmp[512];
    if (!read_aligned(sector, tmp, 512)) return false;
    const uint8_t* raw = tmp + (off - sector);

    out->mode = le16(raw + 0);
    out->uid = le16(raw + 2);
    out->gid = le16(raw + 24);
    out->size = le32(raw + 4);
    out->flags = le32(raw + 32);
    if (g_inode_size >= 128) {
        out->uid |= (uint32_t)le16(raw + 120) << 16;
        out->gid |= (uint32_t)le16(raw + 122) << 16;
        out->size |= (uint64_t)le32(raw + 108) << 32;
    }
    memcpy(out->i_block, raw + 40, 60);
    return true;
}

/* Maps a logical block of an extent-mapped inode to a physical block.
 * Returns false for a hole or on error; *is_hole tells the two apart. */
bool map_logical(const Inode& in, uint32_t lblk, uint64_t* pblk, bool* is_hole) {
    *is_hole = false;
    if (!(in.flags & INODE_EXTENTS_FL)) return false;  /* indirect blocks: unsupported */

    const uint8_t* node = in.i_block;
    for (int level = 0; level < 6; ++level) {
        if (le16(node) != EXT_HDR_MAGIC) return false;
        uint16_t entries = le16(node + 2);
        uint16_t depth = le16(node + 6);
        if (entries > 340) return false;

        if (depth == 0) {
            for (uint16_t i = 0; i < entries; ++i) {
                const uint8_t* e = node + 12 + 12 * i;
                uint32_t ee_block = le32(e);
                uint16_t ee_len = le16(e + 4);
                if (ee_len > 32768) ee_len -= 32768;  /* uninitialized extent */
                uint64_t start = le32(e + 8) | ((uint64_t)le16(e + 6) << 32);
                if (lblk >= ee_block && lblk < ee_block + ee_len) {
                    *pblk = start + (lblk - ee_block);
                    return true;
                }
            }
            *is_hole = true;
            return false;
        }

        /* Index node: pick the last child whose first block is <= lblk. */
        uint16_t pick = 0;
        for (uint16_t i = 0; i < entries; ++i) {
            const uint8_t* idx = node + 12 + 12 * i;
            if (le32(idx) <= lblk) pick = i;
            else break;
        }
        const uint8_t* idx = node + 12 + 12 * pick;
        uint64_t child = le32(idx + 4) | ((uint64_t)le16(idx + 8) << 32);
        if (child != g_extent_block_no) {
            if (!read_block(child, g_extent_block)) { g_extent_block_no = ~0ULL; return false; }
            g_extent_block_no = child;
        }
        node = g_extent_block;
    }
    return false;
}

bool read_bytes_of_inode(const Inode& in, uint8_t* dest, uint64_t size) {
    /* Consecutive physical blocks are read with one request (up to 64 KiB per AHCI
     * command) instead of one 4 KiB request per block: far fewer disk commands. */
    uint64_t done = 0;
    uint32_t lblk = 0;
    const uint64_t bs = g_block_size;
    while (done < size) {
        uint64_t pblk = 0;
        bool hole = false;
        uint64_t take = size - done;
        if (take > bs) take = bs;
        if (!map_logical(in, lblk, &pblk, &hole)) {
            if (!hole) return false;
            memset(dest + done, 0, (size_t)take);
            done += take;
            ++lblk;
            continue;
        }
        /* Find the run of blocks that are physically contiguous. */
        uint64_t total_blocks = (size - done + bs - 1) / bs;
        uint64_t run = 1;
        while (run < total_blocks) {
            uint64_t np = 0;
            bool nh = false;
            if (!map_logical(in, (uint32_t)(lblk + run), &np, &nh) || nh || np != pblk + run) break;
            ++run;
        }
        /* Full blocks go straight into dest; a trailing partial block uses the bounce buffer. */
        uint64_t full = (size - done) / bs;
        if (full >= run && run > 0) {
            if (!read_aligned(pblk * bs, dest + done, (size_t)(run * bs))) return false;
            done += run * bs;
            lblk += (uint32_t)run;
            continue;
        }
        if (!read_block(pblk, g_data_block)) return false;
        memcpy(dest + done, g_data_block, (size_t)take);
        done += take;
        ++lblk;
    }
    return true;
}

NodeKind kind_of_mode(uint16_t mode) {
    switch (mode & S_IFMT) {
        case S_IFREG: return KIND_FILE;
        case S_IFDIR: return KIND_DIR;
        case S_IFLNK: return KIND_SYMLINK;
        default:      return KIND_OTHER;
    }
}

bool fill_node(uint32_t ino, const Inode& in, Node* out) {
    out->ino = ino;
    out->kind = kind_of_mode(in.mode);
    out->size = in.size;
    out->mode = in.mode & 07777u;
    out->uid = in.uid;
    out->gid = in.gid;
    return true;
}

struct LookupCtx {
    const char* want;
    uint32_t ino;
    uint8_t file_type;
    bool found;
};

bool lookup_cb(void* vctx, const char* name, uint32_t ino, uint8_t file_type) {
    LookupCtx* c = static_cast<LookupCtx*>(vctx);
    if (strcmp(name, c->want) == 0) {
        c->ino = ino;
        c->file_type = file_type;
        c->found = true;
        return false;
    }
    return true;
}

bool lookup_child(uint32_t dir_ino, const char* name, uint32_t* out_ino) {
    LookupCtx ctx{name, 0, 0, false};
    if (!list_dir(dir_ino, lookup_cb, &ctx) || !ctx.found) return false;
    *out_ino = ctx.ino;
    return true;
}

/* Walks rest (relative, may contain '/') starting at directory cur. */
bool walk(uint32_t cur, const char* rest, int depth, Node* out, bool follow_last) {
    if (depth > 8) return false;
    while (*rest == '/') ++rest;
    if (*rest == 0) return node_of(cur, out);

    char name[256];
    size_t n = 0;
    while (rest[n] && rest[n] != '/') {
        if (n + 1 >= sizeof(name)) return false;
        name[n] = rest[n];
        ++n;
    }
    name[n] = 0;
    const char* next = rest + n;
    while (*next == '/') ++next;
    bool last = (*next == 0);

    uint32_t child = 0;
    if (!lookup_child(cur, name, &child)) return false;

    Inode ci;
    if (!read_inode(child, &ci)) return false;
    NodeKind kind = kind_of_mode(ci.mode);

    if (kind == KIND_SYMLINK && (!last || follow_last)) {
        char target[512];
        if (!read_link(child, target, sizeof(target))) return false;
        uint32_t base = (target[0] == '/') ? 2u : cur;
        const char* tpath = (target[0] == '/') ? target + 1 : target;
        Node tn;
        if (!walk(base, tpath, depth + 1, &tn, true)) return false;
        return walk(tn.ino, next, depth + 1, out, follow_last);
    }

    if (last) return fill_node(child, ci, out);
    if (kind != KIND_DIR) return false;
    return walk(child, next, depth, out, follow_last);
}

}  // namespace

bool mount() {
    if (g_ready) return true;

    if (!ahci::available()) return false;
    uint8_t sb[1024];
    bool found = false;
    for (uint8_t port = 0; port < 6 && !found; ++port) {
        g_port = port;
        if (read_aligned(1024, sb, sizeof(sb)) && le16(sb + 56) == EXT4_MAGIC)
            found = true;
    }
    if (!found) return false;

    uint32_t log_bs = le32(sb + 24);
    if (log_bs > 2) return false;
    g_block_size = 1024u << log_bs;
    if (g_block_size > MAX_BLOCK) return false;

    g_first_data_block = le32(sb + 20);
    g_blocks_per_group = le32(sb + 32);
    g_inodes_per_group = le32(sb + 40);
    uint32_t rev = le32(sb + 76);
    g_inode_size = (rev >= 1) ? le16(sb + 88) : 128;
    if (g_inode_size < 128 || g_inode_size > 512) return false;

    uint32_t incompat = le32(sb + 96);
    g_64bit = (incompat & INCOMPAT_64BIT) != 0;
    g_desc_size = g_64bit ? le16(sb + 254) : 32;
    if (g_desc_size < 32 || g_desc_size > 64) return false;

    uint64_t blocks = le32(sb + 4);
    if (g_64bit) blocks |= (uint64_t)le32(sb + 0x150) << 32;
    if (g_blocks_per_group == 0 || g_inodes_per_group == 0) return false;
    g_group_count = (uint32_t)((blocks - g_first_data_block + g_blocks_per_group - 1) / g_blocks_per_group);

    g_gdt_block = (uint64_t)g_first_data_block + 1;
    g_ready = true;
    return true;
}

bool node_of(uint32_t ino, Node* out) {
    Inode in;
    if (!read_inode(ino, &in)) return false;
    return fill_node(ino, in, out);
}

bool stat_path(const char* abs_path, bool follow_last, Node* out) {
    if (!mount() || !abs_path || abs_path[0] != '/') return false;
    return walk(2, abs_path + 1, 0, out, follow_last);
}

bool read_data(uint32_t ino, uint8_t* dest, uint64_t size) {
    if (!mount()) return false;
    Inode in;
    if (!read_inode(ino, &in)) return false;
    if (size == 0) return true;
    return read_bytes_of_inode(in, dest, size);
}

bool read_link(uint32_t ino, char* out, size_t max) {
    if (!mount() || max == 0) return false;
    Inode in;
    if (!read_inode(ino, &in)) return false;
    if (in.size >= max) return false;

    if (!(in.flags & INODE_EXTENTS_FL) && in.size < 60) {
        /* Fast symlink: the target lives inside i_block. */
        memcpy(out, in.i_block, (size_t)in.size);
    } else {
        if (!read_bytes_of_inode(in, reinterpret_cast<uint8_t*>(out), in.size)) return false;
    }
    out[in.size] = 0;
    return true;
}

bool list_dir(uint32_t dir_ino, ListCallback cb, void* ctx) {
    if (!mount() || !cb) return false;
    Inode in;
    if (!read_inode(dir_ino, &in)) return false;
    if (kind_of_mode(in.mode) != KIND_DIR) return false;

    uint64_t nblocks = (in.size + g_block_size - 1) / g_block_size;
    for (uint64_t lblk = 0; lblk < nblocks; ++lblk) {
        uint64_t pblk = 0;
        bool hole = false;
        if (!map_logical(in, (uint32_t)lblk, &pblk, &hole)) {
            if (hole) continue;
            return false;
        }
        if (!read_block(pblk, g_dir_block)) return false;

        uint32_t off = 0;
        while (off + 8 <= g_block_size) {
            uint8_t* de = g_dir_block + off;
            uint32_t ino = le32(de);
            uint16_t rec_len = le16(de + 4);
            uint8_t name_len = de[6];
            uint8_t file_type = de[7];
            if (rec_len < 8 || off + rec_len > g_block_size) break;
            if (ino != 0 && name_len != 0 && 8 + (uint32_t)name_len <= rec_len) {
                char name[256];
                memcpy(name, de + 8, name_len);
                name[name_len] = 0;
                if (!(name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0)))) {
                    if (!cb(ctx, name, ino, file_type)) return true;
                }
            }
            off += rec_len;
        }
    }
    return true;
}

}  // namespace arch_ext4
