#include "devfs.h"
#include "../../mm/mem.h"
#include "../../io/terminal/tty_inode.h"

static constexpr uint32_t S_IFDIR = 0040000;
static constexpr uint32_t S_IFCHR = 0020000;

static constexpr uint8_t FT_DIR    = 2;
static constexpr uint8_t FT_CHRDEV = 3;

DevFs::DevFs()
    : m_root(this, ROOT_INO, DevInode::Kind::Dir, 0, 0755),
      m_null(this, NULL_INO, DevInode::Kind::Null, makeDev(1, 3), 0666),
      m_console(this, CONSOLE_INO, DevInode::Kind::Char, makeDev(5, 1), 0600, TTYInode::instance()),
      m_tty(this, TTY_INO, DevInode::Kind::Char, makeDev(5, 0), 0666, TTYInode::instance()),
      m_nodes{ { "null", &m_null }, { "console", &m_console }, { "tty", &m_tty } }
{}

VfsInode* DevFs::getInode(uint32_t num) {
    switch (num) {
    case ROOT_INO: return &m_root;
    case NULL_INO: return &m_null;
    case CONSOLE_INO: return &m_console;
    case TTY_INO: return &m_tty;
    default: return nullptr;
    }
}

VfsMount* DevInode::mount() const {
    return m_fs;
}

int DevInode::read(uint64_t offset, void* buf, uint64_t len) {
    switch (m_kind) {
    case Kind::Null: return 0;
    case Kind::Char: return m_backend->read(offset, buf, len);
    default: return -1;
    }
}

int DevInode::write(uint64_t offset, const void* buf, uint64_t len) {
    switch (m_kind) {
    case Kind::Null: return (int)len;
    case Kind::Char: return m_backend->write(offset, buf, len);
    default: return -1;
    }
}

int DevInode::readdir(uint32_t index, DirEntry* dir) {
    if (m_kind != Kind::Dir || !dir) return -1;

    const char* name;
    uint32_t num;
    uint8_t type;

    if (index == 0 || index == 1) {
        name = index == 0 ? "." : "..";
        num = m_num;
        type = FT_DIR;
    }
    else {
        uint32_t i = index - 2;
        if (i >= DevFs::NODE_COUNT) return -1;
        name = m_fs->m_nodes[i].name;
        num = m_fs->m_nodes[i].inode->inodeNum();
        type = m_fs->m_nodes[i].inode->isDir() ? FT_DIR : FT_CHRDEV;
    }

    strncpy(dir->name, name, sizeof(dir->name) - 1);
    dir->name[sizeof(dir->name) - 1] = '\0';
    dir->inodeNum = num;
    dir->fileType = type;
    return 0;
}

int DevInode::stat(InodeStat* out) {
    if (!out) return -1;

    memset(out, 0, sizeof(InodeStat));
    out->st_dev = m_fs->id();
    out->st_ino = m_num;
    out->st_mode = (isDir() ? S_IFDIR : S_IFCHR) | m_perm;
    out->st_nlink = isDir() ? 2 : 1;
    out->st_rdev = m_rdev;
    out->st_blksize = 4096;
    return 0;
}

int DevInode::ioctl(uint64_t req, void* argp) {
    return m_backend ? m_backend->ioctl(req, argp) : -25;
}

void DevInode::onOpen(uint32_t flags) {
    if (m_backend) m_backend->onOpen(flags);
}

void DevInode::onClose(uint32_t flags) {
    if (m_backend) m_backend->onClose(flags);
}

bool DevInode::canRead() {
    return m_backend ? m_backend->canRead() : true;
}

bool DevInode::canWrite() {
    return m_backend ? m_backend->canWrite() : true;
}
