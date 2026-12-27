#include "kernel/allocator.hpp"
#include "libc/include/string.h"
#include "fs/vfs.hpp"
#include "fs/initramfs.hpp"
#include "fs/arch_ext4.hpp"

#include <stddef.h>
#include <stdint.h>

namespace
{

constexpr size_t VFS_MAX_PATH = 256;

struct vfs_entry
{
    char* name;
    uint8_t* data;
    uint32_t size;

    vfs::NodeType type;

    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    char* symlink_target;

    vfs::DeviceNodeInfo device_info;
    bool has_device_info;

    /* Lazy /usr entries backed by the rootfs ext4 image (fs/arch_ext4). */
    uint32_t arch_ino;
    bool arch_lazy;             /* file data not yet read from disk */
    bool arch_children_loaded;  /* directory listing already materialized */

    vfs_entry* next;
};

static vfs_entry* vfs_root = nullptr;

static uint32_t disk_counter = 0;
static uint32_t network_counter = 0;
static uint32_t usb_counter = 0;
static uint32_t gpu_counter = 0;
static uint32_t input_counter = 0;
static uint32_t audio_counter = 0;

static size_t string_length(const char* str)
{
    if (!str)
        return 0;

    size_t len = 0;

    while (str[len] != '\0')
        ++len;

    return len;
}

static bool string_equal(const char* a, const char* b)
{
    if (!a || !b)
        return false;

    return strcmp(a, b) == 0;
}

static bool normalize_path(
    const char* input,
    char* output,
    size_t output_size)
{
    if (!input || !output || output_size < 2)
        return false;

    size_t out = 0;
    bool previous_slash = false;

    if (input[0] != '/')
    {
        output[out++] = '/';
        previous_slash = true;
    }

    for (size_t i = 0; input[i] != '\0'; ++i)
    {
        char c = input[i];

        if (c == '/')
        {
            if (previous_slash)
                continue;

            if (out + 1 >= output_size)
                return false;

            output[out++] = '/';
            previous_slash = true;
            continue;
        }

        if (out + 1 >= output_size)
            return false;

        output[out++] = c;
        previous_slash = false;
    }

    if (out == 0)
        output[out++] = '/';

    while (out > 1 && output[out - 1] == '/')
        --out;

    output[out] = '\0';

    return true;
}

static vfs_entry* allocate_entry(
    const char* path,
    vfs::NodeType type);

static vfs_entry* scan_entry(const char* normalized)
{
    vfs_entry* current = vfs_root;

    while (current)
    {
        if (current->name &&
            string_equal(current->name, normalized))
        {
            return current;
        }

        current = current->next;
    }

    return nullptr;
}

/* True for /usr and everything below it: served lazily from the rootfs image. */
static bool arch_domain(const char* p)
{
    if (string_equal(p, "/usr") || string_equal(p, "/lib") || string_equal(p, "/lib64"))
        return true;
    if (p[0] == '/' && p[1] == 'u' && p[2] == 's' && p[3] == 'r' && p[4] == '/')
        return true;
    if (p[0] == '/' && p[1] == 'l' && p[2] == 'i' && p[3] == 'b' && p[4] == '/')
        return true;
    if (p[0] == '/' && p[1] == 'l' && p[2] == 'i' && p[3] == 'b' && p[4] == '6' && p[5] == '4' && p[6] == '/')
        return true;
    /* pacman configuration and its local database: /etc/pacman.conf, /etc/pacman.d/...,
     * /var/lib/pacman/... are served from the rootfs image too. */
    auto starts = [](const char* s, const char* pre) {
        while (*pre) { if (*s != *pre) return false; ++s; ++pre; }
        return true;
    };
    /* /etc is served from the rootfs image as well (passwd, nsswitch.conf, ld.so.cache, ...). */
    if (string_equal(p, "/etc") || starts(p, "/etc/")) return true;
    if (starts(p, "/etc/pacman")) return true;
    if (starts(p, "/var/lib/pacman")) return true;
    if (starts(p, "/var/cache/pacman")) return true;
    return false;
}

/* Set while materializing, so the allocation path inside it does not recurse. */
static bool g_arch_busy = false;

static void arch_parent_of(const char* path, char* out, size_t max)
{
    size_t len = string_length(path);
    size_t cut = len;
    while (cut > 1 && path[cut - 1] != '/')
        --cut;
    if (cut <= 1) {
        out[0] = '/';
        out[1] = 0;
        return;
    }
    size_t n = cut - 1;
    if (n >= max)
        n = max - 1;
    for (size_t i = 0; i < n; ++i)
        out[i] = path[i];
    out[n] = 0;
}

static vfs_entry* arch_add_node(const char* path, const arch_ext4::Node& n)
{
    vfs::NodeType t = (n.kind == arch_ext4::KIND_DIR) ? vfs::NODE_DIRECTORY : vfs::NODE_FILE;
    vfs_entry* e = allocate_entry(path, t);
    if (!e)
        return nullptr;

    e->mode = n.mode;
    e->uid = n.uid;
    e->gid = n.gid;
    e->arch_ino = n.ino;

    if (n.kind == arch_ext4::KIND_SYMLINK) {
        char target[512];
        if (arch_ext4::read_link(n.ino, target, sizeof(target))) {
            size_t len = string_length(target);
            char* copy = static_cast<char*>(allocator::alloc(len + 1));
            if (copy) {
                for (size_t i = 0; i <= len; ++i)
                    copy[i] = target[i];
                e->symlink_target = copy;
            }
        }
        e->mode = 0777u;
    } else if (n.kind == arch_ext4::KIND_FILE) {
        e->size = (uint32_t)n.size;
        e->arch_lazy = n.size > 0;
    }
    return e;
}

static void arch_ensure_children(const char* dir);

/* Makes sure the entry for path can exist: its parent directory is loaded. */
static void arch_materialize(const char* path)
{
    if (string_equal(path, "/usr")) {
        if (!scan_entry("/usr")) {
            arch_ext4::Node n;
            if (arch_ext4::stat_path("/usr", true, &n) && n.kind == arch_ext4::KIND_DIR)
                arch_add_node("/usr", n);
        }
        return;
    }
    /* Root-level links to /usr (lib, lib64) are served as directories holding the
     * target's listing: a symlink entry cannot hold children in this VFS. */
    if (string_equal(path, "/lib") || string_equal(path, "/lib64")) {
        if (!scan_entry(path)) {
            arch_ext4::Node n;
            if (arch_ext4::stat_path(path, true, &n) && n.kind == arch_ext4::KIND_DIR) {
                n.kind = arch_ext4::KIND_DIR;
                arch_add_node(path, n);
            }
        }
        return;
    }
    char parent[VFS_MAX_PATH];
    arch_parent_of(path, parent, sizeof(parent));
    arch_ensure_children(parent);
}

struct ArchChildCtx {
    const char* dir;
};

static bool arch_child_cb(void* vctx, const char* name, uint32_t ino, uint8_t)
{
    const ArchChildCtx* c = static_cast<const ArchChildCtx*>(vctx);
    char path[VFS_MAX_PATH];
    size_t dlen = string_length(c->dir);
    size_t nlen = string_length(name);
    if (dlen + 1 + nlen + 1 > sizeof(path))
        return true;
    size_t k = 0;
    for (size_t i = 0; i < dlen; ++i)
        path[k++] = c->dir[i];
    if (!(dlen == 1 && c->dir[0] == '/'))
        path[k++] = '/';
    for (size_t i = 0; i < nlen; ++i)
        path[k++] = name[i];
    path[k] = 0;

    if (scan_entry(path))
        return true;

    arch_ext4::Node n;
    if (arch_ext4::node_of(ino, &n))
        arch_add_node(path, n);
    return true;
}

static void arch_ensure_children(const char* dir)
{
    vfs_entry* e = scan_entry(dir);
    if (!e) {
        arch_materialize(dir);
        e = scan_entry(dir);
        if (!e)
            return;
    }
    if (e->arch_children_loaded)
        return;
    e->arch_children_loaded = true;

    arch_ext4::Node dn;
    if (!arch_ext4::stat_path(dir, true, &dn) || dn.kind != arch_ext4::KIND_DIR)
        return;

    ArchChildCtx ctx{dir};
    arch_ext4::list_dir(dn.ino, arch_child_cb, &ctx);
}

static vfs_entry* find_entry(const char* path)
{
    if (!path)
        return nullptr;

    char normalized[VFS_MAX_PATH];

    if (!normalize_path(
            path,
            normalized,
            sizeof(normalized)))
    {
        return nullptr;
    }

    vfs_entry* found = scan_entry(normalized);
    if (found || g_arch_busy || !arch_domain(normalized))
        return found;

    g_arch_busy = true;
    arch_materialize(normalized);
    g_arch_busy = false;
    vfs_entry* got = scan_entry(normalized);
    return got;
}

static bool parent_exists(const char* path)
{
    if (!path)
        return false;

    char normalized[VFS_MAX_PATH];

    if (!normalize_path(
            path,
            normalized,
            sizeof(normalized)))
    {
        return false;
    }

    if (string_equal(normalized, "/"))
        return true;

    size_t len = string_length(normalized);
    size_t slash = len;

    while (slash > 0)
    {
        --slash;

        if (normalized[slash] == '/')
            break;
    }

    if (slash == 0)
        return find_entry("/") != nullptr;

    char parent[VFS_MAX_PATH];

    if (slash >= sizeof(parent))
        return false;

    for (size_t i = 0; i < slash; ++i)
        parent[i] = normalized[i];

    parent[slash] = '\0';

    return find_entry(parent) != nullptr;
}

static vfs_entry* allocate_entry(
    const char* path,
    vfs::NodeType type)
{
    if (!path)
        return nullptr;

    char normalized[VFS_MAX_PATH];

    if (!normalize_path(
            path,
            normalized,
            sizeof(normalized)))
    {
        return nullptr;
    }

    if (find_entry(normalized))
        return nullptr;

    if (!string_equal(normalized, "/"))
    {
        if (!parent_exists(normalized))
            return nullptr;
    }

    size_t name_len = string_length(normalized);

    char* name =
        static_cast<char*>(allocator::alloc(name_len + 1));

    if (!name)
        return nullptr;

    for (size_t i = 0; i <= name_len; ++i)
        name[i] = normalized[i];

    vfs_entry* entry =
        static_cast<vfs_entry*>(allocator::alloc(sizeof(vfs_entry)));

    if (!entry)
    {
        allocator::free(name);
        return nullptr;
    }

    entry->name = name;
    entry->data = nullptr;
    entry->size = 0;
    entry->type = type;
    entry->mode = (type == vfs::NODE_DIRECTORY) ? 0755u : ((type == vfs::NODE_DEVICE) ? 0666u : 0644u);
    entry->uid = 0;
    entry->gid = 0;
    entry->symlink_target = nullptr;
    entry->device_info = {};
    entry->has_device_info = false;
    entry->arch_ino = 0;
    entry->arch_lazy = false;
    entry->arch_children_loaded = false;
    entry->next = nullptr;

    if (!vfs_root)
    {
        vfs_root = entry;
    }
    else
    {
        vfs_entry* current = vfs_root;

        while (current->next)
            current = current->next;

        current->next = entry;
    }

    return entry;
}

static void free_entry(vfs_entry* entry)
{
    if (!entry)
        return;

    if (entry->data)
    {
        allocator::free(entry->data);
        entry->data = nullptr;
    }

    if (entry->symlink_target)
    {
        allocator::free(entry->symlink_target);
        entry->symlink_target = nullptr;
    }

    if (entry->name)
    {
        allocator::free(entry->name);
        entry->name = nullptr;
    }

    allocator::free(entry);
}

static bool make_device_path(
    const char* directory,
    uint32_t number,
    char* output,
    size_t output_size)
{
    if (!directory || !output || output_size == 0)
        return false;

    char number_buffer[16];
    size_t number_length = 0;

    if (number == 0)
    {
        number_buffer[number_length++] = '0';
    }
    else
    {
        char reverse[16];
        size_t reverse_length = 0;

        uint32_t value = number;

        while (value > 0 &&
               reverse_length < sizeof(reverse))
        {
            reverse[reverse_length++] =
                static_cast<char>('0' + (value % 10));

            value /= 10;
        }

        while (reverse_length > 0)
        {
            number_buffer[number_length++] =
                reverse[--reverse_length];
        }
    }

    number_buffer[number_length] = '\0';

    size_t directory_length =
        string_length(directory);

    if (directory_length +
            number_length +
            2 >
        output_size)
    {
        return false;
    }

    size_t pos = 0;

    for (size_t i = 0; i < directory_length; ++i)
        output[pos++] = directory[i];

    if (pos == 0 || output[pos - 1] != '/')
        output[pos++] = '/';

    for (size_t i = 0; i < number_length; ++i)
        output[pos++] = number_buffer[i];

    output[pos] = '\0';

    return true;
}

static bool register_device(
    vfs::DeviceType type,
    const char* directory,
    uint32_t* counter,
    uint64_t base,
    uint64_t size,
    uint8_t irq,
    uint8_t bus,
    uint8_t slot,
    uint8_t function,
    uint16_t vendor,
    uint16_t device)
{
    if (!directory || !counter)
        return false;

    if (!vfs::exists("/devices"))
    {
        if (!vfs::create_directory("/devices"))
            return false;
    }

    if (!vfs::exists(directory))
    {
        if (!vfs::create_directory(directory))
            return false;
    }

    char path[VFS_MAX_PATH];

    if (!make_device_path(
            directory,
            *counter,
            path,
            sizeof(path)))
    {
        return false;
    }

    while (vfs::exists(path))
    {
        ++(*counter);

        if (!make_device_path(
                directory,
                *counter,
                path,
                sizeof(path)))
        {
            return false;
        }
    }

    vfs::DeviceNodeInfo info{};

    info.type = type;
    info.device_id = *counter;

    info.base = base;
    info.size = size;

    info.irq = irq;
    info.bus = bus;
    info.slot = slot;
    info.function = function;

    info.vendor = vendor;
    info.device = device;

    if (!vfs::create_device_node(path, info))
        return false;

    ++(*counter);

    return true;
}

} // namespace

namespace vfs
{

size_t count_files()
{
    size_t count = 0;

    vfs_entry* current = vfs_root;

    while (current)
    {
        if (current->type == NODE_FILE)
            ++count;

        current = current->next;
    }

    return count;
}

const char* name_at(size_t idx)
{
    size_t index = 0;

    vfs_entry* current = vfs_root;

    while (current)
    {
        if (current->type == NODE_FILE)
        {
            if (index == idx)
                return current->name;

            ++index;
        }

        current = current->next;
    }

    return nullptr;
}

const uint8_t* read_file_owned(const char* name, uint32_t* out_size, bool* owned)
{
    if (owned) *owned = false;
    if (out_size) *out_size = 0;
    if (!name) return nullptr;
    vfs_entry* entry = find_entry(name);
    if (!entry || entry->type != NODE_FILE) return nullptr;
    if (entry->arch_lazy && !entry->data)
    {
        uint8_t* buf = static_cast<uint8_t*>(allocator::alloc(entry->size));
        if (!buf) return nullptr;
        if (!arch_ext4::read_data(entry->arch_ino, buf, entry->size)) { allocator::free(buf); return nullptr; }
        if (out_size) *out_size = entry->size;
        if (owned) *owned = true;
        return buf;
    }
    /* Cached data is shared with every open fd and is freed by write_file/truncate_file.
     * Callers that keep the pointer get a private copy so it can never dangle. */
    uint32_t sz = 0;
    const uint8_t* src = read_file(name, &sz);
    if (out_size) *out_size = sz;
    if (!src || sz == 0) return src;
    uint8_t* copy = static_cast<uint8_t*>(allocator::alloc(sz));
    if (!copy) return nullptr;
    for (uint32_t i = 0; i < sz; ++i) copy[i] = src[i];
    if (owned) *owned = true;
    return copy;
}

const uint8_t* read_file(
    const char* name,
    uint32_t* out_size)
{
    if (out_size)
        *out_size = 0;

    if (!name)
        return nullptr;

    vfs_entry* entry = find_entry(name);

    if (!entry) { return nullptr; }

    if (entry->type != NODE_FILE) { return nullptr; }

    if (entry->arch_lazy && !entry->data)
    {
        uint8_t* buf = static_cast<uint8_t*>(allocator::alloc(entry->size));
        if (!buf) { return nullptr; }
        if (!arch_ext4::read_data(entry->arch_ino, buf, entry->size))
        {
            allocator::free(buf);
            return nullptr;
        }
        entry->data = buf;
        entry->arch_lazy = false;
    }

    if (out_size)
        *out_size = entry->size;

    return entry->data;
}

bool create_file(
    const char* name,
    const uint8_t* data,
    uint32_t size)
{
    if (!name)
        return false;

    if (size > 0 && !data)
        return false;

    if (find_entry(name))
        return false;

    vfs_entry* entry =
        allocate_entry(name, NODE_FILE);

    if (!entry)
        return false;

    if (size > 0)
    {
        entry->data =
            static_cast<uint8_t*>(allocator::alloc(size));

        if (!entry->data)
        {
            vfs_entry* current = vfs_root;
            vfs_entry* previous = nullptr;

            while (current &&
                   current != entry)
            {
                previous = current;
                current = current->next;
            }

            if (current == entry)
            {
                if (previous)
                    previous->next = entry->next;
                else
                    vfs_root = entry->next;
            }

            free_entry(entry);

            return false;
        }

        for (uint32_t i = 0; i < size; ++i)
            entry->data[i] = data[i];
    }

    entry->size = size;

    return true;
}

bool write_file(
    const char* name,
    const uint8_t* data,
    uint32_t size)
{
    if (!name)
        return false;

    if (size > 0 && !data)
        return false;

    vfs_entry* entry = find_entry(name);

    if (!entry)
        return create_file(name, data, size);

    if (entry->type != NODE_FILE)
        return false;

    uint8_t* new_data = nullptr;

    if (size > 0)
    {
        new_data =
            static_cast<uint8_t*>(allocator::alloc(size));

        if (!new_data)
            return false;

        for (uint32_t i = 0; i < size; ++i)
            new_data[i] = data[i];
    }

    if (entry->data)
        allocator::free(entry->data);

    entry->data = new_data;
    entry->size = size;

    return true;
}

bool write_file_at(const char* name, uint64_t offset, const uint8_t* data, uint32_t size, bool append, uint64_t* new_offset)
{
    if(!name || (size && !data)) return false;
    vfs_entry* entry=find_entry(name); if(!entry){ if(!create_file(name,nullptr,0)) return false; entry=find_entry(name); }
    if(!entry || entry->type!=NODE_FILE) return false;
    uint64_t base=append?entry->size:offset, end=base+size; if(end>0xffffffffULL) return false;
    uint32_t old_size=entry->size,new_size=(uint32_t)(end>old_size?end:old_size);
    uint8_t* buf=nullptr; if(new_size){ buf=static_cast<uint8_t*>(allocator::alloc(new_size)); if(!buf) return false; for(uint32_t i=0;i<new_size;i++) buf[i]=0; if(entry->data) for(uint32_t i=0;i<old_size;i++) buf[i]=entry->data[i]; for(uint32_t i=0;i<size;i++) buf[(size_t)base+i]=data[i]; }
    bool ok=write_file(name,buf,new_size); if(buf) allocator::free(buf); if(!ok) return false; if(new_offset)*new_offset=end; return true;
}

bool truncate_file(const char* name,uint32_t size){
    if(!name) return false;
    if(size==0) return write_file(name,nullptr,0);
    /* Growing or shrinking to a non-zero size: write a zero-filled buffer that keeps the old prefix. */
    uint8_t* buf=static_cast<uint8_t*>(allocator::alloc(size));
    if(!buf) return false;
    for(uint32_t i=0;i<size;i++) buf[i]=0;
    vfs_entry* e=find_entry(name);
    if(e && e->type==NODE_FILE && e->data){
        uint32_t n=e->size<size?e->size:size;
        for(uint32_t i=0;i<n;i++) buf[i]=e->data[i];
    }
    bool ok=write_file(name,buf,size);
    allocator::free(buf);
    return ok;
}

bool exists(const char* path)
{
    return find_entry(path) != nullptr;
}

bool is_directory(const char* path)
{
    vfs_entry* entry = find_entry(path);

    if (!entry)
        return false;

    return entry->type == NODE_DIRECTORY;
}

bool is_device(const char* path)
{
    vfs_entry* entry = find_entry(path);

    if (!entry)
        return false;

    return entry->type == NODE_DEVICE;
}

bool create_directory(const char* path)
{
    if (!path)
        return false;

    if (find_entry(path))
        return false;

    return allocate_entry(
        path,
        NODE_DIRECTORY) != nullptr;
}

size_t directory_entry_count(const char* directory)
{
    if (!directory || !is_directory(directory))
        return 0;
    char prefix[VFS_MAX_PATH];
    if (!normalize_path(directory, prefix, sizeof(prefix)))
        return 0;
    /* Lazy image directories (/usr, /etc/pacman*, /var/lib/pacman): load children before counting. */
    if (!g_arch_busy && arch_domain(prefix))
        arch_ensure_children(prefix);
    size_t plen = string_length(prefix);
    if (plen > 1 && prefix[plen - 1] == '/')
        prefix[--plen] = 0;
    size_t count = 0;
    for (vfs_entry* e = vfs_root; e; e = e->next) {
        if (!e->name || e->name[0] != '/') continue;
        if (string_equal(e->name, prefix)) continue;
        if (strncmp(e->name, prefix, plen) != 0) continue;
        if (prefix[0] == '/' && prefix[1] == 0) {
            if (e->name[1] == 0) continue;
        } else if (e->name[plen] != '/') continue;
        const char* rest = e->name + plen;
        if (*rest == '/') ++rest;
        if (!*rest) continue;
        bool direct = true;
        for (const char* q = rest; *q; ++q) if (*q == '/') { direct = false; break; }
        if (direct) ++count;
    }
    return count;
}

const char* directory_entry_name(const char* directory, size_t index)
{
    if (!directory || !is_directory(directory)) return nullptr;
    char prefix[VFS_MAX_PATH];
    if (!normalize_path(directory, prefix, sizeof(prefix))) return nullptr;
    /* Lazy image directories: load children before listing (same as directory_entry_count). */
    if (!g_arch_busy && arch_domain(prefix))
        arch_ensure_children(prefix);
    size_t plen = string_length(prefix);
    if (plen > 1 && prefix[plen - 1] == '/') prefix[--plen] = 0;
    size_t cur = 0;
    for (vfs_entry* e = vfs_root; e; e = e->next) {
        if (!e->name || string_equal(e->name, prefix)) continue;
        if (strncmp(e->name, prefix, plen) != 0) continue;
        if (prefix[0] == '/' && prefix[1] == 0) {
            if (e->name[1] == 0) continue;
        } else if (e->name[plen] != '/') continue;
        const char* rest = e->name + plen;
        if (*rest == '/') ++rest;
        if (!*rest) continue;
        bool direct = true;
        for (const char* q = rest; *q; ++q) if (*q == '/') { direct = false; break; }
        if (!direct) continue;
        if (cur++ == index) return rest;
    }
    return nullptr;
}

bool remove_file(const char* path)
{
    if (!path) return false;
    char normalized[VFS_MAX_PATH];
    if (!normalize_path(path, normalized, sizeof(normalized))) return false;
    vfs_entry* cur = vfs_root;
    vfs_entry* prev = nullptr;
    while (cur) {
        if (cur->name && string_equal(cur->name, normalized)) {
            if (cur->type != NODE_FILE) return false;
            if (prev) prev->next = cur->next; else vfs_root = cur->next;
            free_entry(cur);
            return true;
        }
        prev = cur; cur = cur->next;
    }
    return false;
}

bool rename_path(const char* old_path, const char* new_path)
{
    if (!old_path || !new_path) return false;
    char oldn[VFS_MAX_PATH], newn[VFS_MAX_PATH];
    if (!normalize_path(old_path, oldn, sizeof(oldn)) || !normalize_path(new_path, newn, sizeof(newn))) return false;
    vfs_entry* e = find_entry(oldn);
    if (!e || find_entry(newn)) return false;
    size_t n = string_length(newn);
    if (n >= VFS_MAX_PATH) return false;
    memcpy(e->name, newn, n + 1);
    return true;
}

bool create_device_node(
    const char* path,
    const DeviceNodeInfo& info)
{
    if (!path)
        return false;

    if (find_entry(path))
        return false;

    vfs_entry* entry =
        allocate_entry(path, NODE_DEVICE);

    if (!entry)
        return false;

    entry->device_info = info;
    entry->has_device_info = true;

    return true;
}

bool remove_device_node(const char* path)
{
    if (!path)
        return false;

    char normalized[VFS_MAX_PATH];

    if (!normalize_path(
            path,
            normalized,
            sizeof(normalized)))
    {
        return false;
    }

    vfs_entry* current = vfs_root;
    vfs_entry* previous = nullptr;

    while (current)
    {
        if (current->name &&
            string_equal(
                current->name,
                normalized))
        {
            if (current->type != NODE_DEVICE)
                return false;

            if (previous)
                previous->next = current->next;
            else
                vfs_root = current->next;

            free_entry(current);

            return true;
        }

        previous = current;
        current = current->next;
    }

    return false;
}

bool get_device_info(
    const char* path,
    DeviceNodeInfo* out)
{
    if (!path || !out)
        return false;

    vfs_entry* entry = find_entry(path);

    if (!entry)
        return false;

    if (entry->type != NODE_DEVICE)
        return false;

    if (!entry->has_device_info)
        return false;

    *out = entry->device_info;

    return true;
}

uint32_t device_count()
{
    uint32_t count = 0;

    vfs_entry* current = vfs_root;

    while (current)
    {
        if (current->type == NODE_DEVICE)
            ++count;

        current = current->next;
    }

    return count;
}

const char* device_name_at(uint32_t index)
{
    uint32_t current_index = 0;

    vfs_entry* current = vfs_root;

    while (current)
    {
        if (current->type == NODE_DEVICE)
        {
            if (current_index == index)
                return current->name;

            ++current_index;
        }

        current = current->next;
    }

    return nullptr;
}

const DeviceNodeInfo* device_info_at(uint32_t index)
{
    uint32_t current_index = 0;

    vfs_entry* current = vfs_root;

    while (current)
    {
        if (current->type == NODE_DEVICE &&
            current->has_device_info)
        {
            if (current_index == index)
                return &current->device_info;

            ++current_index;
        }

        current = current->next;
    }

    return nullptr;
}

bool register_disk(
    uint64_t base,
    uint64_t size,
    uint8_t irq,
    uint8_t bus,
    uint8_t slot,
    uint8_t function,
    uint16_t vendor,
    uint16_t device)
{
    return register_device(
        DEVICE_DISK,
        "/devices/disk",
        &disk_counter,
        base,
        size,
        irq,
        bus,
        slot,
        function,
        vendor,
        device);
}

bool register_network_device(
    uint64_t base,
    uint64_t size,
    uint8_t irq,
    uint8_t bus,
    uint8_t slot,
    uint8_t function,
    uint16_t vendor,
    uint16_t device)
{
    return register_device(
        DEVICE_NETWORK,
        "/devices/net",
        &network_counter,
        base,
        size,
        irq,
        bus,
        slot,
        function,
        vendor,
        device);
}

bool register_usb_device(
    uint64_t base,
    uint64_t size,
    uint8_t irq,
    uint8_t bus,
    uint8_t slot,
    uint8_t function,
    uint16_t vendor,
    uint16_t device)
{
    return register_device(
        DEVICE_USB,
        "/devices/usb",
        &usb_counter,
        base,
        size,
        irq,
        bus,
        slot,
        function,
        vendor,
        device);
}

bool register_gpu_device(
    uint64_t base,
    uint64_t size,
    uint8_t irq,
    uint8_t bus,
    uint8_t slot,
    uint8_t function,
    uint16_t vendor,
    uint16_t device)
{
    return register_device(
        DEVICE_GPU,
        "/devices/gpu",
        &gpu_counter,
        base,
        size,
        irq,
        bus,
        slot,
        function,
        vendor,
        device);
}

bool register_input_device(
    uint64_t base,
    uint64_t size,
    uint8_t irq,
    uint8_t bus,
    uint8_t slot,
    uint8_t function,
    uint16_t vendor,
    uint16_t device)
{
    return register_device(
        DEVICE_INPUT,
        "/devices/input",
        &input_counter,
        base,
        size,
        irq,
        bus,
        slot,
        function,
        vendor,
        device);
}

bool register_audio_device(
    uint64_t base,
    uint64_t size,
    uint8_t irq,
    uint8_t bus,
    uint8_t slot,
    uint8_t function,
    uint16_t vendor,
    uint16_t device)
{
    return register_device(
        DEVICE_AUDIO,
        "/devices/audio",
        &audio_counter,
        base,
        size,
        irq,
        bus,
        slot,
        function,
        vendor,
        device);
}

void initialize_devices()
{
    if (!find_entry("/"))
        allocate_entry("/", NODE_DIRECTORY);

    if (!find_entry("/devices"))
        create_directory("/devices");

    if (!find_entry("/system"))
        create_directory("/system");

    if (!find_entry("/boot"))
        create_directory("/boot");

    if (!find_entry("/tmp"))
        create_directory("/tmp");

    if (!find_entry("/mnt"))
        create_directory("/mnt");

    if (!find_entry("/process"))
        create_directory("/process");

    if (!find_entry("/devices/disk"))
        create_directory("/devices/disk");

    if (!find_entry("/devices/net"))
        create_directory("/devices/net");

    if (!find_entry("/devices/usb"))
        create_directory("/devices/usb");

    if (!find_entry("/devices/gpu"))
        create_directory("/devices/gpu");

    if (!find_entry("/devices/input"))
        create_directory("/devices/input");

    if (!find_entry("/devices/audio"))
        create_directory("/devices/audio");

    if (!find_entry("/devices/console"))
        create_directory("/devices/console");
}

bool set_mode(const char* path, uint32_t mode)
{
    vfs_entry* e = find_entry(path);
    if (!e) return false;
    e->mode = mode & 07777u;
    return true;
}

bool get_mode(const char* path, uint32_t* out_mode)
{
    vfs_entry* e = find_entry(path);
    if (!e || !out_mode) return false;
    *out_mode = e->mode;
    return true;
}

bool set_owner(const char* path, uint32_t uid, uint32_t gid)
{
    vfs_entry* e = find_entry(path);
    if (!e) return false;
    e->uid = uid;
    e->gid = gid;
    return true;
}

bool get_owner(const char* path, uint32_t* out_uid, uint32_t* out_gid)
{
    vfs_entry* e = find_entry(path);
    if (!e) return false;
    if (out_uid) *out_uid = e->uid;
    if (out_gid) *out_gid = e->gid;
    return true;
}

bool create_symlink(const char* target, const char* link_path)
{
    if (!target || !link_path) return false;
    vfs_entry* e = allocate_entry(link_path, NODE_FILE);
    if (!e) return false;
    size_t len = string_length(target);
    char* copy = static_cast<char*>(allocator::alloc(len + 1));
    if (!copy) return false;
    for (size_t i = 0; i <= len; ++i) copy[i] = target[i];
    e->symlink_target = copy;
    e->mode = 0777u;
    return true;
}

const char* read_symlink(const char* path)
{
    vfs_entry* e = find_entry(path);
    if (!e) return nullptr;
    return e->symlink_target;
}

} // namespace vfs

bool vfs_init_from_ramfs()
{
    // Do not hide malformed archives or VFS installation failures from boot.
    // initramfs::mount() initializes the base device directories too.
    return blockos::initramfs::mount();
}
