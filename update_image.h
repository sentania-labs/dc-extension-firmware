#ifndef UPDATE_IMAGE_H
#define UPDATE_IMAGE_H

#include <stdint.h>
#include <stdbool.h>

// Flash layout (offsets from the start of flash, 2 MB part assumed)
//   0x000000  first stage (boot2 + boot/stage1.c), 32 KB, only written by a hand flash
//   0x008000  firmware slot, 480 KB: update header, vector table at +0x100
//   0x080000  stored settings (flash_store.c), 4 KB
//   0x081000  install marker, 4 KB
//   0x082000  staging area for a received image, 480 KB
#define UPD_BOOT_SIZE       0x8000
#define UPD_APP_OFFSET      0x8000
#define UPD_APP_SIZE        (512 * 1024 - UPD_APP_OFFSET)
#define UPD_MARK_OFFSET     (512 * 1024 + 4096)
#define UPD_STAGE_OFFSET    (512 * 1024 + 8192)

// Image: 16 byte header (magic, header version, payload size, payload crc32, all u32 LE),
// then the payload. The payload is linked to run in the firmware slot, its vector table
// is at offset 0x100 of the image.
#define UPD_MAGIC           0x43444b4a  // "JKDC"
#define UPD_HEADER_VERSION  1
#define UPD_HEADER_SIZE     16
#define UPD_VTOR_OFFSET     0x100

#define UPD_SECTOR_SIZE     4096
#define UPD_PAGE_SIZE       256

#ifdef UPD_HOST_TEST
// Host tests bring their own flash
#define UPD_RAMFUNC(f) f
#define UPD_FLASH_BASE 0x10000000u
const uint8_t *upd_flash_ptr(uint32_t offs);
void upd_flash_erase(uint32_t offs);
void upd_flash_program(uint32_t offs, const uint8_t *page);
#else
#include "pico.h"
#include "hardware/flash.h"
#include "hardware/sync.h"

// Everything used while the firmware slot is rewritten has to run from RAM
#define UPD_RAMFUNC(f) __no_inline_not_in_flash_func(f)
#define UPD_FLASH_BASE XIP_BASE

static inline const uint8_t *upd_flash_ptr(uint32_t offs) {
    return (const uint8_t *)(XIP_BASE + offs);
}

static inline void upd_flash_erase(uint32_t offs) {
    uint32_t ints = save_and_disable_interrupts();
    flash_range_erase(offs, FLASH_SECTOR_SIZE);
    restore_interrupts(ints);
}

static inline void upd_flash_program(uint32_t offs, const uint8_t *page) {
    uint32_t ints = save_and_disable_interrupts();
    flash_range_program(offs, page, FLASH_PAGE_SIZE);
    restore_interrupts(ints);
}
#endif

uint32_t upd_crc32(uint32_t crc, const uint8_t *data, uint32_t len);

// Size of the image (header included) at this flash offset, 0 if there is no image
// this layout can run
uint32_t upd_image_check(uint32_t offs);

bool upd_marker_pending(void);
void upd_marker_set(void);
void upd_marker_clear(void);

// Copies the staged image into the firmware slot
bool upd_install(void);

// First stage: finishes an interrupted install, true if the firmware slot can be started
bool upd_boot_prepare(void);

// Running firmware, interrupts off: installs the staged image and starts it.
// Returns only if the staged image is not valid, nothing is changed then.
void upd_apply(void);

void upd_start_app(void);

#endif // UPDATE_IMAGE_H
