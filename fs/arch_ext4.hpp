#pragma once
/*
 * Read-only ext4 backend for the Arch rootfs image on the ATA data disk
 * (ata_data_disk(), QEMU index=1). The VFS calls into this lazily: a path
 * under /usr is materialized from the image on first lookup.
 *
 * Supports: 64bit block groups, extent trees, linear and htree directories
 * (leaf blocks are linear), fast and slow symlinks. Indirect-block files are
 * not supported (mkfs.ext4 always writes extents).
 */
#include <stdint.h>
#include <stddef.h>

namespace arch_ext4 {

enum NodeKind : uint8_t {
    KIND_NONE = 0,
    KIND_FILE,
    KIND_DIR,
    KIND_SYMLINK,
    KIND_OTHER
};

struct Node {
    uint32_t ino;
    NodeKind kind;
    uint64_t size;
    uint32_t mode;   /* permission bits only (07777) */
    uint32_t uid;
    uint32_t gid;
};

/* Reads the superblock and group descriptor layout. Idempotent. */
bool mount();

/* Resolves an absolute, normalized path ("/usr/lib/x") on the image.
 * Intermediate symlinks are followed; the final component is followed only
 * when follow_last is true. */
bool stat_path(const char* abs_path, bool follow_last, Node* out);

/* Reads the inode's file data into dest (exactly size bytes). */
bool read_data(uint32_t ino, uint8_t* dest, uint64_t size);

/* Copies the symlink target (NUL-terminated, truncated to max-1). */
bool read_link(uint32_t ino, char* out, size_t max);

/* Calls cb for every entry of directory dir_ino (excluding "." and "..").
 * cb returns false to stop early. name is valid only during the callback. */
typedef bool (*ListCallback)(void* ctx, const char* name, uint32_t ino, uint8_t file_type);
bool list_dir(uint32_t dir_ino, ListCallback cb, void* ctx);

/* Fills out for an inode number. */
bool node_of(uint32_t ino, Node* out);

}  // namespace arch_ext4
