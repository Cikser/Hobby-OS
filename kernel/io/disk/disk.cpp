#include "disk.h"
#include "../../hw/memlayout.h"
#include "../../mm/kalloc/kalloc.h"
#include "../console/console.h"
#include "../../mm/mem.h"
#include "block_cache.h"

uint16_t Disk::m_usedIdx = 0;
volatile uint8_t Disk::m_status[QUEUE_SIZE / 3];
VirtioBlkReqHeader Disk::m_req[QUEUE_SIZE / 3];
uint8_t Disk::m_free[QUEUE_SIZE / 3];
Semaphore* Disk::m_slotSem[QUEUE_SIZE / 3];
Semaphore* Disk::m_coalesceSem[QUEUE_SIZE / 3];
uint64_t Disk::m_slotSector[QUEUE_SIZE / 3];
VirtqAvail* Disk::m_avail = nullptr;
VirtqUsed* Disk::m_used = nullptr;
VirtqDesc* Disk::m_desc = nullptr;
Lock Disk::m_lock;
bool Disk::m_interruptMode = false;
Semaphore* Disk::m_allocSem = nullptr;

void Disk::init() {
    if (readReg(VIRTIO_MAGIC) != VIRTIO_MAGIC_VALUE) {
        Console::panic("Disk::init(): wrong magic value");
    }
    if (readReg(VIRTIO_VERSION) != VIRTIO_VERSION_VALUE) {
        Console::panic("Disk::init(): wrong version value");
    }
    if (readReg(VIRTIO_DEVICE_ID) != VIRTIO_DEVICE_ID_VALUE) {
        Console::panic("Disk::init(): wrong device id");
    }

    uint32_t status = 0;
    writeReg(VIRTIO_STATUS, status |= VIRTIO_STATUS_ACK);
    writeReg(VIRTIO_STATUS, status |= VIRTIO_STATUS_DRIVER);

    writeReg(VIRTIO_DEVICE_FEATURES_SEL, 0);
    writeReg(VIRTIO_DRIVER_FEATURES_SEL, 0);
    writeReg(VIRTIO_DRIVER_FEATURES, 0);

    writeReg(VIRTIO_DEVICE_FEATURES_SEL, 1);
    writeReg(VIRTIO_DRIVER_FEATURES_SEL, 1);
    writeReg(VIRTIO_DRIVER_FEATURES, 1);

    writeReg(VIRTIO_STATUS, status |= VIRTIO_STATUS_FEATURES_OK);

    if (!(readReg(VIRTIO_STATUS) & VIRTIO_STATUS_FEATURES_OK))
        Console::panic("Disk::init(): features not accepted");

    writeReg(VIRTIO_QUEUE_SEL, 0);
    writeReg(VIRTIO_QUEUE_NUM, QUEUE_SIZE);

    m_desc = (VirtqDesc*)MemoryAllocator::kallocPage();
    m_avail = (VirtqAvail*)MemoryAllocator::kallocPage();
    m_used = (VirtqUsed*)MemoryAllocator::kallocPage();

    memset(m_desc, 0, MemoryLayout::PAGE_SIZE);
    memset(m_avail, 0, MemoryLayout::PAGE_SIZE);
    memset(m_used, 0, MemoryLayout::PAGE_SIZE);

    writeReg64(VIRTIO_QUEUE_DESC, MemoryLayout::v2p((uint64_t)m_desc));
    writeReg64(VIRTIO_QUEUE_AVAIL, MemoryLayout::v2p((uint64_t)m_avail));
    writeReg64(VIRTIO_QUEUE_USED, MemoryLayout::v2p((uint64_t)m_used));
    writeReg(VIRTIO_QUEUE_READY, 1);

    writeReg(VIRTIO_STATUS, status | VIRTIO_STATUS_DRIVER_OK);

    m_allocSem = new Semaphore(QUEUE_SIZE / 3);

    for (int i = 0; i < QUEUE_SIZE / 3; i++) {
        m_coalesceSem[i] = new Semaphore(0);
        m_slotSector[i] = -1;
    }

    Console::kprintf("Disk initialized\n");
}

void Disk::enableInterruptMode() {
    m_usedIdx = m_used->idx;
    for (auto & i : m_slotSem) {
        i = new Semaphore(0);
    }
    m_interruptMode = true;
}

void Disk::disableInterruptMode() {
    m_interruptMode = false;
}

int Disk::allocSlot() {
    m_allocSem->wait();
    m_lock.acquire();
    for (int i = 0; i < QUEUE_SIZE / 3; i++) {
        if (!m_free[i]) {
            m_free[i] = 1;
            m_lock.release();
            return i;
        }
    }
    m_lock.release();
    return -1;
}

void Disk::freeSlot(int slot) {
    m_lock.acquire();
    m_free[slot] = 0;
    m_slotSector[slot] = -1;
    m_lock.release();
    m_allocSem->signal();
}

void Disk::sendRequest(uint64_t sector, void* buf, opType op, bool force) {
    for (int i = 0; i < QUEUE_SIZE / 3; i++) {
        if (m_free[i] && m_slotSector[i] == sector) {
            m_coalesceSem[i]->wait();
            void* cached = BlockCache::lookup(sector);
            if (cached && op == READ) {
                memcpy(buf, cached, SECTOR_SIZE);
                return;
            }
        }
    }
    int slot = allocSlot();
    m_lock.acquire();
    m_slotSector[slot] = sector;
    m_lock.release();
    if (slot < 0)
        Console::panic("Disk::sendRequest(): no free slots");

    int d0 = slot * 3;
    int d1 = slot * 3 + 1;
    int d2 = slot * 3 + 2;

    m_req[slot].type = op;
    m_req[slot].reserved = 0;
    m_req[slot].sector = sector;
    m_status[slot] = 0xFF;

    m_desc[d0] = {MemoryLayout::v2p((uint64_t)&m_req[slot]),
        sizeof(VirtioBlkReqHeader), VIRTQ_DESC_F_NEXT, (uint16_t)d1 };
    m_desc[d1] = {MemoryLayout::v2p((uint64_t)buf),
        512, (uint16_t)(VIRTQ_DESC_F_NEXT | (op == READ ? VIRTQ_DESC_F_WRITE : 0)), (uint16_t)d2 };
    m_desc[d2] = {MemoryLayout::v2p((uint64_t)&m_status[slot]),
        1, VIRTQ_DESC_F_WRITE, 0 };

    m_avail->ring[m_avail->idx % QUEUE_SIZE] = d0;
    __sync_synchronize();
    m_avail->idx++;
    __sync_synchronize();

    writeReg(VIRTIO_QUEUE_NOTIFY, 0);

    if (m_interruptMode) {
        m_slotSem[slot]->wait();
    } else {
        while (m_status[slot] == 0xFF) {}
        __sync_synchronize();
    }

    if (m_status[slot] != 0)
        Console::panic("Disk::sendRequest(): request failed");

    if (!force) {
        BlockCache::insert(sector, buf);
    }
    freeSlot(slot);

    while (m_coalesceSem[slot]->waiting())
        m_coalesceSem[slot]->signal();
}

void Disk::interruptHandler() {
    uint32_t status = readReg(VIRTIO_INTERRUPT_STATUS);
    writeReg(VIRTIO_INTERRUPT_ACK, status);
    __sync_synchronize();

    while (m_usedIdx != m_used->idx) {
        __sync_synchronize();

        uint32_t id   = m_used->ring[m_usedIdx % QUEUE_SIZE].id;
        uint32_t slot = id / 3;
        m_usedIdx++;

        while (m_status[slot] == 0xFF) {}
        __sync_synchronize();

        m_slotSem[slot]->signal();
    }
}

void Disk::read(uint64_t sector, void* buf) {
    void* cached = BlockCache::lookup(sector);
    if (cached) {
        memcpy(buf, cached, SECTOR_SIZE);
        return;
    }

    sendRequest(sector, buf, READ);
}

void Disk::write(uint64_t sector, void* buf, bool force) {
    if (!force) {
        void* cached = BlockCache::lookup(sector);
        if (cached) {
            memcpy(cached, buf, SECTOR_SIZE);
            BlockCache::markDirty(sector);
            return;
        }
    }
    sendRequest(sector, buf, WRITE, force);
}