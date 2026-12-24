#include "update_image.h"

#ifndef UPD_HOST_TEST
#include "hardware/structs/nvic.h"
#include "hardware/structs/scb.h"
#include "hardware/structs/systick.h"
#endif

// Nothing in this file may call into flash: no library calls, no tables, no switch.

#define MARK_SIZE 28
#define MARK_TRIALS 32      // one bit is cleared for every start of a firmware not confirmed yet

#define MARK_MAGIC 0x54534e49  // "INST", after the image magic

static uint32_t UPD_RAMFUNC(rd32)(const uint8_t *p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void UPD_RAMFUNC(wr32)(uint8_t *p, uint32_t value) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)(value >> (8 * i));
    }
}

// IEEE 802.3 crc32, as zlib
uint32_t UPD_RAMFUNC(upd_crc32)(uint32_t crc, const uint8_t *data, uint32_t len) {
    crc = ~crc;
    while (len--) {
        crc ^= *data++;
        for (int i = 0; i < 8; i++) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
        }
    }
    return ~crc;
}

uint32_t UPD_RAMFUNC(upd_image_check)(uint32_t offs) {
    const uint8_t *img = upd_flash_ptr(offs);
    uint32_t size = rd32(img + 8);

    if (rd32(img) != UPD_MAGIC || rd32(img + 4) != UPD_HEADER_VERSION) {
        return 0;
    }
    if (size < UPD_VTOR_OFFSET + 8 - UPD_HEADER_SIZE || size > UPD_APP_SIZE - UPD_HEADER_SIZE) {
        return 0;
    }

    // Built for this layout: stack in RAM, reset handler inside the firmware slot
    uint32_t sp = rd32(img + UPD_VTOR_OFFSET);
    uint32_t pc = rd32(img + UPD_VTOR_OFFSET + 4);
    uint32_t slot = UPD_FLASH_BASE + UPD_APP_OFFSET;
    if ((sp & 3) || sp <= 0x20000000u || sp > 0x20042000u) {
        return 0;
    }
    if (!(pc & 1) || pc < slot + UPD_VTOR_OFFSET + 8 || pc >= slot + UPD_HEADER_SIZE + size) {
        return 0;
    }

    // Firmware of this board, complete, and its start-up keeps the power pin
    uint32_t keep = rd32(img + UPD_DESC_OFFSET + 8);
    if (rd32(img + UPD_DESC_OFFSET) != UPD_DESC_MAGIC || !(rd32(img + UPD_DESC_OFFSET + 4) & UPD_DESC_KEEPS_PWR)) {
        return 0;
    }
    if (!(keep & 1) || keep < slot + UPD_VTOR_OFFSET + 8 || keep >= slot + UPD_HEADER_SIZE + size) {
        return 0;
    }
    if (rd32(img + UPD_DESC_SIZE) != size + UPD_HEADER_SIZE) {
        return 0;
    }

    if (upd_crc32(0, img + UPD_HEADER_SIZE, size) != rd32(img + 12)) {
        return 0;
    }
    return size + UPD_HEADER_SIZE;
}

// The marker says "install the staged image". It holds a copy of the header of the
// image it was set for, so it can never apply to another one.
static void UPD_RAMFUNC(marker_build)(uint8_t *page) {
    const uint8_t *hdr = upd_flash_ptr(UPD_STAGE_OFFSET);
    for (int i = 0; i < UPD_PAGE_SIZE; i++) {
        page[i] = 0xff;
    }
    wr32(page, UPD_MAGIC);
    wr32(page + 4, MARK_MAGIC);
    for (int i = 0; i < UPD_HEADER_SIZE; i++) {
        page[8 + i] = hdr[i];
    }
    wr32(page + MARK_SIZE - 4, upd_crc32(0, page, MARK_SIZE - 4));
}

bool UPD_RAMFUNC(upd_marker_pending)(void) {
    const uint8_t *mark = upd_flash_ptr(UPD_MARK_OFFSET);
    uint8_t page[UPD_PAGE_SIZE];
    marker_build(page);
    for (int i = 0; i < MARK_SIZE; i++) {
        if (mark[i] != page[i]) {
            return false;
        }
    }
    return true;
}

void UPD_RAMFUNC(upd_marker_set)(void) {
    const uint8_t *mark = upd_flash_ptr(UPD_MARK_OFFSET);
    uint8_t page[UPD_PAGE_SIZE];
    for (int i = 0; i < UPD_PAGE_SIZE; i++) {
        if (mark[i] != 0xff) {
            upd_flash_erase(UPD_MARK_OFFSET);
            break;
        }
    }
    marker_build(page);
    upd_flash_program(UPD_MARK_OFFSET, page);
}

void UPD_RAMFUNC(upd_marker_clear)(void) {
    uint8_t page[UPD_PAGE_SIZE];
    for (int i = 0; i < UPD_PAGE_SIZE; i++) {
        page[i] = 0;
    }
    upd_flash_program(UPD_MARK_OFFSET, page);
}

// True if the firmware slot holds the staged image
static bool UPD_RAMFUNC(slot_is_staged)(void) {
    const uint8_t *app = upd_flash_ptr(UPD_APP_OFFSET);
    const uint8_t *staged = upd_flash_ptr(UPD_STAGE_OFFSET);
    for (int i = 0; i < UPD_HEADER_SIZE; i++) {
        if (app[i] != staged[i]) {
            return false;
        }
    }
    return upd_image_check(UPD_APP_OFFSET) != 0;
}

bool UPD_RAMFUNC(upd_install)(void) {
    const uint8_t *staged = upd_flash_ptr(UPD_STAGE_OFFSET);
    uint32_t size = upd_image_check(UPD_STAGE_OFFSET);
    uint8_t page[UPD_PAGE_SIZE];

    if (size == 0) {
        return false;
    }
    for (uint32_t offs = 0; offs < size; offs += UPD_PAGE_SIZE) {
        if ((offs & (UPD_SECTOR_SIZE - 1)) == 0) {
            upd_flash_erase(UPD_APP_OFFSET + offs);
        }
        for (uint32_t i = 0; i < UPD_PAGE_SIZE; i++) {
            page[i] = offs + i < size ? staged[offs + i] : 0xff;
        }
        upd_flash_program(UPD_APP_OFFSET + offs, page);
    }
    return slot_is_staged();
}

bool UPD_RAMFUNC(upd_boot_prepare)(void) {
    // Without the marker nothing is installed, whatever the staging area holds
    if (upd_marker_pending() && upd_image_check(UPD_STAGE_OFFSET)) {
        for (int tries = 0; tries < 3 && !slot_is_staged(); tries++) {
            upd_install();
        }
        if (slot_is_staged()) {
            // Installed, but the new firmware did not clear the marker yet. Count the
            // starts: one that never gets that far must not be started for ever.
            const uint8_t *mark = upd_flash_ptr(UPD_MARK_OFFSET);
            uint8_t page[UPD_PAGE_SIZE];
            uint8_t left = mark[MARK_TRIALS];
            int trials = 0;
            for (int i = 0; i < 8; i++) {
                trials += !((left >> i) & 1);
            }
            if (trials >= UPD_TRIAL_MAX) {
                return false;
            }
            for (int i = 0; i < UPD_PAGE_SIZE; i++) {
                page[i] = 0xff;
            }
            page[MARK_TRIALS] = left & (uint8_t)(left - 1);
            upd_flash_program(UPD_MARK_OFFSET, page);
        }
    }
    return upd_image_check(UPD_APP_OFFSET) != 0;
}

void UPD_RAMFUNC(upd_apply)(void) {
    if (upd_image_check(UPD_STAGE_OFFSET) == 0) {
        return;
    }
    upd_marker_set();
    for (int tries = 0; tries < 3; tries++) {
        if (upd_install()) {
            upd_start_app();
            return;
        }
    }
    // The old firmware is gone and the new one does not verify. Stay here: the power
    // output keeps its level, and the first stage tries again after a power cycle.
#ifndef UPD_HOST_TEST
    for (;;) {
    }
#endif
}

#ifndef UPD_HOST_TEST
// Starts the firmware in the slot as a reset would, but without a reset: no peripheral
// and no pin is touched here.
void UPD_RAMFUNC(upd_start_app)(void) {
    const uint32_t *vtor = (const uint32_t *)(XIP_BASE + UPD_APP_OFFSET + UPD_VTOR_OFFSET);
    uint32_t sp = vtor[0];
    uint32_t pc = vtor[1];

    (void)save_and_disable_interrupts();
    nvic_hw->icer = 0xffffffffu;
    nvic_hw->icpr = 0xffffffffu;
    systick_hw->csr = 0;
    scb_hw->vtor = (uint32_t)vtor;
    pico_default_asm_volatile(
        "msr msp, %0\n"
        "cpsie i\n"
        "bx %1\n"
        : : "r" (sp), "r" (pc)
    );
    __builtin_unreachable();
}
#endif
