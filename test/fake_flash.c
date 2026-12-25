// Flash for the host tests: erase sets a sector to 0xff, program can only clear bits,
// and power can be lost in the middle of any operation.

#include "fake_flash.h"
#include "../update_image.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t fake_flash[FAKE_FLASH_SIZE];
long fake_ops;
long fake_cut_at = -1;
long fake_fail_at = -1;
bool fake_cut_keeps;
jmp_buf fake_power_loss;

static uint32_t rnd_state = 1;

static uint32_t rnd(void)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

void fake_flash_reset(uint32_t seed)
{
    memset(fake_flash, 0xff, sizeof(fake_flash));
    fake_ops = 0;
    fake_cut_at = -1;
    fake_fail_at = -1;
    fake_cut_keeps = false;
    rnd_state = seed * 2654435761u + 1;
}

static void check_range(uint32_t offs, uint32_t count, uint32_t align)
{
    if (offs % align || count % align || count == 0 || offs + count > FAKE_FLASH_SIZE)
    {
        fprintf(stderr, "fake flash: bad range 0x%x + 0x%x\n", offs, count);
        abort();
    }
}

void fake_erase(uint32_t offs, uint32_t count)
{
    check_range(offs, count, UPD_SECTOR_SIZE);
    if (fake_ops++ == fake_cut_at)
    {
        if (fake_cut_keeps)
        {
            longjmp(fake_power_loss, 1);
        }
        // An erase that lost power leaves anything, or everything as it was
        if (rnd() & 1)
        {
            for (uint32_t i = 0; i < count; i++)
            {
                fake_flash[offs + i] = (uint8_t)rnd();
            }
        }
        longjmp(fake_power_loss, 1);
    }
    memset(fake_flash + offs, 0xff, count);
}

void fake_program(uint32_t offs, const uint8_t *data, uint32_t count)
{
    check_range(offs, count, UPD_PAGE_SIZE);
    if (fake_ops == fake_fail_at)
    {
        fake_ops++;
        return;
    }
    if (fake_ops++ == fake_cut_at)
    {
        if (fake_cut_keeps)
        {
            longjmp(fake_power_loss, 1);
        }
        // A program that lost power: some bytes done, one half done
        uint32_t done = rnd() % count;
        for (uint32_t i = 0; i < done; i++)
        {
            fake_flash[offs + i] &= data[i];
        }
        fake_flash[offs + done] &= data[done] | (uint8_t)rnd();
        longjmp(fake_power_loss, 1);
    }
    for (uint32_t i = 0; i < count; i++)
    {
        fake_flash[offs + i] &= data[i];
    }
}

const uint8_t *upd_flash_ptr(uint32_t offs)
{
    return fake_flash + offs;
}

void upd_flash_erase(uint32_t offs)
{
    fake_erase(offs, UPD_SECTOR_SIZE);
}

void upd_flash_program(uint32_t offs, const uint8_t *page)
{
    fake_program(offs, page, UPD_PAGE_SIZE);
}
