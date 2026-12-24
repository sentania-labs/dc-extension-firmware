// Host stand-in for the SDK header, so that flash_store.c is tested as it is
#ifndef STUB_HARDWARE_FLASH_H
#define STUB_HARDWARE_FLASH_H

#include <stddef.h>
#include <stdint.h>
#include "fake_flash.h"

#define XIP_BASE            ((uintptr_t)fake_flash)
#define FLASH_PAGE_SIZE     256
#define FLASH_SECTOR_SIZE   4096

#define flash_range_erase(offs, count) fake_erase(offs, count)
#define flash_range_program(offs, data, count) fake_program(offs, data, count)

#endif
