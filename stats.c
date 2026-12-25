#include "stats.h"
#include "update_image.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

// ---- Stored state ----------------------------------------------------------------
//
// A log of whole records over four sectors: the valid record with the highest number
// is the state (the numbers may wrap). A sector is erased when the log enters it, the newest record is in the
// sector before then, so a power cut at any moment leaves the last or the one before.

#define REC_MAGIC       0x31534344      // "DCS1"
#define REC_SIZE        128
#define REC_PER_SECTOR  (UPD_SECTOR_SIZE / REC_SIZE)
#define REC_COUNT       (STATS_FLASH_SECTORS * REC_PER_SECTOR)

typedef struct {
    int32_t min_mv;                     // -1: nothing sampled yet
    int32_t max_mv;
    int32_t max_ma;
    uint32_t sags;
} range_t;

enum { LAST_NONE, LAST_JUMP, LAST_FINISHED, LAST_FAILED };

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t image_crc;                 // firmware that wrote this, from its update header
    uint32_t next_crc;                  // saved for the install of this image, else 0
    uint32_t starts;
    uint32_t power_starts;
    uint32_t uptime_s;                  // of the run that wrote this
    uint32_t covered_s;                 // time the energy covers
    uint64_t energy_uwh;
    range_t clear;
    int32_t ran_s[STATS_STARTS_KEPT];   // start history, newest first
    uint8_t kind[STATS_STARTS_KEPT];
    uint32_t last_crc;                  // the image last_how is about
    uint8_t last_how;
    uint8_t last_starts;
    uint8_t hand_flashed;               // marker and staging area were as a hand flash leaves them
    uint8_t reserved[21];
    uint32_t crc;
} record_t;

_Static_assert(sizeof(record_t) == REC_SIZE, "record size");
_Static_assert(STATS_FLASH_OFFSET >= UPD_STAGE_OFFSET + UPD_APP_SIZE, "stored state overlaps the staging area");

static record_t rec;
static int rec_pos;                     // where the newest record is
static uint64_t start_us;
static uint64_t saved_us;
static bool saved_early;                // the first regular save of this run was done
static bool dirty;                      // something worth an early save

static uint32_t rec_offset(int pos)
{
    return STATS_FLASH_OFFSET + (uint32_t)pos * REC_SIZE;
}

static bool rec_load(void)
{
    bool found = false;

    rec_pos = REC_COUNT - 1;            // nothing stored: begin with the first sector
    for (int pos = 0; pos < REC_COUNT; pos++)
    {
        record_t r;
        memcpy(&r, upd_flash_ptr(rec_offset(pos)), sizeof(r));
        if (r.magic != REC_MAGIC || (found && (int32_t)(r.seq - rec.seq) <= 0) ||
            upd_crc32(0, (const uint8_t *)&r, offsetof(record_t, crc)) != r.crc)
        {
            continue;
        }
        rec = r;
        rec_pos = pos;
        found = true;
    }
    return found;
}

static bool rec_blank(int pos)
{
    const uint8_t *p = upd_flash_ptr(rec_offset(pos));
    for (int i = 0; i < REC_SIZE; i++)
    {
        if (p[i] != 0xff)
        {
            return false;
        }
    }
    return true;
}

static void rec_save(uint64_t now_us)
{
    uint8_t page[UPD_PAGE_SIZE];
    int programs = 0;

    rec.magic = REC_MAGIC;
    rec.seq++;
    rec.uptime_s = (uint32_t)((now_us - start_us) / 1000000);
    rec.crc = upd_crc32(0, (const uint8_t *)&rec, offsetof(record_t, crc));

    // A record that was cut off by a power loss is skipped. A write that does not read
    // back is tried in the next places, but not for ever.
    for (int i = 0; i < REC_COUNT && programs < 3; i++)
    {
        rec_pos = (rec_pos + 1) % REC_COUNT;
        uint32_t offs = rec_offset(rec_pos);
        if (rec_pos % REC_PER_SECTOR == 0)
        {
            upd_flash_erase(offs);
        }
        else if (!rec_blank(rec_pos))
        {
            continue;
        }
        // The other half of the page is programmed with 0xff, that leaves it as it is
        memset(page, 0xff, sizeof(page));
        memcpy(page + offs % UPD_PAGE_SIZE, &rec, sizeof(rec));
        upd_flash_program(offs & ~(uint32_t)(UPD_PAGE_SIZE - 1), page);
        programs++;
        if (memcmp(upd_flash_ptr(offs), &rec, sizeof(rec)) == 0)
        {
            break;
        }
    }
    saved_us = now_us;
    dirty = false;
}

// ---- Start: history and how the firmware was installed ----------------------------

// Byte of the marker sector in which the first stage clears one bit for every start of
// a firmware that did not report yet (MARK_TRIALS in update_image.c). The marker itself
// is in front of it.
#define MARK_TRIALS_OFFSET  32

// Ends the install, as upd_marker_clear() with one program of the same page. The count of
// the first stage is left as it is: so it is still known how the install ended if power is
// lost before that is saved. Every firmware takes a marker without its magic for none.
static void marker_clear(void)
{
    uint8_t page[UPD_PAGE_SIZE];
    memset(page, 0xff, sizeof(page));
    memset(page, 0, MARK_TRIALS_OFFSET);
    upd_flash_program(UPD_MARK_OFFSET, page);
}

static uint32_t image_crc_at(uint32_t offs)
{
    uint32_t crc;
    memcpy(&crc, upd_flash_ptr(offs) + 12, sizeof(crc));
    return crc;
}

static bool is_blank(uint32_t offs, uint32_t len)
{
    const uint8_t *p = upd_flash_ptr(offs);
    while (len--)
    {
        if (*p++ != 0xff)
        {
            return false;
        }
    }
    return true;
}

static void inc_u32(uint32_t *value)
{
    if (*value != UINT32_MAX)
    {
        (*value)++;
    }
}

static void range_reset(range_t *r)
{
    r->min_mv = -1;
    r->max_mv = -1;
    r->max_ma = -1;
    r->sags = 0;
}

static bool is_hand_flashed(void)
{
    return is_blank(UPD_MARK_OFFSET, UPD_PAGE_SIZE) && is_blank(UPD_STAGE_OFFSET, UPD_HEADER_SIZE);
}

// "installed": the marker was pending at this start, it is cleared by now
static void find_last_install(bool installed, stats_start_t kind, uint32_t running)
{
    uint8_t trials = upd_flash_ptr(UPD_MARK_OFFSET)[MARK_TRIALS_OFFSET];
    bool is_staged = memcmp(upd_flash_ptr(UPD_APP_OFFSET), upd_flash_ptr(UPD_STAGE_OFFSET), UPD_HEADER_SIZE) == 0;
    int starts = 0;

    for (int i = 0; i < 8; i++)
    {
        starts += !((trials >> i) & 1);
    }
    if (installed && (!is_staged || (starts == 0 && kind != STATS_START_JUMP)))
    {
        // The first stage counts every start of an installed image. Without a count and
        // without a jump it refused the staged image and started what was there.
        rec.last_how = LAST_FAILED;
        rec.last_starts = 0;
    }
    else if (installed || (is_staged && (rec.next_crc == running || rec.last_crc != running) &&
                           !is_blank(UPD_MARK_OFFSET, MARK_TRIALS_OFFSET)))
    {
        // Now, or at the start before, which lost power before this was saved
        rec.last_how = starts > 0 ? LAST_FINISHED : LAST_JUMP;
        rec.last_starts = (uint8_t)starts;
    }
    else if (rec.last_crc != running || is_hand_flashed())
    {
        rec.last_how = LAST_NONE;
        rec.last_starts = 0;
    }
    rec.last_crc = running;
}

// ---- Samples ----------------------------------------------------------------------

#define FJ_PER_UWH  3600000000000ull    // 1 uWh = 3.6 mJ; nW * us = fJ

static range_t since_start;
static uint64_t energy_fj;              // less than 1 uWh, not in the record yet
static uint32_t covered_us;             // less than 1 s

static bool have_prev;
static bool missed;                     // a sample is missing since prev_us
static uint64_t prev_us;
static uint64_t prev_nw;
static bool prev_on;
static uint8_t prev_seq;

// The usual voltage and the sag that lasts
static bool supply_seen;                // 3 V or more with the output on since supply_us
static uint64_t supply_us;
static bool settled;
static int64_t usual;                   // mV * 65536
static bool in_sag;
static bool is_high;
static bool is_back;                     // in a sag: 90 % or more again
static uint64_t level_us;               // like this since

// Power command and what the current did after it
enum { LOAD_UNKNOWN, LOAD_WAITING, LOAD_CONFIRMED, LOAD_UNCONFIRMED };
static volatile uint8_t cmd_seq;        // written by the interrupt
static volatile bool cmd_on;
static uint8_t load_seq;                // last command seen by the main loop
static bool load_any;
static bool load_on;
static uint8_t load_result;
static int32_t load_ma;
static uint64_t load_us;
static bool load_streak;
static uint64_t load_streak_us;
static bool load_sampled;
static uint64_t load_sample_us;
static int32_t load_sample_ma;

void stats_power_command(bool on)
{
    cmd_on = on;
    cmd_seq++;
}

uint8_t stats_power_seq(void)
{
    return cmd_seq;
}

static void load_update(uint64_t now_us)
{
    uint8_t seq = cmd_seq;
    if (seq != load_seq)
    {
        load_seq = seq;
        load_any = true;
        load_on = cmd_on;
        load_result = LOAD_WAITING;
        load_ma = -1;
        load_us = now_us;
        load_streak = false;
        load_sampled = false;
    }
    if (load_result == LOAD_WAITING && now_us - load_us >= STATS_LOAD_WINDOW_US)
    {
        // Without a reading at the end nothing can be said
        bool known = load_sampled && now_us - load_sample_us <= STATS_SETTLE_US;
        load_result = known ? LOAD_UNCONFIRMED : LOAD_UNKNOWN;
        load_ma = known ? load_sample_ma : -1;
    }
}

static void load_sample(uint64_t now_us, int32_t ua, bool gap)
{
    if (load_result != LOAD_WAITING)
    {
        return;
    }
    load_sampled = true;
    load_sample_us = now_us;
    load_sample_ma = ua < 0 ? 0 : ua / 1000;

    bool good = load_on ? ua >= STATS_FLOOR_UA : (ua < STATS_FLOOR_UA && ua > -STATS_FLOOR_UA);
    if (!good)
    {
        load_streak = false;
        return;
    }
    if (!load_streak || gap)
    {
        load_streak = true;
        load_streak_us = now_us;
    }
    if (now_us - load_streak_us >= STATS_LOAD_HOLD_US)
    {
        load_result = LOAD_CONFIRMED;
        load_ma = load_sample_ma;
    }
}

static void range_voltage(range_t *r, int32_t mv)
{
    if (r->min_mv < 0 || mv < r->min_mv)
    {
        r->min_mv = mv;
    }
    if (mv > r->max_mv)
    {
        r->max_mv = mv;
    }
}

static void range_current(range_t *r, int32_t ma)
{
    if (ma > r->max_ma)
    {
        r->max_ma = ma;
    }
}

static void voltage_unsettle(void)
{
    supply_seen = false;
    settled = false;
    in_sag = false;
    is_high = false;
}

static void voltage_new_level(uint64_t now_us, int32_t mv)
{
    if (mv < STATS_MIN_SUPPLY_MV)
    {
        voltage_unsettle();             // no supply: begin again when it is back
        return;
    }
    usual = (int64_t)mv << 16;
    in_sag = false;
    is_high = false;
    level_us = now_us;
}

static void voltage_average(int32_t mv, uint64_t dt_us, int64_t time_constant)
{
    int64_t dt = dt_us > (uint64_t)time_constant ? time_constant : (int64_t)dt_us;
    usual += (((int64_t)mv << 16) - usual) * dt / time_constant;
}

static void voltage_sample(uint64_t now_us, uint64_t dt_us, int32_t mv)
{
    if (!settled)
    {
        if (mv < STATS_MIN_SUPPLY_MV)
        {
            supply_seen = false;
            return;
        }
        if (!supply_seen)
        {
            supply_seen = true;
            supply_us = now_us;
            usual = (int64_t)mv << 16;
        }
        voltage_average(mv, dt_us, STATS_SETTLE_US / 10);
        if (now_us - supply_us < STATS_SETTLE_US)
        {
            return;
        }
        settled = true;
    }

    range_voltage(&since_start, mv);
    range_voltage(&rec.clear, mv);

    int64_t level = ((int64_t)mv << 16) * 100;
    if (in_sag)
    {
        if (level >= usual * STATS_SAG_END_PCT)
        {
            in_sag = false;
        }
        else if (is_back != (level >= usual * STATS_SAG_PCT))
        {
            is_back = !is_back;
            level_us = now_us;
        }
        else if (now_us - level_us >= STATS_LEVEL_US)
        {
            if (is_back)
            {
                in_sag = false;         // back, only not up to 95 %
            }
            else
            {
                voltage_new_level(now_us, mv);
            }
        }
        return;                         // the average stands still
    }
    if (level < usual * STATS_SAG_PCT)
    {
        in_sag = true;
        is_back = false;
        is_high = false;
        level_us = now_us;
        inc_u32(&since_start.sags);
        inc_u32(&rec.clear.sags);
        dirty = true;
        return;
    }
    if (level > usual * STATS_HIGH_PCT)
    {
        if (!is_high)
        {
            is_high = true;
            level_us = now_us;
        }
        else if (now_us - level_us >= STATS_LEVEL_US)
        {
            voltage_new_level(now_us, mv);
            return;
        }
    }
    else
    {
        is_high = false;
    }
    voltage_average(mv, dt_us, STATS_AVERAGE_US);
}

static void energy_add(uint64_t nw, uint64_t dt_us)
{
    covered_us += (uint32_t)dt_us;
    while (covered_us >= 1000000)
    {
        covered_us -= 1000000;
        inc_u32(&rec.covered_s);
    }
    // At most 32 V * 16 A = 5.2e11 nW and 25 ms: fits
    energy_fj += (prev_nw + nw) / 2 * dt_us;
    if (energy_fj >= FJ_PER_UWH)
    {
        rec.energy_uwh += energy_fj / FJ_PER_UWH;
        energy_fj %= FJ_PER_UWH;
        if (rec.energy_uwh > STATS_MAX_MWH * 1000)
        {
            rec.energy_uwh = STATS_MAX_MWH * 1000;
        }
    }
}

void stats_sample_missed(void)
{
    missed = true;
}

void stats_sample(uint64_t now_us, bool out_on, int32_t mv, int32_t ua)
{
    uint64_t dt = have_prev ? now_us - prev_us : 0;
    bool gap = !have_prev || missed || dt > STATS_MAX_STEP_US;

    load_update(now_us);
    load_sample(now_us, ua, gap);

    uint64_t nw = out_on && mv > 0 && ua > 0 ? (uint64_t)mv * (uint64_t)ua : 0;
    if (!gap)
    {
        energy_add(nw, dt);
    }

    // The output was switched since the last sample, also if it was off and on again
    uint8_t seq = load_seq;
    bool switched = out_on != prev_on || (seq != prev_seq && (!load_on || (uint8_t)(seq - prev_seq) > 1));
    if (!have_prev || switched || dt > STATS_MAX_GAP_US)
    {
        voltage_unsettle();
    }
    else if (gap)
    {
        // Whatever has to last without a break begins again
        supply_seen = false;
        level_us = now_us;
    }
    if (out_on)
    {
        int32_t ma = ua < 0 ? 0 : ua / 1000;
        range_current(&since_start, ma);
        range_current(&rec.clear, ma);
        voltage_sample(now_us, gap ? 0 : dt, mv);
    }

    have_prev = true;
    missed = false;
    prev_us = now_us;
    prev_nw = nw;
    prev_on = out_on;
    prev_seq = seq;
}

// ---- Saves --------------------------------------------------------------------------

// The time in the record is that of the run before, unless that cannot be known: a flash
// by hand, or a firmware that does not save ran in between
static int32_t run_before(bool installed, stats_start_t kind, uint32_t running)
{
    // The firmware does not use the watchdog, the USB boot mode ends with it
    bool by_hand = is_hand_flashed() && (kind == STATS_START_WATCHDOG || !rec.hand_flashed);
    bool known;

    if (rec.next_crc == running)
    {
        known = true;               // saved for the install of this firmware
    }
    else if (installed && rec.last_how != LAST_FAILED)
    {
        known = false;              // installed by a firmware that does not save
    }
    else
    {
        // Saved by this firmware. If it was for an install, that one did not happen: its
        // image is still staged.
        known = rec.image_crc == running && (rec.next_crc == 0 || rec.next_crc == image_crc_at(UPD_STAGE_OFFSET));
    }
    if (by_hand || !known)
    {
        return -1;
    }
    return rec.uptime_s > INT32_MAX ? INT32_MAX : (int32_t)rec.uptime_s;
}

void stats_start(stats_start_t kind, uint64_t now_us)
{
    // As short as it can be, and no flash operation but the one that clears the marker:
    // a reset in here counts as a start of a firmware that did not report
    bool installed = upd_marker_pending();
    if (installed)
    {
        stats_report_install();
        marker_clear();
    }

    uint32_t running = image_crc_at(UPD_APP_OFFSET);
    int32_t ran = -1;

    memset(&rec, 0, sizeof(rec));
    range_reset(&rec.clear);
    bool found = rec_load();
    find_last_install(installed, kind, running);
    if (found)
    {
        ran = run_before(installed, kind, running);
    }
    memmove(&rec.ran_s[1], &rec.ran_s[0], sizeof(rec.ran_s) - sizeof(rec.ran_s[0]));
    memmove(&rec.kind[1], &rec.kind[0], sizeof(rec.kind) - sizeof(rec.kind[0]));
    rec.ran_s[0] = ran;
    rec.kind[0] = (uint8_t)kind;
    inc_u32(&rec.starts);
    if (kind == STATS_START_POWER)
    {
        inc_u32(&rec.power_starts);
    }
    rec.image_crc = running;
    rec.next_crc = 0;
    rec.hand_flashed = is_hand_flashed();

    range_reset(&since_start);
    start_us = now_us;
    saved_early = false;
    rec_save(now_us);
}

bool stats_save_if_due(uint64_t now_us)
{
    uint64_t since = now_us - saved_us;
    bool first = !saved_early && now_us - start_us >= STATS_FIRST_SAVE_S * 1000000ull;

    // Not while a sag lasts, the supply may be about to go, but in time for the longest
    // time between two saves
    bool due = first || since >= STATS_REGULAR_SAVE_S * 1000000ull ||
               (dirty && since >= STATS_EARLY_SAVE_S * 1000000ull);
    if (!due || (in_sag && since < STATS_LATEST_SAVE_S * 1000000ull))
    {
        return false;
    }
    if (now_us - start_us >= STATS_FIRST_SAVE_S * 1000000ull)
    {
        saved_early = true;
    }
    rec_save(now_us);
    return true;
}

void stats_before_apply(uint64_t now_us)
{
    rec.next_crc = image_crc_at(UPD_STAGE_OFFSET);
    rec_save(now_us);
    rec.next_crc = 0;
}

// ---- Commands -----------------------------------------------------------------------

#define LINE_SIZE 32
#define LINES     4                     // power of two: the counters below wrap

static char rx_buf[LINE_SIZE];
static int rx_pos;
static bool rx_bad;
static bool rx_long;
// Complete commands, answered in turn. The main loop can be busy for some time (a reading,
// a save), and whoever sends the second one may not know of the first.
static char line_buf[LINES][LINE_SIZE];
static volatile uint8_t lines_in;       // written by the interrupt
static volatile uint8_t lines_out;      // written by the main loop

bool stats_rx_char(char ch)
{
    if (ch == '\n')
    {
        bool ours = rx_pos >= 5 && memcmp(rx_buf, "STAT_", 5) == 0;
        bool last = rx_pos == 8 && memcmp(rx_buf, "UPD_LAST", 8) == 0;
        // A command that arrives while LINES of them wait is dropped
        // A long line is none, except for an index that has too many digits
        if (rx_long && memcmp(rx_buf, "STAT_START;", 11) != 0)
        {
            rx_bad = true;
        }
        if ((ours || last) && !rx_bad && (uint8_t)(lines_in - lines_out) < LINES)
        {
            rx_buf[rx_pos] = '\0';
            memcpy(line_buf[lines_in % LINES], rx_buf, LINE_SIZE);
            lines_in++;
        }
        rx_pos = 0;
        rx_bad = false;
        rx_long = false;
        return ours;
    }
    if (ch == '\0')
    {
        rx_bad = true;
    }
    else if (rx_pos < LINE_SIZE - 1)
    {
        rx_buf[rx_pos++] = ch;
    }
    else
    {
        rx_long = true;
    }
    return rx_pos >= 5 && memcmp(rx_buf, "STAT_", 5) == 0;
}

static void send_range(const char *name, const range_t *r)
{
    char msg[112];
    snprintf(msg, sizeof(msg), "STAT;RANGE;%s;%ld;%ld;%ld;%lu;%d\n", name, (long)r->min_mv, (long)r->max_mv,
             (long)r->max_ma, (unsigned long)r->sags, in_sag ? 1 : 0);
    stats_send(msg);
}

static void on_start(const char *arg)
{
    static const char *const kind_str[] = { "other", "power", "run", "watchdog", "jump" };
    char msg[80];
    uint32_t i = (uint32_t)(arg[0] - '0');

    // One digit, that is enough for the history
    if (arg[0] < '0' || arg[0] > '9' || arg[1] != '\0' || i >= STATS_STARTS_KEPT || i >= rec.starts)
    {
        stats_send("STAT;ERR;index\n");
        return;
    }
    uint8_t kind = rec.kind[i] <= STATS_START_JUMP ? rec.kind[i] : STATS_START_OTHER;
    snprintf(msg, sizeof(msg), "STAT;START;%lu;%lu;%s;%ld\n", (unsigned long)i, (unsigned long)(rec.starts - i),
             kind_str[kind], (long)rec.ran_s[i]);
    stats_send(msg);
}

static void on_line(const char *line, uint64_t now_us)
{
    static const char *const load_str[] = { "unknown", "waiting", "confirmed", "unconfirmed" };
    static const char *const last_str[] = { "none", "jump", "finished", "failed" };
    char msg[112];

    if (strcmp(line, "STAT_INFO") == 0)
    {
        snprintf(msg, sizeof(msg), "STAT;INFO;%d;%d;%d;%d;%d;%d;%d\n", STATS_PROTO, STATS_SAMPLE_US / 1000,
                 STATS_SAVE_S, STATS_STARTS_KEPT, STATS_SAG_PCT, STATS_FLOOR_UA / 1000, STATS_LOAD_WINDOW_US / 1000);
        stats_send(msg);
    }
    else if (strcmp(line, "STAT_STARTS") == 0)
    {
        snprintf(msg, sizeof(msg), "STAT;STARTS;%lu;%lu;%lu;%lu\n", (unsigned long)rec.starts,
                 (unsigned long)rec.power_starts,
                 (unsigned long)(rec.starts < STATS_STARTS_KEPT ? rec.starts : STATS_STARTS_KEPT),
                 (unsigned long)((now_us - start_us) / 1000000));
        stats_send(msg);
    }
    else if (strncmp(line, "STAT_START;", 11) == 0)
    {
        on_start(line + 11);
    }
    else if (strcmp(line, "STAT_RANGE;CLEAR") == 0)
    {
        send_range("CLEAR", &rec.clear);
    }
    else if (strcmp(line, "STAT_RANGE;START") == 0)
    {
        send_range("START", &since_start);
    }
    else if (strcmp(line, "STAT_ENERGY") == 0)
    {
        snprintf(msg, sizeof(msg), "STAT;ENERGY;%llu;%lu\n", (unsigned long long)(rec.energy_uwh / 1000),
                 (unsigned long)rec.covered_s);
        stats_send(msg);
    }
    else if (strcmp(line, "STAT_LOAD") == 0)
    {
        snprintf(msg, sizeof(msg), "STAT;LOAD;%s;%s;%ld;%ld\n", !load_any ? "none" : load_on ? "on" : "off",
                 load_str[load_result], (long)(load_any ? load_ma : -1),
                 load_any ? (long)((now_us - load_us) / 1000000) : -1L);
        stats_send(msg);
    }
    else if (strcmp(line, "STAT_CLEAR") == 0)
    {
        rec.energy_uwh = 0;
        rec.covered_s = 0;
        energy_fj = 0;
        covered_us = 0;
        range_reset(&rec.clear);
        dirty = true;
        stats_send("STAT;OK;CLEAR\n");
    }
    else if (strcmp(line, "UPD_LAST") == 0)
    {
        snprintf(msg, sizeof(msg), "STAT;UPD_LAST;%s;%d\n", last_str[rec.last_how & 3], rec.last_starts);
        stats_send(msg);
    }
}

void stats_poll(uint64_t now_us)
{
    load_update(now_us);
    if (lines_out != lines_in)          // one at a time, the next reading may be due
    {
        on_line(line_buf[lines_out % LINES], now_us);
        lines_out++;
    }
}
