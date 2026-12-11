#ifndef RISC_V_PROCFS_H
#define RISC_V_PROCFS_H

#include "../vfs_inode.h"

class ProcFs;

class ProcInode : public VfsInode {
public:
    ProcInode(ProcFs* fs, uint32_t num) : m_fs(fs), m_num(num) {}

    int read(uint64_t offset, void* buf, uint64_t len) override;
    int write(uint64_t offset, const void* buf, uint64_t len) override { return -1; }
    int readdir(uint32_t index, DirEntry* dir) override;
    bool isDir() override;
    uint64_t size() override { return 0; }
    int stat(InodeStat* out) override;
    uint32_t inodeNum() const override { return m_num; }
    int truncate(uint64_t size) override { return -1; }
    bool isSymlink() override;
    int readlink(char* buf, uint64_t bufsize) override;
    VfsMount* mount() const override;

private:
    int generate(char* buf, uint64_t cap);

    ProcFs* m_fs;
    uint32_t m_num;
};

class ProcFs : public VfsMount {
public:
    static constexpr uint32_t ROOT_INO = 1;
    static constexpr uint32_t SELF_INO = 2;
    static constexpr uint32_t STAT_INO = 3;
    static constexpr uint32_t MEMINFO_INO = 4;
    static constexpr uint32_t UPTIME_INO = 5;
    static constexpr uint32_t LOADAVG_INO = 6;

    static constexpr uint32_t PID_DIR = 1;
    static constexpr uint32_t PID_STAT = 2;
    static constexpr uint32_t PID_STATUS = 3;
    static constexpr uint32_t PID_CMDLINE = 4;
    static constexpr uint32_t PID_COMM = 5;
    static constexpr uint32_t PID_EXE = 6;

    static constexpr uint32_t pidIno(pid_t pid, uint32_t kind) { return ((uint32_t)pid << 8) | kind; }
    static constexpr pid_t inoPid(uint32_t num) { return (pid_t)(num >> 8); }
    static constexpr uint32_t inoKind(uint32_t num) { return num & 0xFF; }

    VfsInode* getRoot() override { return getInode(ROOT_INO); }
    VfsInode* getInode(uint32_t num) override;
    void putInode(VfsInode* inode) override { delete inode; }
    int mkdir(VfsInode* parent, const char* path, uint32_t mode) override { return -1; }
    VfsInode* create(VfsInode* parent, const char* path, uint32_t mode) override { return nullptr; }
    int unlink(VfsInode* parent, const char* path) override { return -1; }
    VfsInode* symlink(VfsInode* parent, const char* name, const char* target) override { return nullptr; }
    int rename(VfsInode* oldParent, const char* oldName, VfsInode* newParent, const char* newName) override { return -1; }
    uint32_t rootIno() const override { return ROOT_INO; }
};

#endif