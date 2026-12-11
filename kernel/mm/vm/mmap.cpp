#include "mmap.h"
#include "page_cache.h"
#include "../../fs/file.h"
#include "../../hw/memlayout.h"
#include "../../mm/mem.h"
#include "../../proc/process/process.h"
#include "../../hw/riscv.h"

KMemCache<MmapRegion>* MmapRegion::s_cache = nullptr;
KMemCache<Mmap>* Mmap::s_cache = nullptr;

Mmap::Mmap(PMT* pmt, SegmentTable* segTable)
    : m_pmt(pmt),
      m_segTable(segTable),
      m_head(nullptr),
      m_nextHint(MMAP_TOP)
{}

Mmap::~Mmap() {
    MmapRegion* r = m_head;
    while (r) {
        if (r->shared && r->sharedRef) {
            r->sharedRef->refCount--;
            if (r->sharedRef->refCount == 0) delete r->sharedRef;
        }
        unmapPhysical(r->vaStart, r->vaEnd);
        MmapRegion* next = r->next;
        delete r;
        r = next;
    }
}

uint64_t Mmap::map(uint64_t hint, uint64_t length,
                   uint32_t prot, uint32_t flags,
                   int fd, uint64_t offset)
{
    if (length == 0) return MMAP_FAILED;
    if (!(flags & MMAP_MAP_PRIVATE) && !(flags & MMAP_MAP_SHARED)) return MMAP_FAILED;
    if ((flags & MMAP_MAP_ANONYMOUS) && fd != -1) return MMAP_FAILED;
    if (!(flags & MMAP_MAP_ANONYMOUS) && fd < 0) return MMAP_FAILED;

    uint64_t roundedLen = MemoryLayout::pageRoundUp(length);
    uint64_t pages = roundedLen / PAGE_SIZE;

    bool fixed = (flags & MMAP_MAP_FIXED) != 0;
    uint64_t va = allocVA(hint, pages, fixed);
    if (va == MMAP_FAILED) return MMAP_FAILED;

    if (fixed)
        removeOverlapping(va, roundedLen);

    uint64_t pteFlags = protToPte(prot);

    if (canShareFile(flags, fd, offset)) {
        if (!mapFileShared(va, pages, prot, fd, offset))
            return MMAP_FAILED;
        if (prot & MMAP_PROT_EXEC) RiscV::fenceI();
    }
    else {
        if (!mapPages(va, pages, pteFlags))
            return MMAP_FAILED;

        if (!(flags & MMAP_MAP_ANONYMOUS)) {
            if (fillFromFile(va, pages, fd, offset, length) < 0) {
                unmapPhysical(va, va + roundedLen);
                return MMAP_FAILED;
            }
            if (prot & MMAP_PROT_EXEC) RiscV::fenceI();
        }
    }

    auto r = new MmapRegion();
    r->vaStart = va;
    r->vaEnd = va + roundedLen;
    r->prot = prot;
    r->flags = flags;
    r->fd = fd;
    r->fileOffset = offset;
    r->shared = (flags & MMAP_MAP_SHARED) != 0;
    r->next = nullptr;
    r->sharedRef = nullptr;
    if (r->shared) {
        r->sharedRef = new MmapSharedRef();
        r->sharedRef->refCount = 1;
    }

    insertRegion(r);

    return va;
}

int Mmap::unmap(uint64_t addr, uint64_t length) {
    if (length == 0) return -1;
    if (addr % PAGE_SIZE != 0) return -1;

    uint64_t roundedLen = MemoryLayout::pageRoundUp(length);
    uint64_t end = addr + roundedLen;

    MmapRegion* prev = nullptr;
    MmapRegion* r = m_head;

    while (r && r->vaStart < end) {
        if (r->vaEnd <= addr) {
            prev = r;
            r = r->next;
            continue;
        }

        uint64_t overlapStart = (r->vaStart > addr) ? r->vaStart : addr;
        uint64_t overlapEnd = (r->vaEnd < end) ? r->vaEnd : end;

        bool trimLeft = (r->vaStart < addr);
        bool trimRight = (r->vaEnd > end);

        if (!trimLeft && !trimRight) {
            if (r->shared && r->sharedRef) {
                r->sharedRef->refCount--;
                if (r->sharedRef->refCount == 0) delete r->sharedRef;
            }
            unmapPhysical(r->vaStart, r->vaEnd);

            MmapRegion* del = r;
            r = r->next;
            if (prev) prev->next = r;
            else m_head = r;
            delete del;
            continue;
        }
        unmapPhysical(overlapStart, overlapEnd);

        if (trimLeft && trimRight) {
            uint64_t origEnd = r->vaEnd;
            r->vaEnd = addr;

            auto* right = new MmapRegion();
            right->vaStart = end;
            right->vaEnd = origEnd;
            right->prot = r->prot;
            right->flags = r->flags;
            right->fd = r->fd;
            right->fileOffset = r->fileOffset + (end - r->vaStart);
            right->shared = r->shared;
            right->sharedRef = r->sharedRef;
            if (right->sharedRef) right->sharedRef->refCount++;
            right->next = r->next;
            r->next = right;

            prev = right;
            r = right->next;
            continue;

        }
        if (trimLeft) {
            r->vaEnd = addr;
            prev = r;
            r    = r->next;
            continue;

        }
        r->vaStart = end;
        r->fileOffset = r->fileOffset + (end - overlapStart);
        prev = r;
        r = r->next;
    }

    return 0;
}

static constexpr int MMAP_ENOMEM = 12;
static constexpr int MMAP_EFAULT = 14;
static constexpr int MMAP_EINVAL = 22;

void Mmap::unlinkRegion(MmapRegion* r) {
    MmapRegion* prev = nullptr;
    MmapRegion* cur = m_head;
    while (cur && cur != r) {
        prev = cur;
        cur = cur->next;
    }
    if (!cur) return;
    if (prev) prev->next = r->next;
    else m_head = r->next;
    r->next = nullptr;
}

void Mmap::appendExtension(MmapRegion* r, uint64_t from, uint64_t to) {
    if (!r->sharedRef) {
        r->vaEnd = to;
        return;
    }

    auto* ext = new MmapRegion();
    ext->vaStart = from;
    ext->vaEnd = to;
    ext->prot = r->prot;
    ext->flags = r->flags;
    ext->fd = r->fd;
    ext->fileOffset = r->fileOffset + (from - r->vaStart);
    ext->shared = true;
    ext->next = nullptr;
    ext->sharedRef = new MmapSharedRef();
    ext->sharedRef->refCount = 1;
    insertRegion(ext);
}

uint64_t Mmap::remap(uint64_t oldAddr, uint64_t oldLength, uint64_t newLength,
                     uint32_t flags, uint64_t newAddr)
{
    bool fixed = (flags & MMAP_MREMAP_FIXED) != 0;

    if (flags & ~(MMAP_MREMAP_MAYMOVE | MMAP_MREMAP_FIXED)) return (uint64_t)-MMAP_EINVAL;
    if (fixed && !(flags & MMAP_MREMAP_MAYMOVE)) return (uint64_t)-MMAP_EINVAL;
    if (oldAddr % PAGE_SIZE != 0) return (uint64_t)-MMAP_EINVAL;
    if (oldLength == 0 || newLength == 0) return (uint64_t)-MMAP_EINVAL;
    if (oldLength > MMAP_TOP || newLength > MMAP_TOP) return (uint64_t)-MMAP_ENOMEM;

    uint64_t oldLen = MemoryLayout::pageRoundUp(oldLength);
    uint64_t newLen = MemoryLayout::pageRoundUp(newLength);
    uint64_t oldEnd = oldAddr + oldLen;
    if (oldEnd < oldAddr) return (uint64_t)-MMAP_EINVAL;

    if (fixed) {
        if (newAddr % PAGE_SIZE != 0) return (uint64_t)-MMAP_EINVAL;
        if (newAddr < MMAP_BASE || newAddr + newLen > MMAP_TOP) return (uint64_t)-MMAP_EINVAL;
        if (newAddr < oldEnd && oldAddr < newAddr + newLen) return (uint64_t)-MMAP_EINVAL;
    }

    MmapRegion* r = find(oldAddr);
    if (!r || r->vaEnd < oldEnd) return (uint64_t)-MMAP_EFAULT;

    if (!fixed) {
        if (newLen == oldLen) return oldAddr;
        if (newLen < oldLen) {
            unmap(oldAddr + newLen, oldLen - newLen);
            return oldAddr;
        }

        uint64_t grow = newLen - oldLen;
        if (oldEnd == r->vaEnd && oldAddr + newLen <= MMAP_TOP && isFree(oldEnd, grow)) {
            if (!mapPages(oldEnd, grow / PAGE_SIZE, protToPte(r->prot)))
                return (uint64_t)-MMAP_ENOMEM;
            appendExtension(r, oldEnd, oldAddr + newLen);
            return oldAddr;
        }

        if (!(flags & MMAP_MREMAP_MAYMOVE)) return (uint64_t)-MMAP_ENOMEM;
    }

    uint64_t target = newAddr;
    if (fixed) {
        unmap(target, newLen);
    }
    else {
        target = allocVA(0, newLen / PAGE_SIZE, false);
        if (target == MMAP_FAILED) return (uint64_t)-MMAP_ENOMEM;
    }

    uint64_t pteFlags = protToPte(r->prot);
    uint64_t moveLen = oldLen < newLen ? oldLen : newLen;
    uint64_t extra = newLen > oldLen ? newLen - oldLen : 0;

    if (extra && !mapPages(target + oldLen, extra / PAGE_SIZE, pteFlags))
        return (uint64_t)-MMAP_ENOMEM;

    uint64_t pages = moveLen / PAGE_SIZE;
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t pa = m_pmt->unmapPage(oldAddr + i * PAGE_SIZE);
        if (!pa) continue;
        uint64_t keepFlags = pageFlags(pa, r->prot, r->shared);
        if (m_pmt->mapPage(target + i * PAGE_SIZE, pa, keepFlags)) continue;

        m_pmt->mapPage(oldAddr + i * PAGE_SIZE, pa, keepFlags);
        for (uint64_t j = 0; j < i; j++) {
            uint64_t moved = m_pmt->unmapPage(target + j * PAGE_SIZE);
            if (moved) m_pmt->mapPage(oldAddr + j * PAGE_SIZE, moved, pageFlags(moved, r->prot, r->shared));
        }
        if (extra) unmapPhysical(target + oldLen, target + newLen);
        return (uint64_t)-MMAP_ENOMEM;
    }

    splitAt(oldAddr);
    splitAt(oldAddr + moveLen);

    MmapRegion* moved = find(oldAddr);
    unlinkRegion(moved);
    moved->vaStart = target;
    moved->vaEnd = target + moveLen;
    insertRegion(moved);

    if (extra) appendExtension(moved, target + moveLen, target + newLen);
    if (moveLen < oldLen) unmap(oldAddr + moveLen, oldLen - moveLen);

    return target;
}

void Mmap::splitAt(uint64_t va) {
    for (MmapRegion* r = m_head; r; r = r->next) {
        if (va <= r->vaStart || va >= r->vaEnd) continue;
        auto* right = new MmapRegion();
        *right = *r;
        right->vaStart = va;
        right->fileOffset = r->fileOffset + (va - r->vaStart);
        if (right->sharedRef) right->sharedRef->refCount++;
        r->vaEnd = va;
        r->next = right;
        return;
    }
}

int Mmap::protect(uint64_t addr, uint64_t length, uint32_t prot) {
    if (addr % PAGE_SIZE != 0) return -1;
    if (length == 0) return -1;

    uint64_t pages = MemoryLayout::pageRoundUp(length) / PAGE_SIZE;
    uint64_t end = addr + pages * PAGE_SIZE;

    splitAt(addr);
    splitAt(end);
    for (MmapRegion* r = m_head; r; r = r->next) {
        if (r->vaStart >= addr && r->vaEnd <= end)
            r->prot = prot;
    }

    for (uint64_t va = addr; va < end; va += PAGE_SIZE) {
        uint64_t pa = m_pmt->translate(va);
        if (!pa) continue;
        MmapRegion* r = find(va);
        m_pmt->unmapPage(va);
        m_pmt->mapPage(va, pa, pageFlags(pa, prot, r && r->shared));
    }

    return 0;
}

uint64_t Mmap::reserve(uint64_t length) {
    if (length == 0) return MMAP_FAILED;
    uint64_t pages = MemoryLayout::pageRoundUp(length) / PAGE_SIZE;
    return allocVA(0, pages, false);
}

bool Mmap::adopt(uint64_t vaStart, uint64_t vaEnd, uint32_t prot) {
    auto r = new MmapRegion();
    if (!r) return false;
    r->vaStart = vaStart;
    r->vaEnd = vaEnd;
    r->prot = prot;
    r->flags = MMAP_MAP_PRIVATE | MMAP_MAP_ANONYMOUS;
    r->fd = -1;
    r->fileOffset = 0;
    r->shared = false;
    r->sharedRef = nullptr;
    r->next = nullptr;
    insertRegion(r);
    return true;
}

void Mmap::clear() {
    MmapRegion* r = m_head;
    while (r) {
        MmapRegion* next = r->next;
        if (r->shared && r->sharedRef) {
            r->sharedRef->refCount--;
            if (r->sharedRef->refCount == 0) delete r->sharedRef;
        }
        delete r;
        r = next;
    }
    m_head = nullptr;
    m_nextHint = MMAP_TOP;
}

Mmap* Mmap::clone(PMT* newPmt, SegmentTable* newSegTable) const {
    auto* child = new Mmap(newPmt, newSegTable);
    if (!child) return nullptr;

    for (MmapRegion* r = m_head; r; r = r->next) {
        uint64_t pages = (r->vaEnd - r->vaStart) / PAGE_SIZE;
        uint64_t pteFlags = protToPte(r->prot);
        uint64_t childFlags = pteFlags;
        bool cow = !r->shared && (pteFlags & PMT::PAGE_W);
        if (cow) childFlags = (pteFlags & ~PMT::PAGE_W) | PMT::PAGE_COW;

        auto* nr = new MmapRegion();
        nr->vaStart = r->vaStart;
        nr->vaEnd = r->vaEnd;
        nr->prot = r->prot;
        nr->flags = r->flags;
        nr->fd = r->fd;
        nr->fileOffset = r->fileOffset;
        nr->shared = r->shared;
        nr->next = nullptr;
        nr->sharedRef = r->sharedRef;
        if (nr->sharedRef) nr->sharedRef->refCount++;
        child->insertRegion(nr);

        for (uint64_t i = 0; i < pages; i++) {
            uint64_t va = r->vaStart + i * PAGE_SIZE;
            uint64_t pa = m_pmt->translate(va);
            if (!pa) continue;

            if (!newPmt->mapPage(va, pa, childFlags)) {
                delete child;
                return nullptr;
            }
            PageRefCount::incRef(pa);

            if (cow) {
                m_pmt->unmapPage(va);
                m_pmt->mapPage(va, pa, childFlags);
            }
        }
    }

    child->m_nextHint = m_nextHint;
    return child;
}

MmapRegion* Mmap::find(uint64_t va) const {
    for (MmapRegion* r = m_head; r; r = r->next)
        if (va >= r->vaStart && va < r->vaEnd) return r;
    return nullptr;
}

uint64_t Mmap::allocVA(uint64_t hint, uint64_t pages, bool fixed) const {
    uint64_t len = pages * PAGE_SIZE;

    if (fixed) {
        if (hint == 0) return MMAP_FAILED;
        if (hint % PAGE_SIZE != 0) return MMAP_FAILED;
        if (hint < MMAP_BASE || hint + len > MMAP_TOP) return MMAP_FAILED;
        return hint;
    }

    if (hint != 0 && hint % PAGE_SIZE == 0 &&
        hint >= MMAP_BASE && hint + len <= MMAP_TOP &&
        isFree(hint, len)) {
        return hint;
    }

    if (m_nextHint < len + MMAP_BASE) return MMAP_FAILED;
    uint64_t candidate = (m_nextHint - len) & ~(PAGE_SIZE - 1);

    for (;;) {
        if (candidate < MMAP_BASE) return MMAP_FAILED;
        if (isFree(candidate, len)) {
            const_cast<Mmap*>(this)->m_nextHint = candidate;
            return candidate;
        }
        if (candidate < PAGE_SIZE) return MMAP_FAILED;
        candidate -= PAGE_SIZE;
    }
}

uint64_t Mmap::pageFlags(uint64_t pa, uint32_t prot, bool shared) {
    uint64_t flags = protToPte(prot);
    if (!shared && (flags & PMT::PAGE_W) && PageRefCount::getRef(pa) > 1)
        flags = (flags & ~PMT::PAGE_W) | PMT::PAGE_COW;
    return flags;
}

uint64_t Mmap::protToPte(uint32_t prot) {
    uint64_t flags = PMT::PAGE_V | PMT::PAGE_U;
    if (prot & MMAP_PROT_READ) flags |= PMT::PAGE_R;
    if (prot & MMAP_PROT_WRITE) flags |= PMT::PAGE_W;
    if (prot & MMAP_PROT_EXEC) flags |= PMT::PAGE_X;
    return flags;
}

bool Mmap::mapPages(uint64_t vaStart, uint64_t pages, uint64_t pteFlags) const {
    for (uint64_t i = 0; i < pages; i++) {
        void* page = MemoryAllocator::kallocUserPage();
        if (!page) {
            for (uint64_t j = 0; j < i; j++) {
                uint64_t va = vaStart + j * PAGE_SIZE;
                uint64_t pa = m_pmt->translate(va);
                m_pmt->unmapPage(va);
                if (pa) MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pa));
            }
            return false;
        }
        memset(page, 0, PAGE_SIZE);
        uint64_t pa = MemoryLayout::v2p((uint64_t)page);
        if (!m_pmt->mapPage(vaStart + i * PAGE_SIZE, pa, pteFlags)) {
            MemoryAllocator::kfreePage(page);
            for (uint64_t j = 0; j < i; j++) {
                uint64_t va = vaStart + j * PAGE_SIZE;
                uint64_t pa2 = m_pmt->translate(va);
                m_pmt->unmapPage(va);
                if (pa2) MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pa2));
            }
            return false;
        }
    }
    return true;
}

void Mmap::unmapPhysical(uint64_t vaStart, uint64_t vaEnd) const {
    for (uint64_t va = vaStart; va < vaEnd; va += PAGE_SIZE) {
        uint64_t pa = m_pmt->unmapPage(va);
        if (pa && PageRefCount::decRef(pa))
            MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pa));
    }
}

void Mmap::insertRegion(MmapRegion* r) {
    MmapRegion* prev = nullptr;
    MmapRegion* cur = m_head;
    while (cur && cur->vaStart < r->vaStart) {
        prev = cur;
        cur = cur->next;
    }
    r->next = cur;
    if (prev) prev->next = r;
    else m_head = r;
}

void Mmap::removeOverlapping(uint64_t addr, uint64_t len) {
    unmap(addr, len);
}

bool Mmap::isFree(uint64_t addr, uint64_t len) const {
    uint64_t end = addr + len;
    for (MmapRegion* r = m_head; r; r = r->next) {
        if (r->vaStart >= end) break;
        if (r->vaEnd > addr) return false;
    }
    return true;
}

int Mmap::fillFromFile(uint64_t vaStart, uint64_t pages,
                       int fd, uint64_t offset, uint64_t fileLen) const {
    File* file = PCB::runningProcess()->getFile(fd);
    if (!file) return -1;

    uint64_t remaining = fileLen;
    uint64_t va = vaStart;

    for (uint64_t i = 0; i < pages && remaining > 0; i++, va += PAGE_SIZE) {
        uint64_t pa  = m_pmt->translate(va);
        if (!pa) return -1;
        auto kva = (void*)MemoryLayout::p2v(pa);

        uint64_t toRead = (remaining < PAGE_SIZE) ? remaining : PAGE_SIZE;

        int n = file->seek(offset + i * PAGE_SIZE, File::SEEK_SET);
        if (n < 0) return -1;

        n = file->read(kva, toRead);
        if (n < 0) return -1;

        remaining -= (uint64_t)n;
    }
    return 0;
}

bool Mmap::canShareFile(uint32_t flags, int fd, uint64_t offset) const {
    if ((flags & MMAP_MAP_ANONYMOUS) || (flags & MMAP_MAP_SHARED)) return false;
    if (offset % PAGE_SIZE != 0) return false;

    File* file = PCB::runningProcess()->getFile(fd);
    if (!file || !file->inode()) return false;
    return file->inode()->cacheable();
}

bool Mmap::mapFileShared(uint64_t vaStart, uint64_t pages, uint32_t prot,
                         int fd, uint64_t offset) const {
    File* file = PCB::runningProcess()->getFile(fd);
    if (!file) return false;
    VfsInode* inode = file->inode();

    uint64_t fileSize = inode->size();
    uint64_t pteFlags = protToPte(prot);
    uint64_t sharedFlags = pteFlags;
    if (pteFlags & PMT::PAGE_W)
        sharedFlags = (pteFlags & ~PMT::PAGE_W) | PMT::PAGE_COW;

    for (uint64_t i = 0; i < pages; i++) {
        uint64_t va = vaStart + i * PAGE_SIZE;
        uint64_t fileOff = offset + i * PAGE_SIZE;

        if (fileOff >= fileSize) {
            if (!mapPages(va, 1, pteFlags)) {
                unmapPhysical(vaStart, va);
                return false;
            }
            continue;
        }

        uint64_t pa = PageCache::acquire(inode, fileOff / PAGE_SIZE);
        if (!pa) {
            unmapPhysical(vaStart, va);
            return false;
        }
        if (!m_pmt->mapPage(va, pa, sharedFlags)) {
            if (PageRefCount::decRef(pa))
                MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pa));
            unmapPhysical(vaStart, va);
            return false;
        }
    }
    return true;
}

bool Mmap::checkOperation(uint64_t va_start, uint64_t va_end, uint32_t op) const {
    while (va_start < va_end) {
        MmapRegion* desc = find(va_start);
        if (!desc) return false;
        if (!(desc->prot & op)) return false;
        if ((desc->prot & op) != op) return false;
        va_start = desc->vaEnd;
    }
    return true;
}

uint64_t Mmap::totalSize() const {
    uint64_t total = 0;
    for (MmapRegion* r = m_head; r; r = r->next)
        total += r->vaEnd - r->vaStart;
    return total;
}