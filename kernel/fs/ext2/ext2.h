#ifndef RISC_V_EXT2_H
#define RISC_V_EXT2_H

#include "ext2_disk.h"
#include "../vfs_inode.h"
#include "../../io/disk/disk.h"
#include "../../mm/kalloc/kmem_cache.h"
#include "../../mm/mem.h"

class Ext2Mount;

class Ext2Inode : public VfsInode {
public:
    Ext2Inode(Ext2Mount* mount, uint32_t num, const Ext2InodeDisk& raw)
        : m_mount(mount), m_num(num), m_raw(raw) {}

    void* operator new(size_t size) {
        if (!s_cache) {
            s_cache = new KMemCache<Ext2Inode>();
        }
        return s_cache->alloc();
    }
    void operator delete(void* ptr) { s_cache->free(ptr); }

    int read(uint64_t offset, void* buf, uint64_t len) override;
    int write(uint64_t offset, const void* buf, uint64_t len) override;
    int readdir(uint32_t index, DirEntry* dir) override;
    bool isDir() override;
    uint64_t size() override;
    int stat(InodeStat* out) override;
    uint32_t inodeNum() const override { return m_num; }
    int truncate(uint64_t size) override;
    bool isSymlink() override;
    int readlink(char* buf, uint64_t bufsize) override;
    VfsMount* mount() const override;
    int chmod(uint32_t mode) override;
    bool cacheable() override;

private:
    friend class Ext2Mount;
    uint32_t blockMap(uint32_t logical) const;
    uint32_t blockMapAlloc(uint32_t logical);

    static KMemCache<Ext2Inode>* s_cache;

    Ext2Mount* m_mount;
    uint32_t m_num;
    Ext2InodeDisk m_raw;
};

class Ext2Mount : public VfsMount {
public:
    Ext2Mount();

    VfsInode* getRoot() override;
    VfsInode* getInode(uint32_t num) override;
    void putInode(VfsInode* inode) override;
    int mkdir(VfsInode* parent, const char* path, uint32_t mode) override;
    VfsInode* create(VfsInode* parent, const char* path, uint32_t mode) override;
    int unlink(VfsInode* parent, const char* path) override;
    VfsInode* symlink(VfsInode* parent, const char* name, const char* target) override;
    int rename(VfsInode* oldParent, const char* oldName, VfsInode* newParent, const char* newName) override;
    virtual uint32_t rootIno() const override { return EXT2_ROOT_INODE; }

private:
    friend class Ext2Inode;
    void readBlock(uint32_t block, void* buf) const;
    void writeBlock(uint32_t block, const void* buf) const;
    uint32_t blockSize() const { return m_blockSize; }
    uint32_t sectorsPerBlock() const { return m_blockSize / Disk::SECTOR_SIZE; }
    Ext2BlockGroupDesc readGroupDesc(uint32_t group) const;
    void writeGroupDesc(uint32_t group, const Ext2BlockGroupDesc& desc) const;
    Ext2InodeDisk readRawInode(uint32_t num) const;
    void writeRawInode(uint32_t num, const Ext2InodeDisk& raw) const;
    uint32_t allocBlock(uint32_t preferGroup);
    void freeBlock(uint32_t block);
    uint32_t allocInode(uint32_t preferGroup, bool isDir);
    void freeInode(uint32_t num);
    int addDirEntry(Ext2Inode* dir, uint32_t inodeNum, const char* name, uint8_t fileType) const;
    int removeDirEntry(Ext2Inode* dir, const char* name);

    static KMemCache<Ext2Mount>* s_cache;

    Ext2SuperBlock m_sb;
    uint32_t m_blockSize;
    uint32_t m_groupCount;
    mutable Semaphore m_inodeMutex;
};

#endif