#include "elf.h"
#include "../../mm/vm/segment.h"
#include "../../mm/vm/mmap.h"
#include "../pcb.h"
#include "../../fs/file.h"
#include "../../fs/vfs.h"
#include "../../mm/mem.h"
#include "../../hw/riscv.h"
#include "../../mm/vm/page_cache.h"
#include "../../mm/vm/page_meta.h"

bool ElfLoader::validateHeader(const Elf64Header& hdr) {
    if (hdr.e_ident[0] != ELF_MAG0 || hdr.e_ident[1] != ELF_MAG1 ||
        hdr.e_ident[2] != ELF_MAG2 || hdr.e_ident[3] != ELF_MAG3) {
        return false;
    }

    if (hdr.e_ident[4] != ELF_CLASS_64) return false;
    if (hdr.e_ident[5] != ELF_DATA_2_LSB) return false;

    if (hdr.e_type != ET_EXEC && hdr.e_type != ET_DYN) return false;
    if (hdr.e_machine != EM_RISCV) return false;

    return true;
}

uint64_t ElfLoader::flagsToPte(uint32_t flags) {
    uint64_t pte = PMT::PAGE_U | PMT::PAGE_V;
    if (flags & PF_R) pte |= PMT::PAGE_R;
    if (flags & PF_W) pte |= PMT::PAGE_W;
    if (flags & PF_X) pte |= PMT::PAGE_X;
    return pte;
}

uint32_t ElfLoader::flagsToProt(uint32_t flags) {
    uint32_t prot = MMAP_PROT_NONE;
    if (flags & PF_R) prot |= MMAP_PROT_READ;
    if (flags & PF_W) prot |= MMAP_PROT_WRITE;
    if (flags & PF_X) prot |= MMAP_PROT_EXEC;
    return prot;
}

bool ElfLoader::canShareSegment(VfsInode* inode, const Elf64ProgramHeader& ph) {
    if (!inode || !inode->cacheable()) return false;
    constexpr uint64_t mask = MemoryLayout::PAGE_SIZE - 1;
    if ((ph.p_vaddr & mask) != (ph.p_offset & mask)) return false;
    return ph.p_offset + ph.p_filesz <= inode->size();
}

bool ElfLoader::mapSegmentShared(VfsInode* inode, PMT* pmt, const Elf64ProgramHeader& ph,
                                 uint64_t vaddrAligned, uint64_t offsetInPage, uint64_t pages) {
    constexpr uint64_t PAGE_SIZE = MemoryLayout::PAGE_SIZE;
    uint64_t flags = flagsToPte(ph.p_flags);
    uint64_t sharedFlags = flags;
    if (flags & PMT::PAGE_W)
        sharedFlags = (flags & ~PMT::PAGE_W) | PMT::PAGE_COW;

    uint64_t fileBase = ph.p_offset - offsetInPage;
    uint64_t fileEnd = ph.p_offset + ph.p_filesz;

    for (uint64_t k = 0; k < pages; k++) {
        uint64_t va = vaddrAligned + k * PAGE_SIZE;
        uint64_t pageStart = fileBase + k * PAGE_SIZE;
        uint64_t pa = 0;
        uint64_t mapFlags = flags;

        if (pageStart + PAGE_SIZE <= fileEnd) {
            pa = PageCache::acquire(inode, pageStart / PAGE_SIZE);
            mapFlags = sharedFlags;
        }
        else {
            void* page = MemoryAllocator::kallocUserPage();
            if (page) {
                memset(page, 0, PAGE_SIZE);
                if (pageStart < fileEnd) {
                    uint64_t from = pageStart > ph.p_offset ? pageStart : ph.p_offset;
                    inode->read(from, (uint8_t*)page + (from - pageStart), fileEnd - from);
                }
                pa = MemoryLayout::v2p((uint64_t)page);
            }
        }

        if (pa && pmt->mapPage(va, pa, mapFlags)) continue;

        if (pa && PageRefCount::decRef(pa))
            MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(pa));
        for (uint64_t j = 0; j < k; j++) {
            uint64_t done = pmt->unmapPage(vaddrAligned + j * PAGE_SIZE);
            if (done && PageRefCount::decRef(done))
                MemoryAllocator::kfreePage((void*)MemoryLayout::p2v(done));
        }
        return false;
    }
    return true;
}

ElfLoadInfo* ElfLoader::load(const char* path, PMT* pmt, SegmentTable* segTable, Mmap* mmap) {
    return loadImage(path, pmt, segTable, mmap, false);
}

ElfLoadInfo* ElfLoader::loadImage(const char* path, PMT* pmt, SegmentTable* segTable,
                                  Mmap* mmap, bool isInterp) {
    File* file = VFS::open(path, File::O_RDONLY);
    if (!file) return nullptr;

    Elf64Header header;
    file->read(&header, sizeof(header));
    if (!validateHeader(header) || (isInterp && header.e_type != ET_DYN)) {
        file->close();
        return nullptr;
    }
    auto* outInfo = (ElfLoadInfo*)MemoryAllocator::kmalloc(sizeof(ElfLoadInfo));
    memset(outInfo, 0, sizeof(ElfLoadInfo));

    uint64_t lo = ~0ULL;
    uint64_t hi = 0;
    for (uint16_t i = 0; i < header.e_phnum; i++) {
        Elf64ProgramHeader programHeader;
        file->seek(header.e_phoff + i * sizeof(Elf64ProgramHeader), File::SEEK_SET);
        file->read(&programHeader, sizeof(programHeader));

        if (programHeader.p_type == PT_INTERP && !isInterp) {
            if (programHeader.p_filesz == 0 || programHeader.p_filesz >= sizeof(outInfo->interp)) {
                file->close();
                MemoryAllocator::kfree(outInfo);
                return nullptr;
            }
            file->seek(programHeader.p_offset, File::SEEK_SET);
            file->read(outInfo->interp, programHeader.p_filesz);
            outInfo->interp[programHeader.p_filesz] = 0;
            continue;
        }

        if (programHeader.p_type != PT_LOAD || programHeader.p_memsz == 0) continue;

        uint64_t segLo = MemoryLayout::pageRoundDown(programHeader.p_vaddr);
        uint64_t segHi = MemoryLayout::pageRoundUp(programHeader.p_vaddr + programHeader.p_memsz);
        if (segLo < lo) lo = segLo;
        if (segHi > hi) hi = segHi;
    }

    uint64_t bias = 0;
    if (header.e_type == ET_DYN) {
        if (isInterp && mmap && hi > lo) {
            uint64_t va = mmap->reserve(hi - lo);
            if (va == MMAP_FAILED) {
                file->close();
                MemoryAllocator::kfree(outInfo);
                return nullptr;
            }
            bias = va - lo;
        }
        else {
            bias = ET_DYN_BASE;
        }
    }

    outInfo->entry = header.e_entry + bias;
    outInfo->startPc = outInfo->entry;
    outInfo->base = bias;
    outInfo->end = 0;
    outInfo->interpBase = 0;
    outInfo->phent = header.e_phentsize;
    outInfo->phnum = header.e_phnum;
    outInfo->phdr_va = 0;

    for (uint16_t i = 0; i < header.e_phnum; i++) {
        Elf64ProgramHeader programHeader;
        file->seek(header.e_phoff + i * sizeof(Elf64ProgramHeader), File::SEEK_SET);
        file->read(&programHeader, sizeof(programHeader));

        if (programHeader.p_type != PT_LOAD) continue;
        if (programHeader.p_memsz == 0) continue;

        uint64_t vaddr_aligned = MemoryLayout::pageRoundDown(programHeader.p_vaddr + bias);
        uint64_t offset_in_page = programHeader.p_vaddr + bias - vaddr_aligned;

        uint64_t pages = (offset_in_page + programHeader.p_memsz +
            MemoryLayout::PAGE_SIZE - 1) / MemoryLayout::PAGE_SIZE;

        uint64_t flags = flagsToPte(programHeader.p_flags);
        if (canShareSegment(file->inode(), programHeader)) {
            if (!mapSegmentShared(file->inode(), pmt, programHeader, vaddr_aligned,
                                  offset_in_page, pages)) {
                file->close();
                MemoryAllocator::kfree(outInfo);
                return nullptr;
            }
        }
        else {
            auto mem = MemoryAllocator::kallocUserPagesExact(pages);
            if (!mem) {
                file->close();
                MemoryAllocator::kfree(outInfo);
                return nullptr;
            }
            memset(mem, 0, pages * MemoryLayout::PAGE_SIZE);
            file->seek(programHeader.p_offset, File::SEEK_SET);
            file->read((uint8_t*)mem + offset_in_page, programHeader.p_filesz);

            uint64_t pa = MemoryLayout::v2p((uint64_t)mem);
            pmt->mapPages(vaddr_aligned, pa, pages, flags);
        }

        uint64_t segEnd = vaddr_aligned + pages * MemoryLayout::PAGE_SIZE;
        if (segEnd > outInfo->end) outInfo->end = segEnd;

        if (programHeader.p_offset == 0) {
            outInfo->phdr_va = programHeader.p_vaddr + bias + header.e_phoff;
        }

        if (isInterp && mmap) {
            mmap->adopt(vaddr_aligned, segEnd, flagsToProt(programHeader.p_flags));
            continue;
        }

        if (!segTable) continue;

        uint64_t vaEnd = vaddr_aligned + pages * MemoryLayout::PAGE_SIZE;
        uint8_t segFlags = (uint8_t)(flags & ~(PMT::PAGE_U | PMT::PAGE_V));

        if (programHeader.p_flags & PF_X) {
            segTable->setText(segFlags, vaddr_aligned, vaEnd);
        }
        else if ((programHeader.p_flags & (PF_R | PF_W)) == PF_R) {
            segTable->setRoData(segFlags, vaddr_aligned, vaEnd);
        }
        else if (programHeader.p_filesz == programHeader.p_memsz) {
            segTable->setData(segFlags, vaddr_aligned, vaEnd);
        }
        else {
            uint64_t dataEnd = MemoryLayout::pageRoundUp(
                vaddr_aligned + offset_in_page + programHeader.p_filesz);
            if (dataEnd > vaddr_aligned)
                segTable->setData(segFlags & ~SegmentDesc::SEG_X,
                                  vaddr_aligned, dataEnd);
            if (dataEnd < vaEnd)
                segTable->setBss(SegmentDesc::SEG_R | SegmentDesc::SEG_W,
                                 dataEnd, vaEnd);
        }
    }
    file->close();
    RiscV::fenceI();
    if (outInfo->phdr_va == 0) {
        outInfo->phdr_va = MemoryLayout::pageRoundDown(outInfo->entry) + header.e_phoff;
    }

    if (outInfo->interp[0]) {
        ElfLoadInfo* interpInfo = mmap
            ? loadImage(outInfo->interp, pmt, nullptr, mmap, true)
            : nullptr;
        if (!interpInfo) {
            MemoryAllocator::kfree(outInfo);
            return nullptr;
        }
        outInfo->interpBase = interpInfo->base;
        outInfo->startPc = interpInfo->entry;
        MemoryAllocator::kfree(interpInfo);
    }
    return outInfo;
}
