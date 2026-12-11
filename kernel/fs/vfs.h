#ifndef RISC_V_VFS_H
#define RISC_V_VFS_H

#include "vfs_inode.h"
#include "file.h"

struct MountPoint {
    char* path;
    uint64_t pathLen;
    VfsMount* fs;
    MountPoint* next;
};

class VFS {
public:
    static void init();
    static int mount(const char* path, VfsMount* fs);
    static File* open(const char* path, uint32_t flags, uint32_t mode = 0666);
    static int mkdir(const char* path, uint32_t mode = 0777);
    static int create(const char* path, uint32_t mode = 0666);
    static int unlink(const char* path, uint32_t flags);
    static int symlink(const char* target, const char* linkPath);
    static int rename(const char* oldPath, const char* newPath);

    static constexpr uint32_t AT_REMOVEDIR = 0x200;

private:
    friend class Process;
    friend class SyscallHandler;
    static VfsInode* resolvePath(const char* path, bool followFinal = true, int depth = 0);
    static VfsInode* resolveParent(const char* path, const char** outName);

    static void mountAtBoot(const char* path, VfsMount* fs);
    static MountPoint* findMount(const char* absPath, const char** rel);
    static bool isMountPoint(const char* absPath);

    static VfsInode* getInode(VfsMount* fs, uint32_t inodeNum);
    static void putInode(VfsInode* inode, uint32_t inodeNum);

    static MountPoint* s_mounts;
    static VfsMount* s_rootFs;
    static Lock s_mountLock;
    static uint32_t s_nextMountId;
};

#endif