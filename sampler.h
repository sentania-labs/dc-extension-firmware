#ifndef SAMPLER_H
#define SAMPLER_H

#include <stdint.h>
#include <stdbool.h>

// Reads voltage and current from the sensor between two readings, every STATS_SAMPLE_US

#define SAMPLER_TIME_US         2500    // a sample takes about 1 ms, none begins later than this
#define SAMPLER_MARGIN_US       500     // before the reading, and none lasts longer than this
#define SAMPLER_TIMEOUT_US      20000   // away from a reading: a sensor that does not answer
#define SAMPLER_ERRORS_MAX      2       // in a row, then no samples until a reading went through

#define SAMPLER_REG_BUS         0x02    // INA219: bus voltage, 4 mV per bit from bit 3
#define SAMPLER_REG_CURRENT     0x04

// Main loop: one sample if it is time for one. It is over before "reading_us", when the
// next reading line is due, whatever the sensor does.
void sampler_poll(uint64_t now_us, uint64_t reading_us);

// A regular reading went through, or did not
void sampler_reading_done(bool ok);

// Provided by the firmware: reads a register, gives up at the time "until_us"
bool sampler_read(uint8_t reg, uint16_t *value, uint64_t until_us);
// A pair of register values. "seq" is stats_power_seq() from before the read.
void sampler_done(uint8_t seq, uint16_t bus_mv, int16_t current_raw);

#endif // SAMPLER_H
