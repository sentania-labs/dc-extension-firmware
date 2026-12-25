#ifndef STATS_H
#define STATS_H

#include <stdint.h>
#include <stdbool.h>

// What the firmware reports about the power it switches (STAT_... commands, UPD_LAST).
// It only reports: nothing in here changes the power output.
//
// Everything runs in the main loop, except stats_rx_char() and stats_power_command(),
// which are called from the UART interrupt.

#define STATS_PROTO             1

#define STATS_SAMPLE_US         5000        // one sample of voltage and current
#define STATS_SAVE_S            600         // longest time between two saves
#define STATS_REGULAR_SAVE_S    590         // regular save, put off while a sag lasts
#define STATS_LATEST_SAVE_S     598         // but not longer than this
#define STATS_FIRST_SAVE_S      60          // first save after a start
#define STATS_EARLY_SAVE_S      60          // after a sag or STAT_CLEAR: this long after the last save
#define STATS_STARTS_KEPT       8

#define STATS_SAG_PCT           90          // a sag begins below this part of the usual voltage
#define STATS_SAG_END_PCT       95
#define STATS_HIGH_PCT          110         // above this for STATS_LEVEL_US: new usual voltage
#define STATS_LEVEL_US          10000000
#define STATS_AVERAGE_US        60000000    // time constant of the usual voltage
#define STATS_SETTLE_US         1000000     // no judgement until the voltage was there this long
#define STATS_MIN_SUPPLY_MV     3000

#define STATS_FLOOR_UA          30000       // current from which a load counts as present
#define STATS_LOAD_HOLD_US      100000
#define STATS_LOAD_WINDOW_US    5000000

#define STATS_MAX_STEP_US       25000       // more between two samples is a gap: no energy for it
#define STATS_MAX_GAP_US        2000000     // the voltage has to settle again after a longer one
#define STATS_MAX_MWH           999999999999ull

// Four flash sectors behind the staging area (see update_image.h), inside the first
// megabyte. Firmware without these reports does not use them.
#define STATS_FLASH_OFFSET      0x0FA000
#define STATS_FLASH_SECTORS     4

typedef enum {
    STATS_START_OTHER,
    STATS_START_POWER,
    STATS_START_RUN,
    STATS_START_WATCHDOG,
    STATS_START_JUMP
} stats_start_t;

// Once per start. First start of a firmware that came over the UART: reports it, and only
// when the line is out clears the install marker. A power cut in between sends it again.
// Only then the stored state is read, the start counted and saved.
void stats_start(stats_start_t kind, uint64_t now_us);

// Interrupt: PWR_ON or PWR_OFF was carried out
void stats_power_command(bool on);

// Changes with every power command. A sample during which it changed is not used.
uint8_t stats_power_seq(void);

// One sample: level of the power output, voltage, current
void stats_sample(uint64_t now_us, bool out_on, int32_t mv, int32_t ua);

// A sample was due and there is none
void stats_sample_missed(void);

// Interrupt: every received character. True if the line it belongs to is a STAT_ command.
bool stats_rx_char(char ch);

// Main loop: answers a received command, watches the time after a power command
void stats_poll(uint64_t now_us);

// Main loop, when there is time for a flash operation (typically 50 ms, at most 0.5 s
// once in 32 saves, a few ms otherwise): saves if it is due. Returns true if it did.
bool stats_save_if_due(uint64_t now_us);

// Before UPD_APPLY is acknowledged: saves, so that nothing is lost by the update
void stats_before_apply(uint64_t now_us);

// Provided by the firmware
void stats_send(const char *line);
void stats_report_install(void);    // returns when the line is out

#endif // STATS_H
