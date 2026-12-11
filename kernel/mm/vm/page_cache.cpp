#include "page_cache.h"
#include "page_meta.h"
#include "../mem.h"
#include "../kalloc/kalloc.h"
#include "../../hw/memlayout.h"

LRUCache<PageKey, uint64_t>* PageCache::s_pages = nullptr;
HashMap<uint64_t, uint32_t>* PageCache::s_files = nullptr;
uint64_t PageCache::s_generation = 0;
Lock PageCache::s_lock;

uint64_t PageCache::makeKey(VfsMount* mount, uint32_t inodeNum) {
    return ((uint64_t)mount->id() << 32) | inodeNum;
}

void PageCache::init() {
    if (s_pages) return;
    s_pages = new LRUCache<PageKey, uint64_t>(MAX_PAGES, onEvict);
    s_files = new HashMap<uint64_t, uint32_t>();
}

void PageCache::track(uint64_t file) {
    if (s_files->contains(file)) (*s_files)[file]++;
    else s_files->insert(file, 1);
}

void PageCache::onEvict(const PageKey& key, uint64_t& pa) {
    if (--(*s_files)[key.file] == 0) s_files->erase(key.file);
    if (PageRefCount::decRef(pa))
        MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pa));
}

uint64_t PageCache::acquire(VfsInode* inode, uint64_t index) {
    VfsMount* mount = inode->mount();
    if (!mount) return 0;
    PageKey key{makeKey(mount, inode->inodeNum()), index};

    s_lock.acquire();
    init();
    uint64_t pa;
    if (s_pages->get(key, pa)) {
        PageRefCount::incRef(pa);
        s_lock.release();
        return pa;
    }
    uint64_t generation = s_generation;
    s_lock.release();

    uint64_t offset = index * MemoryLayout::PAGE_SIZE;
    uint64_t size = inode->size();
    if (offset >= size) return 0;

    void* page = MemoryAllocator::kallocUserPage();
    if (!page) return 0;
    memset(page, 0, MemoryLayout::PAGE_SIZE);

    uint64_t len = size - offset;
    if (len > MemoryLayout::PAGE_SIZE) len = MemoryLayout::PAGE_SIZE;
    if (inode->read(offset, page, len) < 0) {
        MemoryAllocator::kfreePage(page);
        return 0;
    }
    pa = MemoryLayout::v2p((uint64_t)page);

    s_lock.acquire();
    uint64_t existing;
    if (s_pages->get(key, existing)) {
        PageRefCount::incRef(existing);
        s_lock.release();
        MemoryAllocator::kfreePage(page);
        return existing;
    }
    if (generation != s_generation) {
        s_lock.release();
        return pa;
    }

    s_pages->insert(key, pa);
    track(key.file);
    PageRefCount::incRef(pa);
    s_lock.release();
    return pa;
}

void PageCache::invalidate(VfsMount* mount, uint32_t inodeNum) {
    if (!mount) return;
    uint64_t file = makeKey(mount, inodeNum);

    s_lock.acquire();
    s_generation++;
    init();
    if (s_files->contains(file))
        s_pages->eraseIf([file](const PageKey& key, uint64_t&) { return key.file == file; });
    s_lock.release();
}
