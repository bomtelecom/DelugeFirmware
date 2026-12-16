// The SD card below its file system, which the instrument tests don't build: the disk access FatFs calls
// (RZA1/diskio.c), the card's asynchronous reads (RZA1/sdhi) and the firmware's card routine (drivers/sd/sd.c). FatFs
// itself is built. No card is in (unbuilt.h) unless a test inserts one, which is in memory (firmware_host.h).
#include "firmware_host.h"
#include "unbuilt.h"
#include <algorithm>
#include <cstring>
#include <string_view>
#include <vector>

extern "C" {
#include "RZA1/sdhi/inc/sd_async.h"
#include "RZA1/sdhi/inc/sdif.h"
#include "diskio.h"
#include "ff.h"
}

namespace {
constexpr uint32_t kSectorSize = 512;
constexpr uint32_t kNumSectors = 4096; // 2 MB
constexpr uint32_t kSectorsPerCluster = 8;
constexpr uint32_t kSectorsPerFat = 2;
constexpr uint32_t kRootEntries = 512;

// The card in, if one is: its sectors, and whether the firmware has initialised it since it went in. And who asks for
// its reads in the background, and hears they're done (the firmware's cluster loading, sd_async_init()).
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::vector<BYTE> card;
bool card_initialised = false;
SdAsyncNextFn next_read = nullptr;
SdAsyncDoneFn read_done = nullptr;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void put16(BYTE* at, uint16_t value) {
	at[0] = value & 0xFF;
	at[1] = value >> 8;
}

void put32(BYTE* at, uint32_t value) {
	put16(at, value & 0xFFFF);
	put16(at + 2, value >> 16);
}

void putText(BYTE* at, std::string_view text) {
	std::ranges::copy(text, at);
}

bool sectorsOnCard(LBA_t sector, UINT count) {
	return !card.empty() && sector + count <= kNumSectors;
}
} // namespace

namespace firmware_host {
void insertBlankCard() {
	card.assign(static_cast<size_t>(kNumSectors) * kSectorSize, 0);
	card_initialised = false;

	// The boot sector's BIOS parameter block, as a FAT12 format writes it.
	BYTE* boot = card.data();
	boot[0] = 0xEB;
	boot[1] = 0x3C;
	boot[2] = 0x90;
	putText(boot + 3, "DELUGE  ");
	put16(boot + 11, kSectorSize);
	boot[13] = kSectorsPerCluster;
	put16(boot + 14, 1); // reserved sectors: the boot sector
	boot[16] = 2;        // FATs
	put16(boot + 17, kRootEntries);
	put16(boot + 19, kNumSectors);
	boot[21] = 0xF8; // fixed disk
	put16(boot + 22, kSectorsPerFat);
	put16(boot + 24, 32); // sectors per track
	put16(boot + 26, 2);  // heads
	put32(boot + 28, 0);  // hidden sectors
	put32(boot + 32, 0);  // the sector count's in the 16-bit field
	boot[36] = 0x80;
	boot[38] = 0x29;
	put32(boot + 39, 0x12345678);
	putText(boot + 43, "NO NAME    ");
	putText(boot + 54, "FAT12   ");
	boot[510] = 0x55;
	boot[511] = 0xAA;

	// Each FAT's first two entries: the media byte, and end of chain.
	for (uint32_t fat = 0; fat < 2; fat++) {
		BYTE* entries = card.data() + (1 + fat * kSectorsPerFat) * kSectorSize;
		entries[0] = 0xF8;
		entries[1] = 0xFF;
		entries[2] = 0xFF;
	}
}

void ejectCard() {
	f_mount(nullptr, "", 0);
	card.clear();
	card_initialised = false;
}
} // namespace firmware_host

// The names are the firmware's.
// NOLINTBEGIN(readability-identifier-naming)
extern "C" {
// Declared by the firmware where it calls it (audio_file_manager.cpp).
DRESULT disk_read_without_streaming_first(BYTE pdrv, BYTE* buff, DWORD sector, UINT count);

// With no card in, the firmware asks, and leaves the card alone (e.g. the audio routine's cluster loading).
DSTATUS disk_initialize(BYTE /*pdrv*/) {
	if (card.empty()) {
		return STA_NOINIT | STA_NODISK;
	}
	card_initialised = true;
	return 0;
}
DSTATUS disk_status(BYTE /*pdrv*/) {
	if (card.empty()) {
		return STA_NOINIT | STA_NODISK;
	}
	return card_initialised ? 0 : STA_NOINIT;
}
DRESULT disk_read(BYTE /*pdrv*/, BYTE* buff, LBA_t sector, UINT count) {
	if (!sectorsOnCard(sector, count)) {
		return RES_PARERR;
	}
	memcpy(buff, card.data() + static_cast<size_t>(sector) * kSectorSize, static_cast<size_t>(count) * kSectorSize);
	return RES_OK;
}
DRESULT disk_read_without_streaming_first(BYTE pdrv, BYTE* buff, DWORD sector, UINT count) {
	return disk_read(pdrv, buff, sector, count);
}
DRESULT disk_write(BYTE /*pdrv*/, const BYTE* buff, LBA_t sector, UINT count) {
	if (!sectorsOnCard(sector, count)) {
		return RES_PARERR;
	}
	memcpy(card.data() + static_cast<size_t>(sector) * kSectorSize, buff, static_cast<size_t>(count) * kSectorSize);
	return RES_OK;
}
DRESULT disk_ioctl(BYTE /*pdrv*/, BYTE cmd, void* buff) {
	if (card.empty()) {
		return RES_NOTRDY;
	}
	switch (cmd) {
	case CTRL_SYNC:
		return RES_OK;
	case GET_SECTOR_COUNT:
		*static_cast<LBA_t*>(buff) = kNumSectors;
		return RES_OK;
	case GET_SECTOR_SIZE:
		*static_cast<WORD*>(buff) = kSectorSize;
		return RES_OK;
	case GET_BLOCK_SIZE:
		*static_cast<DWORD*>(buff) = 1;
		return RES_OK;
	default:
		return RES_PARERR;
	}
}
// 1 January 2026, midnight: what a file written to the card is stamped with.
DWORD get_fattime(void) {
	return ((2026 - 1980) << 25) | (1 << 21) | (1 << 16);
}
// The reads the firmware has the card do in the background, e.g. of the clusters a sample starts with: a card in
// memory does each the moment it's kicked, and with no card in, there's nothing to read.
void sd_async_init(int /*sd_port*/, SdAsyncNextFn next, SdAsyncDoneFn done) {
	next_read = next;
	read_done = done;
}
void sd_async_kick(void) {
	if (card.empty() || next_read == nullptr) {
		return;
	}
	SdAsyncRead read;
	while (next_read(&read)) {
		bool ok = disk_read(0, read.buff, read.sector, read.count) == RES_OK;
		read_done(read.user, ok ? SD_OK : SD_ERR);
	}
}
// A read in memory never times out or fails partway.
void sd_async_check_timeout(void) {
}
void sd_async_recover(void) {
}
void routineForSD(void) {
	unbuiltFirmware();
}

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
volatile uint32_t sdCardChangeCount = 0;
uint8_t currentlyAccessingCard = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)
}
// NOLINTEND(readability-identifier-naming)
