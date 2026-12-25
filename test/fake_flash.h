#ifndef FAKE_FLASH_H
#define FAKE_FLASH_H

#include <stdbool.h>
#include <stdint.h>
#include <setjmp.h>

#define FAKE_FLASH_SIZE (2 * 1024 * 1024)

extern uint8_t fake_flash[FAKE_FLASH_SIZE];
extern long fake_ops;           // erase and program operations so far
extern long fake_cut_at;        // power is lost during this operation, -1: never
extern long fake_fail_at;       // this program operation writes nothing, -1: never
extern bool fake_cut_keeps;       // and that operation changes nothing
extern jmp_buf fake_power_loss;

void fake_flash_reset(uint32_t seed);
void fake_erase(uint32_t offs, uint32_t count);
void fake_program(uint32_t offs, const uint8_t *data, uint32_t count);

#endif // FAKE_FLASH_H
