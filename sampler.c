#include "sampler.h"
#include "stats.h"

static int errors = SAMPLER_ERRORS_MAX;     // nothing before the first good reading
static uint64_t next_us;

void sampler_reading_done(bool ok)
{
    if (ok)
    {
        errors = 0;
    }
    else
    {
        stats_sample_missed();
    }
}

void sampler_poll(uint64_t now_us, uint64_t reading_us)
{
    uint16_t bus, current;

    if (errors >= SAMPLER_ERRORS_MAX || now_us < next_us || reading_us < now_us + SAMPLER_TIME_US)
    {
        return;
    }
    next_us += STATS_SAMPLE_US;
    if (next_us <= now_us)
    {
        next_us = now_us + STATS_SAMPLE_US;
    }

    uint64_t until = now_us + SAMPLER_TIMEOUT_US;
    if (until > reading_us - SAMPLER_MARGIN_US)
    {
        until = reading_us - SAMPLER_MARGIN_US;
    }
    // The power register is not read: that would clear the "conversion ready" bit the
    // next reading checks
    uint8_t seq = stats_power_seq();
    if (!sampler_read(SAMPLER_REG_BUS, &bus, until) || !sampler_read(SAMPLER_REG_CURRENT, &current, until))
    {
        errors++;
        stats_sample_missed();
        return;
    }
    errors = 0;
    if (bus & 1)                            // math overflow: the current is not valid
    {
        stats_sample_missed();
        return;
    }
    sampler_done(seq, (uint16_t)((bus >> 3) * 4), (int16_t)current);
}
