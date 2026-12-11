#ifndef RISC_V_PAGE_CACHE_H
#define RISC_V_PAGE_CACHE_H

#include "../../types.h"
#include "../../lib/lru_cache.h"
#include "../../lib/hash_map.h"
#include "../../proc/sync/lock.h"
#include "../../fs/vfs_inode.h"

struct PageKey {
    uint64_t file;
    uint64_t index;
};

template<>
struct HashTrait<PageKey> {
    static uint64_t hash(const PageKey& key, uint64_t capacity) {
        uint64_t h = key.file * 0x9E3779B97F4A7C15ULL + key.index;
        h ^= h >> 29;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 32;
        return h % capacity;
    }
    static bool eq(const PageKey& a, const PageKey& b) {
        return a.file == b.file && a.index == b.index;
    }
};

class PageCache {
public:
    static uint64_t acquire(VfsInode* inode, uint64_t index);
    static void invalidate(VfsMount* mount, uint32_t inodeNum);

private:
    static constexpr uint64_t MAX_PAGES = 2048;

    static LRUCache<PageKey, uint64_t>* s_pages;
    static HashMap<uint64_t, uint32_t>* s_files;
    static uint64_t s_generation;
    static Lock s_lock;

    static uint64_t makeKey(VfsMount* mount, uint32_t inodeNum);
    static void init();
    static void track(uint64_t file);
    static void onEvict(const PageKey& key, uint64_t& pa);
};

#endif
