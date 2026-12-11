#ifndef RISC_V_DEVFS_H
#define RISC_V_DEVFS_H

#include "../vfs_inode.h"

class DevFs;

class DevInode : public VfsInode {
public:
    enum class Kind : uint8_t { Dir, Null, Char };

    DevInode(DevFs* fs, uint32_t num, Kind kind, uint32_t rdev, uint32_t perm,
             VfsInode* backend = nullptr)
        : m_fs(fs), m_num(num), m_kind(kind), m_rdev(rdev), m_perm(perm), m_backend(backend) {}

    int read(uint64_t offset, void* buf, uint64_t len) override;
    int write(uint64_t offset, const void* buf, uint64_t len) override;
    int readdir(uint32_t index, DirEntry* dir) override;
    bool isDir() override { return m_kind == Kind::Dir; }
    uint64_t size() override { return 0; }
    int stat(InodeStat* out) override;
    uint32_t inodeNum() const override { return m_num; }
    int truncate(uint64_t size) override { return isDir() ? -1 : 0; }
    int ioctl(uint64_t req, void* argp) override;
    void onOpen(uint32_t flags) override;
    void onClose(uint32_t flags) override;
    bool canRead() override;
    bool canWrite() override;
    VfsMount* mount() const override;

private:
    DevFs* m_fs;
    uint32_t m_num;
    Kind m_kind;
    uint32_t m_rdev;
    uint32_t m_perm;
    VfsInode* m_backend;
};

class DevFs : public VfsMount {
public:
    static constexpr uint32_t ROOT_INO    = 1;
    static constexpr uint32_t NULL_INO    = 2;
    static constexpr uint32_t CONSOLE_INO = 3;
    static constexpr uint32_t TTY_INO     = 4;

    DevFs();

    VfsInode* getRoot() override { return &m_root; }
    VfsInode* getInode(uint32_t num) override;
    void putInode(VfsInode* inode) override {}
    int mkdir(VfsInode* parent, const char* path, uint32_t mode) override { return -1; }
    VfsInode* create(VfsInode* parent, const char* path, uint32_t mode) override { return nullptr; }
    int unlink(VfsInode* parent, const char* path) override { return -1; }
    VfsInode* symlink(VfsInode* parent, const char* name, const char* target) override { return nullptr; }
    int rename(VfsInode* oldParent, const char* oldName, VfsInode* newParent, const char* newName) override { return -1; }
    uint32_t rootIno() const override { return ROOT_INO; }

private:
    friend class DevInode;

    struct Node {
        const char* name;
        DevInode* inode;
    };

    static constexpr uint32_t makeDev(uint32_t major, uint32_t minor) { return (major << 8) | minor; }
    static constexpr uint32_t NODE_COUNT = 3;

    DevInode m_root;
    DevInode m_null;
    DevInode m_console;
    DevInode m_tty;
    Node m_nodes[NODE_COUNT];
};

#endif