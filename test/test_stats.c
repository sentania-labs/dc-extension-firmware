// Host tests of the reports: commands and replies, start history, voltage range
// and sags, energy, what the load does after a power command, saves with power loss,
// flash write budget, UPD_LAST after every way an install can end.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fake_flash.h"
#include "../flash_store.h"
#include "../uart_update.h"
#include "../sampler.h"
#include "../stats.c"

static int checks = 0;
static int failures = 0;

#define CHECK(cond) do { \
        checks++; \
        if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

#define IS(command, reply) do { \
        const char *r_ = cmd(command); \
        checks++; \
        if (strcmp(r_, reply) != 0) { \
            failures++; \
            printf("FAIL %s:%d: %s: got '%s', expected '%s'\n", __FILE__, __LINE__, command, r_, reply); \
        } \
    } while (0)

// What the firmware provides
static char sent[512];
static int sent_count = 0;
static int start_calls = 0;

void stats_send(const char *line)
{
    snprintf(sent, sizeof(sent), "%s", line);
    sent_count++;
    size_t len = strlen(line);
    // Every reply: own prefix, one line, under 200 bytes, never like a reading
    CHECK(strncmp(line, "STAT;", 5) == 0 && len < 200 && strchr(line, '\n') == line + len - 1);
}

// What the KVM saw of an update, and the flash operations until then
static bool acked;
static int reports;
static long ops_at_ack;
static long ops_at_report;
static uint64_t now;

void upd_send(const char *line)
{
    sent_count++;
    if (strcmp(line, "UPD;OK;APPLYING\n") == 0)
    {
        acked = true;
        ops_at_ack = fake_ops;
    }
}

void upd_before_apply(void)
{
    stats_before_apply(now);
}

void upd_apply_staged(void)
{
    upd_apply();
}

void stats_report_install(void)
{
    CHECK(upd_marker_pending());
    reports++;
    ops_at_report = fake_ops;
}

void upd_start_app(void)
{
    start_calls++;
}

#define SECOND 1000000ull
#define STEP   STATS_SAMPLE_US

static bool feed(const char *line)
{
    bool ours = false;
    for (const char *s = line; *s; s++)
    {
        ours = stats_rx_char(*s);
    }
    return ours;
}

// One command as the KVM sends it, returns the reply without its line end
static const char *cmd(const char *line)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "\n%s\n", line);
    sent[0] = '\0';
    feed(buf);
    stats_poll(now);
    sent[strcspn(sent, "\n")] = '\0';
    return sent;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
    {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

#define IMG_SIZE 9000

static void make_image(uint8_t *img, uint8_t fill)
{
    for (uint32_t i = 0; i < IMG_SIZE; i++)
    {
        img[i] = (uint8_t)(fill + i * 7 + (i >> 8));
    }
    put32(img, UPD_MAGIC);
    put32(img + 4, UPD_HEADER_VERSION);
    put32(img + 8, IMG_SIZE - UPD_HEADER_SIZE);
    put32(img + UPD_VTOR_OFFSET, 0x20042000);
    put32(img + UPD_VTOR_OFFSET + 4, UPD_FLASH_BASE + UPD_APP_OFFSET + 0x1f7);
    put32(img + UPD_DESC_OFFSET, UPD_DESC_MAGIC);
    put32(img + UPD_DESC_OFFSET + 4, UPD_DESC_KEEPS_PWR);
    put32(img + UPD_DESC_OFFSET + 8, UPD_FLASH_BASE + UPD_APP_OFFSET + 0x231);
    put32(img + UPD_DESC_SIZE, IMG_SIZE);
    put32(img + 12, upd_crc32(0, img + UPD_HEADER_SIZE, IMG_SIZE - UPD_HEADER_SIZE));
}

// RAM as after a start (the C start-up clears it)
static void clear_ram(void)
{
    energy_fj = 0;
    covered_us = 0;
    have_prev = prev_on = missed = false;
    prev_us = prev_nw = 0;
    prev_seq = 0;
    supply_seen = settled = in_sag = is_high = false;
    cmd_seq = load_seq = 0;
    cmd_on = load_any = load_on = load_streak = load_sampled = false;
    load_result = LOAD_UNKNOWN;
    load_ma = 0;
    dirty = false;
    rx_pos = 0;
    rx_bad = rx_long = false;
    lines_in = lines_out = 0;
}

// A start of the firmware, as main() does it
static void start(stats_start_t kind)
{
    clear_ram();
    now = SECOND;
    stats_start(kind, now);
}

static uint8_t img_a[IMG_SIZE], img_b[IMG_SIZE], img_c[IMG_SIZE];

// A board with firmware A flashed by hand, not started yet
static void setup(uint32_t seed)
{
    fake_flash_reset(seed);
    make_image(img_a, 0x11);
    make_image(img_b, 0x77);
    make_image(img_c, 0xc3);
    memcpy(fake_flash + UPD_APP_OFFSET, img_a, IMG_SIZE);
    clear_ram();
    upd_poll(1000);                         // a command that a power loss interrupted
    start_calls = 0;
}

static void stage(const uint8_t *img)
{
    memcpy(fake_flash + UPD_STAGE_OFFSET, img, IMG_SIZE);
}

// Samples at the rate of the firmware
static void run(uint64_t us, bool on, int32_t mv, int32_t ma)
{
    for (uint64_t end = now + us; now < end; )
    {
        now += STEP;
        stats_sample(now, on, mv, ma * 1000);
        stats_poll(now);
    }
}

static void test_commands(void)
{
    setup(1);
    start(STATS_START_POWER);
    IS("STAT_INFO", "STAT;INFO;1;5;600;8;90;30;5000");
    IS("STAT_STARTS", "STAT;STARTS;1;1;1;0");
    IS("STAT_START;0", "STAT;START;0;1;power;-1");
    IS("STAT_RANGE;CLEAR", "STAT;RANGE;CLEAR;-1;-1;-1;0;0");
    IS("STAT_RANGE;START", "STAT;RANGE;START;-1;-1;-1;0;0");
    IS("STAT_ENERGY", "STAT;ENERGY;0;0");
    IS("STAT_LOAD", "STAT;LOAD;none;unknown;-1;-1");
    IS("STAT_CLEAR", "STAT;OK;CLEAR");
    IS("UPD_LAST", "STAT;UPD_LAST;none;0");
    IS("STAT_START;1", "STAT;ERR;index");
    IS("STAT_START;8", "STAT;ERR;index");
    IS("STAT_START;", "STAT;ERR;index");
    IS("STAT_START;-1", "STAT;ERR;index");
    IS("STAT_START;00", "STAT;ERR;index");
    IS("STAT_START;x", "STAT;ERR;index");
    IS("STAT_START;12345678901234567890", "STAT;ERR;index");       // 31, 32 and 33 characters
    IS("STAT_START;123456789012345678901", "STAT;ERR;index");
    IS("STAT_START;1234567890123456789012", "STAT;ERR;index");
    IS("STAT_START;0000000000000000000000000000000000000000000000000000000000000000000000000000000000", "STAT;ERR;index");
    IS("STAT_START;0", "STAT;START;0;1;power;-1");

    // Not a command: no reply
    static const char *const unknown[] = { "STAT_", "STAT_FOO", "STAT_INFO ", "STAT_INFO\r", "STAT_INFO;1", "STAT_START",
        "STAT_RANGE", "STAT_RANGE;", "STAT_RANGE;FOO", "stat_info", " STAT_INFO", "XSTAT_INFO", "STAT", "UPD_LAST;", "UPD_LAS",
        "UPD_INFO", "PWR_ON", "VERSION", "STAT_INFO_and_a_line_that_is_longer_than_the_buffer" };
    for (size_t i = 0; i < sizeof(unknown) / sizeof(unknown[0]); i++)
    {
        IS(unknown[i], "");
    }

    // Which lines are kept from the other command handling
    CHECK(feed("STAT_FOO\n") && !feed("PWR_ON\n") && !feed("\n") && !feed("UPD_LAST\n"));
    stats_poll(now);
    stats_poll(now);
    CHECK(!stats_rx_char('S') && !stats_rx_char('T') && !stats_rx_char('A') && !stats_rx_char('T'));
    CHECK(stats_rx_char('_') && stats_rx_char('I'));
    for (int i = 0; i < 1000; i++)          // a line without end, also over the 128 characters of the stock buffer
    {
        CHECK(stats_rx_char('x'));
    }
    CHECK(feed("\n"));
    sent_count = 0;
    stats_poll(now);
    CHECK(sent_count == 0);
    // Zero character, nothing is sent from the interrupt
    for (const char *s = "STAT_INFO"; *s; s++) stats_rx_char(*s);
    stats_rx_char('\0');
    stats_rx_char('\n');
    stats_poll(now);
    CHECK(sent_count == 0);
    // Commands that arrive while the main loop is busy: four wait and are answered in turn,
    // one in each call, more are dropped. Often enough for the counters to wrap.
    for (int i = 0; i < 100; i++)
    {
        static const char *const reply[] = { "STAT;ENERGY;", "STAT;INFO;", "STAT;UPD_LAST;", "STAT;LOAD;" };
        sent_count = 0;
        feed("\nSTAT_ENERGY\n\nSTAT_INFO\n\nUPD_LAST\n\nSTAT_LOAD\n\nSTAT_CLEAR\n");
        CHECK(sent_count == 0);
        for (int n = 0; n < 4; n++)
        {
            stats_poll(now);
            CHECK(sent_count == n + 1 && strncmp(sent, reply[n], strlen(reply[n])) == 0);
        }
        stats_poll(now);
        CHECK(sent_count == 4);
    }

    // The update code gives no reply to UPD_LAST, and takes the line
    bool taken = false;
    for (const char *s = "UPD_LAST\n"; *s; s++) taken = upd_rx_char(*s);
    sent_count = 0;
    upd_poll(1000);
    CHECK(taken && sent_count == 0);

    // The longest replies
    rec.energy_uwh = STATS_MAX_MWH * 1000;
    rec.covered_s = UINT32_MAX;
    IS("STAT_ENERGY", "STAT;ENERGY;999999999999;4294967295");
    rec.starts = rec.power_starts = UINT32_MAX;
    now = 4000000000ull * SECOND;
    IS("STAT_STARTS", "STAT;STARTS;4294967295;4294967295;8;3999999999");
}

static void test_starts(void)
{
    char expect[64];
    setup(2);
    start(STATS_START_WATCHDOG);            // after a flash by hand
    run(700 * SECOND, true, 19000, 1000);
    CHECK(stats_save_if_due(now));
    run(100 * SECOND, true, 19000, 1000);
    IS("STAT_STARTS", "STAT;STARTS;1;0;1;800");

    // Power loss 100 s after the last save: a lower limit
    start(STATS_START_POWER);
    IS("STAT_START;0", "STAT;START;0;2;power;700");
    IS("STAT_START;1", "STAT;START;1;1;watchdog;-1");
    IS("STAT_STARTS", "STAT;STARTS;2;1;2;0");
    // Lost again before anything was saved
    start(STATS_START_POWER);
    IS("STAT_START;0", "STAT;START;0;3;power;0");
    start(STATS_START_RUN);
    start(STATS_START_OTHER);
    IS("STAT_START;0", "STAT;START;0;5;other;0");
    IS("STAT_START;1", "STAT;START;1;4;run;0");
    IS("STAT_STARTS", "STAT;STARTS;5;2;5;0");
    IS("STAT_CLEAR", "STAT;OK;CLEAR");      // does not touch the history
    IS("STAT_STARTS", "STAT;STARTS;5;2;5;0");

    // More starts than are kept
    for (int i = 0; i < 20; i++)
    {
        now += (uint64_t)(60 + i) * SECOND;
        CHECK(stats_save_if_due(now));
        start(STATS_START_POWER);
    }
    IS("STAT_STARTS", "STAT;STARTS;25;22;8;0");
    for (int i = 0; i < 8; i++)
    {
        char line[32];
        snprintf(line, sizeof(line), "STAT_START;%d", i);
        snprintf(expect, sizeof(expect), "STAT;START;%d;%d;power;%d", i, 25 - i, 79 - i);
        IS(line, expect);
    }

    // Counters stop at their limit
    rec.starts = rec.power_starts = UINT32_MAX - 1;
    rec_save(now);
    start(STATS_START_POWER);
    start(STATS_START_POWER);
    IS("STAT_STARTS", "STAT;STARTS;4294967295;4294967295;8;0");
    IS("STAT_START;0", "STAT;START;0;4294967295;power;0");
}

static void test_sags(void)
{
    // Both supplies. The usual voltage has some ripple.
    static const int32_t supplies[] = { 12000, 19420 };
    for (int s = 0; s < 2; s++)
    {
        int32_t v = supplies[s];
        char expect[96];
        setup(3);
        start(STATS_START_POWER);
        for (int i = 0; i < 4000; i++)
        {
            run(STEP, true, v + (i % 7) * 4 - 12, 1000 + (i % 11) * 30);
        }
        snprintf(expect, sizeof(expect), "STAT;RANGE;START;%d;%d;1300;0;0", v - 12, v + 12);
        IS("STAT_RANGE;START", expect);

        // One sample at 89 %
        CHECK(!dirty);
        stats_sample(now += STEP, true, v * 89 / 100, 1500000);
        CHECK(dirty && in_sag);
        snprintf(expect, sizeof(expect), "STAT;RANGE;CLEAR;%d;%d;1500;1;1", v * 89 / 100, v + 12);
        IS("STAT_RANGE;CLEAR", expect);
        run(STEP, true, v, 1000);
        snprintf(expect, sizeof(expect), "STAT;RANGE;CLEAR;%d;%d;1500;1;0", v * 89 / 100, v + 12);
        IS("STAT_RANGE;CLEAR", expect);

        // 91 % is none. A dip that moves around the threshold is one.
        run(200000, true, v * 91 / 100, 1000);
        CHECK(!in_sag && rec.clear.sags == 1);
        for (int i = 0; i < 20; i++)
        {
            run(STEP, true, v * (i % 2 ? 91 : 88) / 100, 1000);
        }
        CHECK(in_sag && rec.clear.sags == 2);
        run(STEP, true, v * 96 / 100, 1000);
        CHECK(!in_sag);
        // An undervoltage of 9 s does not move the usual voltage
        run(9 * SECOND, true, v * 80 / 100, 1000);
        CHECK(in_sag && usual > (int64_t)(v * 98 / 100) << 16);
        run(20 * SECOND, true, v, 1000);
        CHECK(!in_sag && rec.clear.sags == 3 && since_start.sags == 3);

        // STAT_CLEAR: range since the clear begins anew, the one since the start stays
        IS("STAT_CLEAR", "STAT;OK;CLEAR");
        IS("STAT_RANGE;CLEAR", "STAT;RANGE;CLEAR;-1;-1;-1;0;0");
        CHECK(since_start.sags == 3 && since_start.min_mv == v * 80 / 100 && since_start.max_ma == 1500);
        run(STEP, true, v, 1000);
        snprintf(expect, sizeof(expect), "STAT;RANGE;CLEAR;%d;%d;1000;0;0", v, v);
        IS("STAT_RANGE;CLEAR", expect);
    }

    // Back after a sag, but only to 92 %: that is no new level. The sag is over after 10 s,
    // the next one counts.
    setup(3);
    start(STATS_START_POWER);
    run(30 * SECOND, true, 19000, 1000);
    run(STEP, true, 16000, 1000);
    run(9 * SECOND, true, 17480, 1000);
    CHECK(in_sag && since_start.sags == 1);
    run(2 * SECOND, true, 17480, 1000);
    CHECK(!in_sag && usual > (int64_t)18900 << 16);
    run(STEP, true, 16000, 1000);
    CHECK(in_sag && since_start.sags == 2);
    // Around the threshold for a long time: neither 10 s below nor 10 s above it
    for (int i = 0; i < 6; i++)
    {
        run(8 * SECOND, true, 17480, 1000);
        run(8 * SECOND, true, 16000, 1000);
    }
    CHECK(in_sag && since_start.sags == 2 && usual > (int64_t)18900 << 16);
    run(3 * SECOND, true, 16000, 1000);
    CHECK(!in_sag && usual == (int64_t)16000 << 16);

    // Slow droop: 19 V to 15 V in an hour. The average follows, the lowest voltage shows it.
    setup(3);
    start(STATS_START_POWER);
    run(2 * SECOND, true, 19000, 1000);
    for (int i = 0; i < 4000; i++)
    {
        run(900000, true, 19000 - i, 1000);
    }
    CHECK(since_start.sags == 0 && since_start.min_mv == 15001 && since_start.max_mv == 19000);
    // The same droop within 20 s is one
    setup(3);
    start(STATS_START_POWER);
    run(2 * SECOND, true, 19000, 1000);
    for (int i = 0; i < 4000; i++)
    {
        run(STEP, true, 19000 - i, 1000);
    }
    CHECK(since_start.sags == 1);

    // Output off: no sag, no voltage range. On again: the rise of the voltage is not judged.
    setup(3);
    start(STATS_START_POWER);
    run(5 * SECOND, true, 19000, 1000);
    run(5 * SECOND, false, 0, 0);
    run(30 * SECOND, false, 19000, 0);
    for (int32_t v = 0; v < 19000; v += 500)
    {
        run(STEP, true, v, 8000);
    }
    run(5 * SECOND, true, 19000, 1000);
    IS("STAT_RANGE;START", "STAT;RANGE;START;19000;19000;8000;0;0");
    // Off during a sag: the sag is over
    run(100000, true, 10000, 1000);
    CHECK(in_sag);
    run(STEP, false, 0, 0);
    IS("STAT_RANGE;START", "STAT;RANGE;START;10000;19000;8000;1;0");
    // Off and on between two samples: judged again only after it settled
    run(5 * SECOND, true, 19000, 1000);
    stats_power_command(false);
    stats_power_command(true);
    run(100000, true, 9000, 1000);
    run(5 * SECOND, true, 19000, 1000);
    CHECK(since_start.sags == 1 && since_start.min_mv == 10000);
    // A PWR_ON that changes nothing does not blind it
    stats_power_command(true);
    run(STEP, true, 9000, 1000);
    CHECK(since_start.sags == 2 && since_start.min_mv == 9000);

    // Supply changed with the output on
    setup(3);
    start(STATS_START_POWER);
    run(60 * SECOND, true, 12000, 1000);
    run(9 * SECOND, true, 19000, 1000);
    CHECK(since_start.sags == 0 && usual < (int64_t)14000 << 16);
    run(2 * SECOND, true, 19000, 1000);
    CHECK(usual == (int64_t)19000 << 16);
    run(100000, true, 16900, 1000);         // judged by the new voltage
    run(SECOND, true, 19000, 1000);
    CHECK(since_start.sags == 1);
    run(11 * SECOND, true, 12000, 1000);
    CHECK(since_start.sags == 2 && !in_sag && usual == (int64_t)12000 << 16);
    run(100000, true, 10700, 1000);
    CHECK(since_start.sags == 3 && in_sag);
    run(SECOND, true, 12000, 1000);
    // Unplugged with the output on, 30 s later another supply
    run(30 * SECOND, true, 0, 0);
    CHECK(since_start.sags == 4 && !in_sag && !settled);
    run(30 * SECOND, true, 19000, 1000);
    CHECK(since_start.sags == 4 && settled && usual == (int64_t)19000 << 16);

    // Sensor away for a while: begins again, no sag from what was before
    now += 10 * SECOND;
    run(5 * SECOND, true, 12000, 1000);
    CHECK(since_start.sags == 4 && usual == (int64_t)12000 << 16);

    // Limits: counter, highest value of the sensor, negative current
    rec.clear.sags = since_start.sags = UINT32_MAX - 1;
    for (int i = 0; i < 3; i++)
    {
        run(STEP, true, 8000, -3);
        run(STEP, true, 12000, -3);
    }
    stats_sample(now += STEP, true, 32760, 32767 * 15625 / 32);
    IS("STAT_RANGE;CLEAR", "STAT;RANGE;CLEAR;0;32760;15999;4294967295;0");
    IS("STAT_CLEAR", "STAT;OK;CLEAR");
    run(STEP, true, 12000, -3);
    IS("STAT_RANGE;CLEAR", "STAT;RANGE;CLEAR;12000;12000;0;0;0");
}

static void test_energy(void)
{
    // One hour of 19 V, 2 A: 38 Wh
    setup(4);
    start(STATS_START_POWER);
    stats_sample(now, true, 19000, 2000000);
    run(3600 * SECOND, true, 19000, 2000);
    IS("STAT_ENERGY", "STAT;ENERGY;38000;3600");
    // Off: time goes on, energy does not, also if the sensor shows an offset
    run(3600 * SECOND, false, 19000, 5);
    CHECK(rec.covered_s == 7200 && rec.energy_uwh / 1000 == 38000);
    run(60 * SECOND, true, 19000, -5);
    CHECK(rec.energy_uwh / 1000 == 38000);

    // A ramp from 0 to 4 A in 2000 s at irregular sample times: 12 V * 2 A * 2000 s = 13333.3 mWh
    setup(4);
    start(STATS_START_POWER);
    uint64_t t0 = now;
    uint32_t rnd = 12345;
    stats_sample(now, true, 12000, 0);
    while (now - t0 < 2000 * SECOND)
    {
        rnd = rnd * 1103515245u + 12345u;
        now += 1000 + (rnd >> 16) % 20000;
        if (now - t0 > 2000 * SECOND)
        {
            now = t0 + 2000 * SECOND;
        }
        stats_sample(now, true, 12000, (int32_t)((now - t0) / 500));
    }
    double error = (double)rec.energy_uwh / 13333333.3 - 1;
    CHECK(error > -1e-5 && error < 1e-5);

    // A load that pulses in a pattern that has nothing to do with the samples: 3 A for
    // 3.3 ms of every 10.7 ms, 19 V, 1000 s
    setup(4);
    start(STATS_START_POWER);
    for (int i = 0; i < 200000; i++)
    {
        now += STEP;
        stats_sample(now, true, 19000, now % 10700 < 3300 ? 3000000 : 0);
    }
    error = (double)rec.energy_uwh / (57.0 * 3300 / 10700 * 1000 / 3600 * 1e6) - 1;
    printf("energy of a pulsed load: error %.3f %%\n", error * 100);
    CHECK(error > -0.005 && error < 0.005);

    // Nothing is added for a gap, neither energy nor time: 1.5 s without samples (sensor or
    // flash erase), and a single sample that failed
    setup(4);
    start(STATS_START_POWER);
    stats_sample(now, true, 20000, 1800000);
    now += 1500000;
    stats_sample(now, true, 20000, 1800000);
    CHECK(rec.energy_uwh == 0 && energy_fj == 0 && rec.covered_s == 0 && covered_us == 0);
    stats_sample_missed();
    now += 2 * STEP;
    stats_sample(now, true, 20000, 1800000);
    CHECK(energy_fj == 0 && covered_us == 0);
    stats_sample(now += 20000, true, 20000, 1800000);      // 36 W, 20 ms: 200 uWh
    CHECK(rec.energy_uwh == 200 && covered_us == 20000);

    // Between two samples the power is taken as a straight line
    stats_sample(now += STEP, true, 20000, 0);
    rec.energy_uwh = 0;
    energy_fj = 0;
    stats_sample(now += 20000, true, 20000, 1800000);
    CHECK(rec.energy_uwh == 100);

    // Largest values of the sensor over the longest step: 524 W, 25 ms
    prev_nw = 32760ull * 15999511;
    stats_sample(now += STATS_MAX_STEP_US, true, 32760, 15999511);
    CHECK(rec.energy_uwh - 100 >= 3639 && rec.energy_uwh - 100 <= 3641);

    // Limits: it stops, it does not wrap
    rec.energy_uwh = STATS_MAX_MWH * 1000 - 5;
    rec.covered_s = UINT32_MAX - 1;
    run(10 * SECOND, true, 19000, 2000);
    IS("STAT_ENERGY", "STAT;ENERGY;999999999999;4294967295");

    // Kept across a restart as saved, STAT_CLEAR is saved within a minute
    setup(4);
    start(STATS_START_POWER);
    run(610 * SECOND, true, 18000, 2000);
    CHECK(stats_save_if_due(now));
    run(100 * SECOND, true, 18000, 2000);
    start(STATS_START_POWER);
    CHECK(rec.energy_uwh / 1000 == 6099 || rec.energy_uwh / 1000 == 6100);
    CHECK(rec.clear.min_mv == 18000 && rec.clear.max_ma == 2000 && since_start.min_mv == -1);
    run(10 * SECOND, true, 18000, 2000);
    IS("STAT_CLEAR", "STAT;OK;CLEAR");
    CHECK(!stats_save_if_due(now));
    run(50 * SECOND, false, 0, 0);
    CHECK(stats_save_if_due(now));
    start(STATS_START_POWER);
    CHECK(rec.energy_uwh < 1000 && rec.covered_s >= 49 && rec.covered_s <= 50 && rec.clear.min_mv == -1);
}

// When a save is due
static void test_save_times(void)
{
    setup(10);
    start(STATS_START_POWER);
    run(59 * SECOND, true, 19000, 1000);
    CHECK(!stats_save_if_due(now));
    run(2 * SECOND, true, 19000, 1000);
    CHECK(stats_save_if_due(now) && !stats_save_if_due(now));
    run(588 * SECOND, true, 19000, 1000);
    CHECK(!stats_save_if_due(now));
    run(3 * SECOND, true, 19000, 1000);
    CHECK(stats_save_if_due(now));
    // A sag: a minute after the last save, but not while it lasts
    run(30 * SECOND, true, 19000, 1000);
    run(STEP, true, 15000, 1000);
    run(29 * SECOND, true, 19000, 1000);
    CHECK(!stats_save_if_due(now));
    run(2 * SECOND, true, 19000, 1000);
    CHECK(stats_save_if_due(now));
    run(100 * SECOND, true, 19000, 1000);
    CHECK(!stats_save_if_due(now));
    run(STEP, true, 15000, 1000);
    CHECK(!stats_save_if_due(now));
    run(STEP, true, 19000, 1000);
    CHECK(stats_save_if_due(now));
    start(STATS_START_POWER);
    CHECK(rec.clear.sags == 2 && rec.clear.min_mv == 15000);

    // Whatever the voltage does and at whatever time: with half a second in every second in
    // which it may save, two saves are never more than 600 s apart
    for (int offset = 580; offset <= 600; offset++)
    {
        setup(10);
        start(STATS_START_POWER);
        run(61 * SECOND, true, 19000, 1000);
        CHECK(stats_save_if_due(now));
        uint64_t last = now;
        for (int s = 1; s <= 605; s++)
        {
            run(SECOND, true, s > offset ? 16000 : 19000, 1000);
            if (stats_save_if_due(now))
            {
                CHECK(now - last <= STATS_SAVE_S * SECOND - SECOND);
                CHECK(s <= 600);
                last = now;
                break;
            }
        }
        CHECK(last == now);
        uint32_t covered = rec.covered_s;
        start(STATS_START_POWER);
        CHECK(rec.covered_s == covered);
    }
}

static void test_load(void)
{
    // Server starts: nothing for 1 s, then current
    setup(5);
    start(STATS_START_POWER);
    run(SECOND, false, 0, 0);
    stats_power_command(true);
    IS("STAT_LOAD", "STAT;LOAD;on;waiting;-1;0");
    run(SECOND, true, 19000, 3);
    IS("STAT_LOAD", "STAT;LOAD;on;waiting;-1;1");
    run(90000, true, 19000, 800);
    IS("STAT_LOAD", "STAT;LOAD;on;waiting;-1;1");
    run(20000, true, 19000, 800);
    IS("STAT_LOAD", "STAT;LOAD;on;confirmed;800;1");
    run(10 * SECOND, true, 19000, 0);       // final
    IS("STAT_LOAD", "STAT;LOAD;on;confirmed;800;11");

    // Off: falls to zero
    stats_power_command(false);
    run(200000, false, 12000, 400);
    IS("STAT_LOAD", "STAT;LOAD;off;waiting;-1;0");
    run(110000, false, 300, 2);
    IS("STAT_LOAD", "STAT;LOAD;off;confirmed;2;0");
    // Off, and the current stays
    stats_power_command(true);
    run(200000, true, 19000, 800);
    stats_power_command(false);
    run(4900000, false, 19000, 700);
    IS("STAT_LOAD", "STAT;LOAD;off;waiting;-1;4");
    run(200000, false, 19000, 700);
    IS("STAT_LOAD", "STAT;LOAD;off;unconfirmed;700;5");
    // Off, small negative offset is zero, a large negative current is not
    stats_power_command(false);
    run(SECOND, false, 0, -2);
    IS("STAT_LOAD", "STAT;LOAD;off;confirmed;0;0");
    stats_power_command(false);
    run(SECOND, false, 0, -200);
    CHECK(load_result == LOAD_WAITING);

    // On, nothing connected: a charge of 40 ms, then nothing
    stats_power_command(true);
    run(40000, true, 19000, 5000);
    run(6 * SECOND, true, 19000, 1);
    IS("STAT_LOAD", "STAT;LOAD;on;unconfirmed;1;6");
    // Exactly at the floor counts, below does not
    stats_power_command(true);
    run(SECOND, true, 19000, 30);
    CHECK(load_result == LOAD_CONFIRMED);
    stats_power_command(true);
    run(6 * SECOND, true, 19000, 29);
    IS("STAT_LOAD", "STAT;LOAD;on;unconfirmed;29;5");

    // Two readings above the floor with nothing in between prove nothing
    stats_power_command(true);
    stats_sample(now += STEP, true, 19000, 35000);
    stats_sample(now += 150000, true, 19000, 35000);
    CHECK(load_result == LOAD_WAITING);
    run(90000, true, 19000, 35);
    CHECK(load_result == LOAD_WAITING);
    stats_sample_missed();                  // one failed sample is enough
    run(95000, true, 19000, 35);
    CHECK(load_result == LOAD_WAITING);
    run(15000, true, 19000, 35);
    CHECK(load_result == LOAD_CONFIRMED);

    // Sensor silent: unknown, also if it stopped on the way
    stats_power_command(true);
    stats_poll(now);
    now += 6 * SECOND;
    stats_poll(now);
    IS("STAT_LOAD", "STAT;LOAD;on;unknown;-1;6");
    stats_power_command(true);
    run(SECOND, true, 19000, 1);
    now += 5 * SECOND;
    stats_poll(now);
    IS("STAT_LOAD", "STAT;LOAD;on;unknown;-1;5");

    // Several commands between two samples: the last one counts
    stats_power_command(false);
    stats_power_command(true);
    stats_power_command(false);
    run(200000, false, 0, 0);
    IS("STAT_LOAD", "STAT;LOAD;off;confirmed;0;0");
    // 256 commands: the number of the last one is the same again, that is a lost event at
    // worst (it takes 2.5 s of flash writes in the interrupt), never a wrong state
    start(STATS_START_POWER);
    IS("STAT_LOAD", "STAT;LOAD;none;unknown;-1;-1");
}

// The sensor of the sampler: how long a register takes, and whether it answers
static uint64_t bus_time;
static bool bus_dead;
static int bus_reads, bus_samples;

bool sampler_read(uint8_t reg, uint16_t *value, uint64_t until_us)
{
    bus_reads++;
    if (bus_dead || now + bus_time > until_us)
    {
        now = now > until_us ? now : until_us;      // waits as long as it may
        return false;
    }
    now += bus_time;
    *value = reg == SAMPLER_REG_BUS ? (uint16_t)(19000 / 4 << 3 | 2) : 2048;
    return true;
}

void sampler_done(uint8_t seq, uint16_t bus_mv, int16_t current_raw)
{
    CHECK(seq == stats_power_seq() && bus_mv == 19000 && current_raw == 2048);
    bus_samples++;
}

static void test_sampler(void)
{
    // The sensor stops answering at any time before a reading: the reading is not late
    now = 100 * SECOND;
    for (uint64_t left = 1; left < 30000; left += 7)
    {
        bus_time = 470;
        bus_dead = false;
        now += 100000;
        sampler_reading_done(true);
        uint64_t reading = now + left, begin = now;
        bus_dead = true;
        bus_reads = 0;
        sampler_poll(now, reading);
        CHECK(now <= reading && (now == begin || now + SAMPLER_MARGIN_US <= reading));
        CHECK(now - begin <= SAMPLER_TIMEOUT_US && bus_reads == (left >= SAMPLER_TIME_US));
        CHECK(missed == (bus_reads > 0));
        missed = false;
        // Answers, but so slowly that only one register fits
        bus_dead = false;
        bus_time = 1500;
        now += 100000;
        reading = now + left;
        sampler_reading_done(true);
        sampler_poll(now, reading);
        CHECK(now <= reading);
        missed = false;
    }
    // A sensor that is well: 200 samples a second, up to the reading
    bus_time = 470;
    sampler_reading_done(true);
    bus_samples = 0;
    now += 100000;
    for (uint64_t reading = now + SECOND; now < reading; now += 1000)
    {
        sampler_poll(now, reading);
        CHECK(now <= reading);
    }
    CHECK(bus_samples >= 198 && bus_samples <= 201 && !missed);
    // Dead: two attempts, then none until a reading went through
    bus_dead = true;
    bus_reads = 0;
    for (int i = 0; i < 100; i++)
    {
        now += 5000;
        sampler_poll(now, now + SECOND);
    }
    CHECK(bus_reads == SAMPLER_ERRORS_MAX && missed);
    sampler_reading_done(false);
    now += 5000;
    sampler_poll(now, now + SECOND);
    CHECK(bus_reads == SAMPLER_ERRORS_MAX);
    bus_dead = false;
    sampler_reading_done(true);
    now += 5000;
    sampler_poll(now, now + SECOND);
    CHECK(bus_reads == SAMPLER_ERRORS_MAX + 2);
}

// Power is lost at every flash operation of a long row of saves: the state is the last
// one that was complete, or the one being written
static void test_save_power_loss(void)
{
    volatile int cuts = 0;
    for (volatile long cut = 0; cut < 300; cut++)
    {
        setup(1000 + (uint32_t)cut);
        // What was in these sectors before is not known: also random, also half blank
        if (cut % 3)
        {
            for (uint32_t i = 0; i < STATS_FLASH_SECTORS * UPD_SECTOR_SIZE / (uint32_t)(cut % 3); i++)
            {
                fake_flash[STATS_FLASH_OFFSET + i] = (uint8_t)(i * 31 + (i >> 5) + (uint32_t)cut);
            }
        }
        static volatile uint32_t done;
        done = 0;
        fake_cut_at = cut;
        if (setjmp(fake_power_loss) == 0)
        {
            start(STATS_START_POWER);
            done = 1;
            for (;;)
            {
                rec.energy_uwh = done * 1000;
                rec_save(now);
                done = done + 1;
            }
        }
        fake_cut_at = -1;
        cuts++;
        // done saves were complete. The next start reads the last or the one before the cut.
        start(STATS_START_POWER);
        uint32_t mwh = (uint32_t)(rec.energy_uwh / 1000);
        CHECK(done == 0 ? mwh == 0 : (mwh == done - 1 || mwh == done));
        CHECK(rec.starts == (done == 0 ? rec.starts : 2) && rec.starts <= 2 && rec.starts >= 1);
        // And saving goes on, also through the damaged place
        for (int i = 0; i < 80; i++)
        {
            rec.energy_uwh = 5000000 + (uint64_t)i;
            rec_save(now);
            record_t want = rec;
            clear_ram();
            CHECK(rec_load() && memcmp(&want, &rec, sizeof(rec)) == 0);
        }
        // Nothing outside its four sectors was written
        for (uint32_t i = 0; i < UPD_SECTOR_SIZE; i++)
        {
            if (fake_flash[STATS_FLASH_OFFSET - UPD_SECTOR_SIZE + i] != 0xff ||
                fake_flash[STATS_FLASH_OFFSET + STATS_FLASH_SECTORS * UPD_SECTOR_SIZE + i] != 0xff)
            {
                CHECK(!"written outside");
                break;
            }
        }
        CHECK(memcmp(fake_flash + UPD_APP_OFFSET, img_a, IMG_SIZE) == 0);
    }
    printf("power loss while saving: %d points\n", cuts);

    // A place that does not take the data: the next one is used, and it is not tried for ever
    setup(6);
    start(STATS_START_POWER);
    fake_fail_at = fake_ops;
    long ops = fake_ops;
    rec.energy_uwh = 777;
    rec_save(now);
    CHECK(fake_ops - ops == 2);
    clear_ram();
    rec.energy_uwh = 0;
    CHECK(rec_load() && rec.energy_uwh == 777);

    // Damaged places are stepped over without writing to them
    memset(fake_flash + rec_offset(rec_pos + 1), 0, 5 * REC_SIZE);
    ops = fake_ops;
    rec_save(now);
    CHECK(fake_ops - ops == 1);
    clear_ram();
    CHECK(rec_load() && rec.energy_uwh == 777);
    rec.energy_uwh = 778;
    rec_save(now);

    // The number of the records wraps
    memset(fake_flash + STATS_FLASH_OFFSET, 0xff, STATS_FLASH_SECTORS * UPD_SECTOR_SIZE);
    rec.seq = UINT32_MAX - 1;
    for (int i = 0; i < 2 * REC_COUNT; i++)
    {
        rec.energy_uwh = 100000 + (uint64_t)i;
        rec_save(now);
        clear_ram();
        CHECK(rec_load() && rec.energy_uwh == 100000 + (uint64_t)i);
        CHECK(rec.seq == UINT32_MAX + (uint32_t)i);
    }
    rec.energy_uwh = 777;
    rec_save(now);
    rec.energy_uwh = 778;
    rec_save(now);

    // One flipped bit in the newest record: the one before is used
    fake_flash[rec_offset(rec_pos) + 40] ^= 4;
    CHECK(rec_load() && rec.energy_uwh == 777);
}

// Saves, erases and flash operations of a year with one step a second. "sag_every": a sag
// every so many seconds, "start_every": a power loss every so many seconds.
static void year(const char *name, uint32_t sag_every, uint32_t start_every, long max_saves)
{
    long saves = 0, erases = 0;
    setup(7);
    start(STATS_START_POWER);
    run(2 * SECOND, true, 19000, 1000);
    long first_ops = fake_ops;
    uint8_t settings[UPD_SECTOR_SIZE];
    memcpy(settings, fake_flash + 512 * 1024, sizeof(settings));
    for (uint32_t s = 1; s <= 365 * 86400; s++)
    {
        now += SECOND;
        stats_sample(now, true, sag_every && s % sag_every == 0 ? 15000 : 19000, 1000000);
        if (stats_save_if_due(now))
        {
            saves++;
            erases += rec_pos % REC_PER_SECTOR == 0;
        }
        if (start_every && s % start_every == 0)
        {
            start(STATS_START_POWER);
            saves++;
            erases += rec_pos % REC_PER_SECTOR == 0;
        }
    }
    CHECK(fake_ops - first_ops == saves + erases);
    CHECK(saves <= max_saves && erases <= saves / REC_PER_SECTOR + 1);
    CHECK(memcmp(settings, fake_flash + 512 * 1024, sizeof(settings)) == 0);
    printf("a year, %s: %ld saves, %ld erases, in ten years %.0f erases of each sector\n", name, saves, erases,
           erases * 10.0 / STATS_FLASH_SECTORS);
}

static void test_budget(void)
{
    year("nothing happens", 0, 0, 53452);
    year("a sag every 3 s", 3, 0, 525601);
    year("a power loss every hour", 0, 3600, 9 * 8760);
}

// ---- Installs -------------------------------------------------------------------

// A firmware without the reports starts: reports, clears the marker, knows nothing of the rest
static void start_old(void)
{
    if (upd_marker_pending())
    {
        upd_marker_clear();
    }
}

static void install(const uint8_t *img)
{
    stage(img);
    start_calls = 0;
    upd_apply();
    CHECK(start_calls == 1 && memcmp(fake_flash + UPD_APP_OFFSET, img, IMG_SIZE) == 0);
}

// By a firmware with the reports: it saves first
static void save_and_install(const uint8_t *img)
{
    stage(img);
    stats_before_apply(now);
    install(img);
}

static void hand_flash(const uint8_t *img)
{
    memcpy(fake_flash + UPD_APP_OFFSET, img, IMG_SIZE);
    memset(fake_flash + UPD_MARK_OFFSET, 0xff, UPD_SECTOR_SIZE);
    memset(fake_flash + UPD_STAGE_OFFSET, 0xff, UPD_SECTOR_SIZE);
}

static void test_last_install(void)
{
    // In place, from a firmware without the reports
    setup(8);
    install(img_b);
    start(STATS_START_JUMP);
    IS("UPD_LAST", "STAT;UPD_LAST;jump;0");
    IS("STAT_START;0", "STAT;START;0;1;jump;-1");
    // Still said after power cycles, and after a transfer that is not applied
    CHECK(upd_boot_prepare());
    start(STATS_START_POWER);
    stage(img_c);
    CHECK(upd_boot_prepare());
    start(STATS_START_POWER);
    IS("UPD_LAST", "STAT;UPD_LAST;jump;0");

    // In place, from one with them: the time before is known to the second, nothing is lost
    run(1000 * SECOND + 500000, true, 18000, 1000);
    uint64_t uwh = rec.energy_uwh;
    CHECK(uwh > 5000000);
    save_and_install(img_c);
    start(STATS_START_JUMP);
    IS("UPD_LAST", "STAT;UPD_LAST;jump;0");
    IS("STAT_START;0", "STAT;START;0;4;jump;1000");
    CHECK(rec.energy_uwh == uwh);
    // The same image again
    now += 50 * SECOND;
    save_and_install(img_c);
    start(STATS_START_JUMP);
    IS("STAT_START;0", "STAT;START;0;5;jump;50");

    // To one without them, which runs for a while and loses power, and back to the same as before
    now += 70 * SECOND;
    save_and_install(img_a);
    uint8_t before[STATS_FLASH_SECTORS * UPD_SECTOR_SIZE];
    memcpy(before, fake_flash + STATS_FLASH_OFFSET, sizeof(before));
    start_old();
    CHECK(upd_boot_prepare());
    start_old();
    install(img_c);
    CHECK(memcmp(before, fake_flash + STATS_FLASH_OFFSET, sizeof(before)) == 0);
    start(STATS_START_JUMP);
    IS("UPD_LAST", "STAT;UPD_LAST;jump;0");
    IS("STAT_START;0", "STAT;START;0;6;jump;-1");      // how long that one ran is not known
    IS("STAT_START;1", "STAT;START;1;5;jump;50");
    CHECK(rec.energy_uwh == uwh);

    // By hand: another firmware, then the same one again
    hand_flash(img_b);
    start(STATS_START_WATCHDOG);
    IS("UPD_LAST", "STAT;UPD_LAST;none;0");
    IS("STAT_START;0", "STAT;START;0;7;watchdog;-1");
    now += 60 * SECOND;
    save_and_install(img_b);
    start(STATS_START_JUMP);
    IS("UPD_LAST", "STAT;UPD_LAST;jump;0");
    hand_flash(img_b);
    start(STATS_START_WATCHDOG);
    IS("UPD_LAST", "STAT;UPD_LAST;none;0");
    start(STATS_START_POWER);
    IS("UPD_LAST", "STAT;UPD_LAST;none;0");

    // The same image by hand: the time before is not known, at this start only. Marker and
    // staging area were blank already, or not.
    for (int i = 0; i < 2; i++)
    {
        now += 70 * SECOND;
        CHECK(stats_save_if_due(now));
        hand_flash(img_b);
        start(STATS_START_WATCHDOG);
        CHECK(rec.kind[0] == STATS_START_WATCHDOG && rec.ran_s[0] == -1);
        now += 70 * SECOND;
        CHECK(stats_save_if_due(now));
        start(STATS_START_POWER);
        CHECK(rec.ran_s[0] == 70);
        if (i == 0)
        {
            // An update in between, and the USB boot mode left by a power cut
            save_and_install(img_b);
            start(STATS_START_JUMP);
            hand_flash(img_b);
            start(STATS_START_POWER);
            CHECK(rec.ran_s[0] == -1);
        }
    }

    // Another firmware by hand, and a transfer before this firmware first runs
    save_and_install(img_c);
    start(STATS_START_JUMP);
    hand_flash(img_b);
    stage(img_c);
    start(STATS_START_WATCHDOG);
    IS("UPD_LAST", "STAT;UPD_LAST;none;0");

    // Installed, but the new firmware needed three starts until it got to its report
    stage(img_c);
    upd_marker_set();
    CHECK(upd_boot_prepare() && upd_boot_prepare() && upd_boot_prepare());
    start(STATS_START_POWER);
    IS("UPD_LAST", "STAT;UPD_LAST;finished;3");

    // Power lost after the report and before the marker is cleared
    stage(img_a);
    upd_marker_set();
    CHECK(upd_boot_prepare());
    fake_cut_at = fake_ops;
    fake_cut_keeps = true;
    if (setjmp(fake_power_loss) == 0)
    {
        start(STATS_START_POWER);
        CHECK(!"no flash operation");
    }
    fake_cut_at = -1;
    fake_cut_keeps = false;
    CHECK(upd_boot_prepare());
    start(STATS_START_POWER);
    IS("UPD_LAST", "STAT;UPD_LAST;finished;2");

    // The staged image went bad after UPD_APPLY: the old firmware starts, once with this
    // to say. Also if the bad image is the one that runs.
    const uint8_t *imgs[] = { img_b, img_a };
    for (int i = 0; i < 2; i++)
    {
        stage(imgs[i]);
        upd_marker_set();
        fake_flash[UPD_STAGE_OFFSET + 4000] ^= 1;
        CHECK(upd_boot_prepare() && memcmp(fake_flash + UPD_APP_OFFSET, img_a, IMG_SIZE) == 0);
        start(STATS_START_POWER);
        IS("UPD_LAST", "STAT;UPD_LAST;failed;0");
        CHECK(upd_boot_prepare() && !upd_marker_pending());
        start(STATS_START_POWER);
        IS("UPD_LAST", "STAT;UPD_LAST;failed;0");
    }
    install(img_b);
    start(STATS_START_JUMP);
    IS("UPD_LAST", "STAT;UPD_LAST;jump;0");
}

static void base64(const uint8_t *data, int len, char *out)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < len; i += 3)
    {
        uint32_t v = (uint32_t)data[i] << 16 | (uint32_t)(i + 1 < len ? data[i + 1] : 0) << 8 | (i + 2 < len ? data[i + 2] : 0);
        *out++ = tab[v >> 18];
        *out++ = tab[(v >> 12) & 63];
        *out++ = i + 1 < len ? tab[(v >> 6) & 63] : '=';
        *out++ = i + 2 < len ? tab[v & 63] : '=';
    }
    *out = '\0';
}

static void upd_line(const char *line)
{
    for (const char *s = line; *s; s++)
    {
        upd_rx_char(*s);
    }
    upd_rx_char('\n');
    upd_poll(1000);
}

// The image over the UART, up to UPD;OK;VERIFIED
static void send_image(const uint8_t *img)
{
    char line[300];
    snprintf(line, sizeof(line), "UPD_BEGIN;%d;%08x", IMG_SIZE, upd_crc32(0, img, IMG_SIZE));
    upd_line(line);
    for (int offs = 0; offs < IMG_SIZE; offs += UPD_CHUNK_SIZE)
    {
        int n = snprintf(line, sizeof(line), "UPD_DATA;%d;", offs);
        base64(img + offs, IMG_SIZE - offs < UPD_CHUNK_SIZE ? IMG_SIZE - offs : UPD_CHUNK_SIZE, line + n);
        upd_line(line);
    }
    upd_line("UPD_END");
    CHECK(upd_active());
}

// Power is lost at every flash operation from UPD_APPLY on, in the order the KVM sees it:
//   save, "APPLYING" on the wire, marker, install, start, EXTVER on the wire, marker
//   cleared, save
// In all variants: log in the middle and at the end of a sector, with and without the
// operation taking effect in part.
static void test_last_install_power_loss(void)
{
    volatile int in_save = 0, in_install = 0, in_clear = 0, in_start_save = 0;
    for (volatile int variant = 0; variant < 4; variant++)
    {
        for (volatile long cut = 0; ; cut++)
        {
            setup(3000 + (uint32_t)cut);
            hand_flash(img_a);
            start(STATS_START_WATCHDOG);
            // The save before the install, or the first of the new firmware, begins a sector
            int fill = variant & 1 ? 30 - (int)(cut & 1) : 3;
            for (int i = 0; i < fill; i++)
            {
                rec_save(now);
            }
            send_image(img_b);
            acked = false;
            reports = 0;
            fake_cut_keeps = variant & 2;
            fake_cut_at = fake_ops + cut;
            volatile bool lost = true;
            volatile long first = fake_ops;
            if (setjmp(fake_power_loss) == 0)
            {
                now += 100 * SECOND;
                upd_line("UPD_APPLY");
                start(STATS_START_JUMP);
                lost = false;
            }
            fake_cut_at = -1;
            fake_cut_keeps = false;
            long at = first + cut;          // the operation that was cut
            CHECK(!acked || ops_at_ack - first <= 4);
            if (!lost)
            {
                IS("UPD_LAST", "STAT;UPD_LAST;jump;0");
                IS("STAT_START;0", "STAT;START;0;2;jump;100");
                // As without the reports: marker (blank here), 3 sectors, 36 pages. Then nothing but the
                // operation that clears the marker.
                CHECK(acked && reports == 1 && ops_at_report - ops_at_ack == 1 + 3 + 36);
                CHECK(fake_ops - ops_at_report >= 2);
                break;
            }
            CHECK(upd_boot_prepare());
            bool is_new = memcmp(fake_flash + UPD_APP_OFFSET, img_b, IMG_SIZE) == 0;
            CHECK(is_new || memcmp(fake_flash + UPD_APP_OFFSET, img_a, IMG_SIZE) == 0);
            bool pending = upd_marker_pending();
            int seen = reports;
            long reported_at = ops_at_report;
            start(STATS_START_POWER);
            CHECK(reports - seen == pending);
            if (!acked)
            {
                // In the save: the KVM got no acknowledgement, and nothing happened
                CHECK(!is_new && !pending);
                IS("UPD_LAST", "STAT;UPD_LAST;none;0");
                CHECK(rec.starts == 2 && (rec.ran_s[0] == 100 || rec.ran_s[0] == 0));
                in_save++;
            }
            else if (at < ops_at_ack + 1 && !is_new)
            {
                // The marker itself: the old firmware runs
                IS("UPD_LAST", "STAT;UPD_LAST;none;0");
                CHECK(rec.starts == 2 && rec.ran_s[0] == 100 && !pending);
            }
            else if (seen == 0)
            {
                // Installing
                IS("UPD_LAST", "STAT;UPD_LAST;finished;1");
                CHECK(is_new && pending && rec.starts == 2 && rec.ran_s[0] == 100);
                in_install++;
            }
            else if (at == reported_at)
            {
                // Clearing the marker: either it counts, then all is reported once more, or
                // it does not, then the marker tells what was not saved
                IS("UPD_LAST", pending ? "STAT;UPD_LAST;finished;1" : "STAT;UPD_LAST;jump;0");
                CHECK(is_new && rec.starts == 2 && rec.ran_s[0] == 100);
                in_clear++;
            }
            else
            {
                // The first save. The install is over: no trial start is used up.
                CHECK(is_new && !pending);
                IS("UPD_LAST", "STAT;UPD_LAST;jump;0");
                CHECK((rec.starts == 2 && rec.ran_s[0] == 100) || (rec.starts == 3 && rec.ran_s[0] == 0));
                in_start_save++;
            }
            // It stays like this
            char last[64];
            snprintf(last, sizeof(last), "%s", cmd("UPD_LAST"));
            CHECK(upd_boot_prepare());
            start(STATS_START_POWER);
            IS("UPD_LAST", last);
        }
    }
    printf("power loss from UPD_APPLY to the first save: %d in the save before, %d installing, %d clearing the marker, %d in the first save\n",
           in_save, in_install, in_clear, in_start_save);
    CHECK(in_save >= 4 && in_install > 100 && in_clear == 4 && in_start_save >= 4);

    // Power lost in the first save of every start, for ever: the firmware reported once and
    // is started every time. Also after an install that the first stage finished.
    for (volatile int finished = 0; finished < 2; finished++)
    {
        setup(9000);
        start(STATS_START_POWER);
        stage(img_b);
        reports = 0;
        if (finished)
        {
            upd_marker_set();
        }
        else
        {
            save_and_install(img_b);
        }
        for (volatile int i = 0; i < 4 * UPD_TRIAL_MAX; i++)
        {
            if (finished || i > 0)
            {
                CHECK(upd_boot_prepare());
            }
            fake_cut_at = fake_ops + (upd_marker_pending() ? 1 : 0);
            if (setjmp(fake_power_loss) == 0)
            {
                start(finished || i > 0 ? STATS_START_POWER : STATS_START_JUMP);
                CHECK(!"no save");
            }
            fake_cut_at = -1;
        }
        CHECK(reports == 1 && upd_boot_prepare());
        start(STATS_START_POWER);
        IS("UPD_LAST", finished ? "STAT;UPD_LAST;finished;1" : "STAT;UPD_LAST;jump;0");
    }

    // With the reports, without, then the first again and power lost before its first save: the
    // time in the record is not that of the run before
    setup(9001);
    start(STATS_START_POWER);
    now += 80 * SECOND;
    save_and_install(img_b);
    start_old();
    install(img_a);
    fake_cut_at = fake_ops + 1;
    fake_cut_keeps = true;
    if (setjmp(fake_power_loss) == 0)
    {
        start(STATS_START_JUMP);
    }
    fake_cut_at = -1;
    fake_cut_keeps = false;
    CHECK(upd_boot_prepare());
    start(STATS_START_POWER);
    CHECK(rec.ran_s[0] == -1);
}

// The settings of the board: nothing of the reports touches them, and an update of any size leaves the counters alone
static void test_other_data(void)
{
    setup(9);
    flash_store_init();
    set_restore_mode(RESTORE_MODE_LAST_STATE);
    set_power_state(POWER_ON);
    uint8_t settings[UPD_SECTOR_SIZE];
    memcpy(settings, fake_flash + 512 * 1024, sizeof(settings));
    start(STATS_START_POWER);
    for (int i = 0; i < 300; i++)
    {
        rec_save(now);
    }
    CHECK(memcmp(settings, fake_flash + 512 * 1024, sizeof(settings)) == 0);
    flash_store_init();
    CHECK(get_power_state() == POWER_ON && get_restore_mode() == RESTORE_MODE_LAST_STATE);
    record_t want = rec;
    for (int i = 0; i < 40; i++)
    {
        set_power_state(i & 1);
    }
    CHECK(rec_load() && memcmp(&want, &rec, sizeof(rec)) == 0);
    // The staging area ends where the counters begin, all inside the first megabyte
    CHECK(UPD_STAGE_OFFSET + UPD_APP_SIZE <= STATS_FLASH_OFFSET);
    CHECK(STATS_FLASH_OFFSET + STATS_FLASH_SECTORS * UPD_SECTOR_SIZE <= 1024 * 1024);
}

// test_stats [budget]: everything but the write budget, or only that
int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "budget") == 0)
    {
        test_budget();
        printf("%d checks, %d failed\n", checks, failures);
        return failures ? 1 : 0;
    }
    test_commands();
    test_starts();
    test_sags();
    test_energy();
    test_save_times();
    test_load();
    test_sampler();
    test_save_power_loss();
    test_last_install();
    test_last_install_power_loss();
    test_other_data();
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
