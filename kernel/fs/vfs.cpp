#include "vfs.h"
#include "inode_cache.h"
#include "path_cache.h"
#include "../io/console/console.h"
#include "../mm/mem.h"
#include "ext2/ext2.h"
#include "../proc/process/process.h"
#include "path_utils.h"
#include "devfs/devfs.h"
#include "procfs/procfs.h"

MountPoint* VFS::s_mounts = nullptr;
VfsMount* VFS::s_rootFs = nullptr;
Lock VFS::s_mountLock;
uint32_t VFS::s_nextMountId = 0;

void VFS::init() {
    mount("/", new Ext2Mount());
    mountAtBoot("/dev", new DevFs());
    mountAtBoot("/proc", new ProcFs());
    Console::kprintf("VFS initialized\n");
}

void VFS::mountAtBoot(const char* path, VfsMount* fs) {
    VfsInode* target = resolvePath(path);
    if (target)
        putInode(target, target->inodeNum());
    else if (mkdir(path) != 0)
        Console::kprintf("VFS: failed to create %s\n", path);

    if (mount(path, fs) != 0)
        Console::kprintf("VFS: failed to mount %s\n", path);
}

int VFS::mount(const char* path, VfsMount* fs) {
    if (!path || path[0] != '/' || !fs) return -1;
    bool isRoot = (path[1] == '\0');
    if (isRoot == (s_mounts != nullptr)) return -1;

    if (!isRoot) {
        if (path[strlen(path) - 1] == '/') return -1;
        VfsInode* target = resolvePath(path);
        if (!target) return -1;
        bool dir = target->isDir();
        putInode(target, target->inodeNum());
        if (!dir) return -1;
    }

    auto* mp = new MountPoint();
    mp->path = kstrdup(path, PATH_MAX);
    mp->pathLen = strlen(path);
    mp->fs = fs;

    s_mountLock.acquire();
    fs->m_id = ++s_nextMountId;
    mp->next = s_mounts;
    s_mounts = mp;
    if (isRoot) s_rootFs = fs;
    s_mountLock.release();

    if (!isRoot) PathCache::invalidatePrefix(path);
    return 0;
}

bool VFS::isMountPoint(const char* abs) {
    bool found = false;
    uint64_t len = strlen(abs);
    s_mountLock.acquire();
    for (auto* m = s_mounts; m; m = m->next) {
        if (m->pathLen == len && strcmp(m->path, abs) == 0) {
            found = true;
            break;
        }
    }
    s_mountLock.release();
    return found;
}

MountPoint* VFS::findMount(const char* abs, const char** rel) {
    MountPoint* best = nullptr;
    s_mountLock.acquire();
    for (auto* m = s_mounts; m; m = m->next) {
        if (strncmp(abs, m->path, m->pathLen) != 0) continue;
        char c = abs[m->pathLen];
        if (m->pathLen > 1 && c != '\0' && c != '/') continue;
        if (!best || m->pathLen > best->pathLen) best = m;
    }
    s_mountLock.release();
    *rel = abs + (best->pathLen > 1 ? best->pathLen : 0);
    return best;
}

VfsInode* VFS::getInode(VfsMount* fs, uint32_t inodeNum) {
    VfsInode* cached = InodeCache::lookup(fs, inodeNum);
    if (cached) return cached;

    VfsInode* fresh = fs->getInode(inodeNum);
    if (!fresh) return nullptr;

    return InodeCache::insert(fs, inodeNum, fresh);
}

void VFS::putInode(VfsInode* inode, uint32_t inodeNum) {
    if (VfsMount* fs = inode->mount())
        InodeCache::release(fs, inodeNum);
}

File* VFS::open(const char* path, uint32_t flags, uint32_t mode) {
    if (!s_mounts) return nullptr;

    VfsInode* inode = resolvePath(path, true);

    if (!inode) {
        if (!(flags & File::O_CREAT)) return nullptr;
        char* absPath = nullptr;
        if (path[0] == '/') {
            absPath = path_normalize("/", path);
        } else {
            Process* running = PCB::runningProcess();
            if (!running) return nullptr;
            absPath = running->resolveRelative(path);
        }
        if (!absPath) return nullptr;

        const char* name = nullptr;
        VfsInode* parent = resolveParent(absPath, &name);
        if (!parent) {
            MemoryAllocator::kfree(absPath);
            return nullptr;
        }

        VfsMount* fs = parent->mount();
        VfsInode* created = fs->create(parent, name, mode);
        putInode(parent, parent->inodeNum());

        if (!created) {
            MemoryAllocator::kfree(absPath);
            return nullptr;
        }

        uint32_t num = created->inodeNum();
        VfsInode* cached = InodeCache::insert(fs, num, created);

        PathCache::insert(absPath, num);
        MemoryAllocator::kfree(absPath);

        File* file = new File(cached, fs, flags);
        cached->onOpen(flags);
        return file;
    }
    uint32_t accessMode = flags & 0x3;
    bool canWrite = (accessMode == File::O_WRONLY || accessMode == File::O_RDWR);

    if ((flags & File::O_TRUNC) && canWrite) {
        if (inode->isDir()) {
            putInode(inode, inode->inodeNum());
            return nullptr;
        }
        inode->truncate(0);
    }

    File* file = new File(inode, inode->mount(), flags);
    inode->onOpen(flags);
    return file;
}

int VFS::mkdir(const char* path, uint32_t mode) {
    if (!s_mounts) return -1;

    const char* name = nullptr;
    VfsInode* parent = resolveParent(path, &name);
    if (!parent) return -1;
    if (!parent->isDir()) {
        putInode(parent, parent->inodeNum());
        return -1;
    }
    if (!name || *name == '\0') {
        putInode(parent, parent->inodeNum());
        return -1;
    }

    VfsMount* fs = parent->mount();
    int ret = fs->mkdir(parent, name, mode);
    putInode(parent, parent->inodeNum());
    PathCache::invalidate(path);
    return ret;
}

int VFS::create(const char* path, uint32_t mode) {
    if (!s_mounts) return -1;

    const char* name = nullptr;
    VfsInode* parent = resolveParent(path, &name);
    if (!parent) return -1;
    if (!parent->isDir()) {
        putInode(parent, parent->inodeNum());
        return -1;
    }
    if (!name || *name == '\0') {
        putInode(parent, parent->inodeNum());
        return -1;
    }

    VfsMount* fs = parent->mount();
    VfsInode* created = fs->create(parent, name, mode);
    putInode(parent, parent->inodeNum());
    if (!created) return -1;

    uint32_t num = created->inodeNum();
    PathCache::insert(path, num);
    InodeCache::insert(fs, num, created);
    InodeCache::release(fs, num);
    return 0;
}

int VFS::symlink(const char* target, const char* linkPath) {
    if (!s_mounts) return -1;

    const char* name = nullptr;
    VfsInode* parent = resolveParent(linkPath, &name);
    if (!parent) return -1;
    if (!parent->isDir()) {
        putInode(parent, parent->inodeNum());
        return -1;
    }
    if (!name || *name == '\0') {
        putInode(parent, parent->inodeNum());
        return -1;
    }

    VfsMount* fs = parent->mount();
    VfsInode* created = fs->symlink(parent, name, target);
    putInode(parent, parent->inodeNum());
    if (!created) return -1;

    uint32_t num = created->inodeNum();
    InodeCache::insert(fs, num, created);
    InodeCache::release(fs, num);
    return 0;
}

int VFS::unlink(const char* path, uint32_t flags) {
    if (!s_mounts) return -1;

    const char* name = nullptr;
    VfsInode* parent = resolveParent(path, &name);
    if (!parent) return -1;
    if (!parent->isDir()) {
        putInode(parent, parent->inodeNum());
        return -1;
    }
    if (!name || *name == '\0') {
        putInode(parent, parent->inodeNum());
        return -1;
    }

    VfsMount* fs = parent->mount();
    if (isMountPoint(path)) {
        putInode(parent, parent->inodeNum());
        return -16;
    }

    VfsInode* target = resolvePath(path);
    uint32_t targetNum = 0;
    if (target) {
        targetNum = target->inodeNum();
        bool isDir = target->isDir();
        putInode(target, targetNum);
        if (isDir && !(flags & AT_REMOVEDIR)) {
            putInode(parent, parent->inodeNum());
            return -1;
        }
    }

    int ret = fs->unlink(parent, name);
    putInode(parent, parent->inodeNum());

    if (ret == 0 && targetNum != 0) {
        PathCache::invalidate(path);
        InodeCache::invalidate(fs, targetNum);
    }

    return ret;
}


int VFS::rename(const char* oldPath, const char* newPath) {
    if (!s_mounts) return -1;

    const char* oldName = nullptr;
    VfsInode* oldParent = resolveParent(oldPath, &oldName);
    if (!oldParent) return -1;
    if (!oldParent->isDir() || !oldName || *oldName == '\0') {
        putInode(oldParent, oldParent->inodeNum());
        return -1;
    }

    const char* newName = nullptr;
    VfsInode* newParent = resolveParent(newPath, &newName);
    if (!newParent) {
        putInode(oldParent, oldParent->inodeNum());
        return -1;
    }
    if (!newParent->isDir() || !newName || *newName == '\0') {
        putInode(oldParent, oldParent->inodeNum());
        putInode(newParent, newParent->inodeNum());
        return -1;
    }

    if (oldParent->mount() != newParent->mount()) {
        putInode(oldParent, oldParent->inodeNum());
        putInode(newParent, newParent->inodeNum());
        return -1;
    }

    if (isMountPoint(oldPath) || isMountPoint(newPath)) {   // EBUSY
        putInode(oldParent, oldParent->inodeNum());
        putInode(newParent, newParent->inodeNum());
        return -16;
    }

    int ret = oldParent->mount()->rename(oldParent, oldName, newParent, newName);

    putInode(oldParent, oldParent->inodeNum());
    putInode(newParent, newParent->inodeNum());

    if (ret == 0) {
        PathCache::invalidate(oldPath);
        PathCache::invalidate(newPath);
    }

    return ret;
}

static constexpr int MAX_SYMLINK_DEPTH = 8;

static const char* findLastSlash(const char* str) {
    if (!str) return nullptr;
    const char* last = nullptr;
    for (const char* p = str; *p != '\0'; p++) {
        if (*p == '/') last = p;
    }
    return last;
}

VfsInode* VFS::resolvePath(const char* path, bool followFinal, int depth) {
    if (!s_mounts || !path) return nullptr;
    if (depth > MAX_SYMLINK_DEPTH) return nullptr;

    char* absolutePath = nullptr;

    if (path[0] == '/') {
        absolutePath = path_normalize("/", path);
    }
    else {
        Process* running = PCB::runningProcess();
        if (!running) return nullptr;
        absolutePath = running->resolveRelative(path);
    }

    if (!absolutePath) return nullptr;

    const char* rel = nullptr;
    MountPoint* mp = findMount(absolutePath, &rel);
    if (!mp) {
        MemoryAllocator::kfree(absolutePath);
        return nullptr;
    }
    VfsMount* fs = mp->fs;

    if (followFinal) {
        uint32_t cachedNum = PathCache::lookup(absolutePath);
        if (cachedNum != 0) {
            VfsInode* inode = getInode(fs, cachedNum);
            if (inode) {
                if (!inode->isSymlink()) {
                    MemoryAllocator::kfree(absolutePath);
                    return inode;
                }
                putInode(inode, cachedNum);
            }
            PathCache::invalidate(absolutePath);
        }
    }

    VfsInode* current = getInode(fs, fs->rootIno());
    const char* p = rel;
    if (*p == '/') p++;

    char* component = (char*)MemoryAllocator::kmalloc(PATH_MAX + 1);
    if (!component) {
        MemoryAllocator::kfree(absolutePath);
        return nullptr;
    }

    while (*p != '\0') {
        const char* compStart = p;
        uint64_t len = 0;
        while (*p != '\0' && *p != '/' && len < PATH_MAX)
            component[len++] = *p++;
        component[len] = '\0';
        bool isLast = (*p == '\0');
        if (*p == '/') p++;
        if (len == 0) continue;

        if (!current->isDir()) {
            putInode(current, current->inodeNum());
            MemoryAllocator::kfree(component);
            MemoryAllocator::kfree(absolutePath);
            return nullptr;
        }

        DirEntry entry;
        bool found = false;
        for (uint32_t i = 0; current->readdir(i, &entry) == 0; i++) {
            if (strcmp(entry.name, component) == 0) {
                putInode(current, current->inodeNum());
                current = getInode(fs, entry.inodeNum);
                found = true;
                break;
            }
        }

        if (!found) {
            putInode(current, current->inodeNum());
            MemoryAllocator::kfree(component);
            MemoryAllocator::kfree(absolutePath);
            return nullptr;
        }

        if (current->isSymlink() && (!isLast || followFinal)) {
            char* linkBuf = (char*)MemoryAllocator::kmalloc(PATH_MAX + 1);
            if (!linkBuf) {
                putInode(current, current->inodeNum());
                MemoryAllocator::kfree(component);
                MemoryAllocator::kfree(absolutePath);
                return nullptr;
            }

            int n = current->readlink(linkBuf, PATH_MAX);
            uint32_t curNum = current->inodeNum();
            putInode(current, curNum);

            if (n <= 0) {
                MemoryAllocator::kfree(linkBuf);
                MemoryAllocator::kfree(component);
                MemoryAllocator::kfree(absolutePath);
                return nullptr;
            }
            linkBuf[n] = '\0';

            char* targetPath = nullptr;
            if (linkBuf[0] == '/') {
                targetPath = kstrdup(linkBuf, PATH_MAX);
            } else {
                const char* linkSlash = compStart - 1;
                uint64_t dirLen = (linkSlash > absolutePath) ? (uint64_t)(linkSlash - absolutePath) : 1;

                targetPath = (char*)MemoryAllocator::kmalloc(dirLen + 1 + n + 1);
                if (targetPath) {
                    memcpy(targetPath, absolutePath, dirLen);
                    if (targetPath[dirLen - 1] != '/') {
                        targetPath[dirLen] = '/';
                        memcpy(targetPath + dirLen + 1, linkBuf, n);
                        targetPath[dirLen + 1 + n] = '\0';
                    } else {
                        memcpy(targetPath + dirLen, linkBuf, n);
                        targetPath[dirLen + n] = '\0';
                    }
                }
            }

            MemoryAllocator::kfree(linkBuf);

            if (!targetPath) {
                MemoryAllocator::kfree(component);
                MemoryAllocator::kfree(absolutePath);
                return nullptr;
            }

            uint64_t targetLen = strlen(targetPath);
            uint64_t remLen = strlen(p);
            char* newPath = (char*)MemoryAllocator::kmalloc(targetLen + 1 + remLen + 1);
            memcpy(newPath, targetPath, targetLen);
            uint64_t pos = targetLen;
            if (remLen > 0) {
                if (newPath[pos - 1] != '/') newPath[pos++] = '/';
                memcpy(newPath + pos, p, remLen);
                pos += remLen;
            }
            newPath[pos] = '\0';

            MemoryAllocator::kfree(targetPath);
            MemoryAllocator::kfree(component);
            MemoryAllocator::kfree(absolutePath);

            VfsInode* result = resolvePath(newPath, followFinal, depth + 1);
            MemoryAllocator::kfree(newPath);
            return result;
        }
    }

    if (followFinal && !current->isSymlink())
        PathCache::insert(absolutePath, current->inodeNum());

    MemoryAllocator::kfree(component);
    MemoryAllocator::kfree(absolutePath);
    return current;
}

VfsInode* VFS::resolveParent(const char* path, const char** outName) {
    if (!s_mounts) return nullptr;
    if (path[0] != '/') return nullptr;

    const char* lastSlash = path;
    for (const char* q = path; *q != '\0'; q++)
        if (*q == '/') lastSlash = q;

    *outName = lastSlash + 1;

    if (lastSlash == path)
        return resolvePath("/");

    uint64_t len = lastSlash - path;
    char* parentPath = (char*)MemoryAllocator::kmalloc(len + 1);
    if (!parentPath) return nullptr;

    memcpy(parentPath, path, len);
    parentPath[len] = '\0';

    VfsInode* result = resolvePath(parentPath);
    MemoryAllocator::kfree(parentPath);
    return result;
}