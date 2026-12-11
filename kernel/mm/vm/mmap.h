#ifndef RISC_V_MMAP_H
#define RISC_V_MMAP_H

#include "../../types.h"
#include "pmt.h"
#include "segment.h"
#include "page_meta.h"

static constexpr uint32_t MMAP_PROT_NONE = 0x0;
static constexpr uint32_t MMAP_PROT_READ = 0x1;
static constexpr uint32_t MMAP_PROT_WRITE = 0x2;
static constexpr uint32_t MMAP_PROT_EXEC = 0x4;

static constexpr uint32_t MMAP_MAP_SHARED = 0x01;
static constexpr uint32_t MMAP_MAP_PRIVATE = 0x02;
static constexpr uint32_t MMAP_MAP_FIXED = 0x10;
static constexpr uint32_t MMAP_MAP_ANONYMOUS = 0x20;

static constexpr uint32_t MMAP_MREMAP_MAYMOVE = 0x1;
static constexpr uint32_t MMAP_MREMAP_FIXED = 0x2;

static constexpr uint64_t MMAP_FAILED = ~0ULL;

static constexpr uint64_t MMAP_TOP = 0x0000003F00000000ULL;
static constexpr uint64_t MMAP_BASE = 0x0000002000000000ULL;

struct MmapSharedRef {
    uint32_t refCount;
    void* operator new(size_t size) {
        if (!s_cache) s_cache = new KMemCache<MmapSharedRef>();
        return s_cache->alloc();
    }
    void operator delete(void* ptr) { s_cache->free(ptr); }
private:
    inline static KMemCache<MmapSharedRef>* s_cache = nullptr;
};

struct MmapRegion {
    uint64_t vaStart;
    uint64_t vaEnd;
    uint32_t prot;
    uint32_t flags;
    int fd;
    uint64_t fileOffset;
    bool shared;
    MmapSharedRef* sharedRef;

    MmapRegion* next;

    void* operator new(size_t size) {
        if (!s_cache) s_cache = new KMemCache<MmapRegion>();
        return s_cache->alloc();
    }
    void operator delete(void* ptr) { s_cache->free(ptr); }

private:
    static KMemCache<MmapRegion>* s_cache;
};

class Mmap {
public:
    explicit Mmap(PMT* pmt, SegmentTable* segTable);
    ~Mmap();

    uint64_t map(uint64_t hint, uint64_t length, uint32_t prot,
                 uint32_t flags, int fd, uint64_t offset);

    int unmap(uint64_t addr, uint64_t length);
    uint64_t remap(uint64_t oldAddr, uint64_t oldLength, uint64_t newLength,
                   uint32_t flags, uint64_t newAddr);
    int protect(uint64_t addr, uint64_t length, uint32_t prot);

    uint64_t reserve(uint64_t length);
    bool adopt(uint64_t vaStart, uint64_t vaEnd, uint32_t prot);
    void clear();

    Mmap* clone(PMT* newPmt, SegmentTable* newSegTable) const;
    MmapRegion* find(uint64_t va) const;

    uint64_t totalSize() const;

    void* operator new(size_t size) {
        if (!s_cache) s_cache = new KMemCache<Mmap>();
        return s_cache->alloc();
    }
    void operator delete(void* ptr) { s_cache->free(ptr); }

    bool checkOperation(uint64_t va_start, uint64_t va_end, uint32_t op) const;

private:
    uint64_t allocVA(uint64_t hint, uint64_t pages, bool fixed) const;
    static uint64_t protToPte(uint32_t prot);
    static uint64_t pageFlags(uint64_t pa, uint32_t prot, bool shared);
    bool mapPages(uint64_t vaStart, uint64_t pages, uint64_t pteFlags) const;
    void unmapPhysical(uint64_t vaStart, uint64_t vaEnd) const;
    void insertRegion(MmapRegion* r);
    void removeOverlapping(uint64_t addr, uint64_t len);
    bool isFree(uint64_t addr, uint64_t len) const;
    int fillFromFile(uint64_t vaStart, uint64_t pages,
                     int fd, uint64_t offset, uint64_t fileLen) const;
    bool canShareFile(uint32_t flags, int fd, uint64_t offset) const;
    bool mapFileShared(uint64_t vaStart, uint64_t pages, uint32_t prot,
                       int fd, uint64_t offset) const;
    void splitAt(uint64_t va);
    void unlinkRegion(MmapRegion* r);
    void appendExtension(MmapRegion* r, uint64_t from, uint64_t to);

    PMT* m_pmt;
    SegmentTable* m_segTable;
    MmapRegion* m_head;
    uint64_t m_nextHint;

    static KMemCache<Mmap>* s_cache;

    static constexpr uint64_t PAGE_SIZE = MemoryLayout::PAGE_SIZE;
};

#endif