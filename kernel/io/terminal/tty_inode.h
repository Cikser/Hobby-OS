#ifndef RISC_V_TTY_INODE_H
#define RISC_V_TTY_INODE_H

#include "../../fs/vfs_inode.h"
#include "../../mm/kalloc/kmem_cache.h"
#include "../../proc/sync/lock.h"
#include "../../proc/sync/sem.h"
#include "termios.h"

class TTYInode : public VfsInode {
public:
    TTYInode();
    ~TTYInode() override;

    static TTYInode* instance() {
        if (!s_instance) {
            s_instance = new TTYInode();
        }
        return s_instance;
    }

    int read(uint64_t offset, void* buf, uint64_t len) override;
    int write(uint64_t offset, const void* buf, uint64_t len) override;
    int readdir(uint32_t index, DirEntry* dir) override { return -1; }
    bool isDir() override { return false; }
    uint64_t size() override { return 0; }
    int stat(InodeStat* out) override;
    uint32_t inodeNum() const override { return 0; }
    int truncate(uint64_t size) override { return 0; }
    int ioctl(uint64_t req, void* argp) override;
    bool canRead() override;
    bool canWrite() override;

    void receive(char c);
    void attach(pid_t sid, pid_t pgid);

    void* operator new(size_t size) {
        if (!s_cache) {
            s_cache = new KMemCache<TTYInode>();
        }
        return s_cache->alloc();
    }

    void operator delete(void* ptr) {
        s_cache->free(ptr);
    }

private:
    static constexpr size_t BUFFER_SIZE = 4096;
    static constexpr size_t BUFFER_MASK = BUFFER_SIZE - 1;

    static constexpr uint16_t MARK_EOL = 1 << 8;
    static constexpr uint16_t MARK_EOF = 1 << 9;

    void processInput(uint8_t c);
    void storeChar(uint8_t c, uint16_t mark);
    void commitLine();
    void eraseChar();
    void eraseWord();
    void killLine();
    void reprintLine();
    void flushInput();
    void startOutput();
    void signalForeground(int sig);

    void echoChar(uint8_t c);
    void echoErase(uint8_t c);
    void outputChar(uint8_t c);

    bool isSpecial(uint8_t c, uint32_t index) const;
    int readCanonical(char* dst, uint64_t len);
    int readRaw(char* dst, uint64_t len);
    int checkJobControl(int sig);
    bool isControlling() const;
    int setTermios(const ktermios* next, bool flush);

    inline static KMemCache<TTYInode>* s_cache = nullptr;
    inline static TTYInode* s_instance = nullptr;

    uint16_t* m_ring;
    uint64_t m_head = 0;
    uint64_t m_tail = 0;
    uint64_t m_canonHead = 0;

    uint32_t m_column = 0;
    uint32_t m_canonColumn = 0;
    bool m_literalNext = false;
    bool m_stopped = false;

    ktermios m_termios;
    kwinsize m_winsize;
    pid_t m_sid = 0;
    pid_t m_fgPgid = 0;

    Semaphore m_readSem;
    Semaphore m_writeSem;
    mutable Lock m_lock;
};

#endif
