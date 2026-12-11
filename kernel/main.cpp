#include "fs/vfs.h"
#include "mm/kalloc/kalloc.h"
#include "hw/riscv.h"
#include "hw/clock.h"
#include "io/disk/disk.h"
#include "trap/trap.h"
#include "proc/process/process.h"
#include "proc/thread/thread.h"
#include "io/console/console.h"
#include "io/disk/block_cache.h"
#include "proc/scheduler.h"

int main() {
	Clock::init();
	TrapHandler::init();
	Console::init();
	MemoryAllocator::init();
	Disk::init();
	VFS::init();
	auto main = new Thread(nullptr);
	Process* initProc = Process::createInit("/bin/sh");
	Disk::enableInterruptMode();
	RiscV::ms_sstatus(RiscV::SSTATUS_SIE);
	RiscV::ms_sstatus(RiscV::SSTATUS_SPIE);

	while (initProc->state() != ProcState::ZOMBIE) {
		if (Scheduler::empty())
			__asm__ volatile("wfi");
		else
			PCB::yield();
	}
	
	RiscV::mc_sstatus(RiscV::SSTATUS_SIE);
	Disk::disableInterruptMode();
	BlockCache::flush();
	Console::kprintf("back in main\n");

	RiscV::stopEmulation();
}
