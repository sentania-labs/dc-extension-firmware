// The update code of the firmware on the host, for tools/upd_send.py and for trying
// the KVM side without a board. Speaks on stdin and stdout what the firmware speaks
// on the UART: a reading every second, VERSION, PWR_ON, PWR_OFF, the update commands, and
// the reports (STAT_... and UPD_LAST) for a load of 19.42 V and 1.095 A while it is on.
//
// upd_sim [--version V] [--report-version V] [--flash-out FILE] [--drop-reply N[,COUNT]]
//   --version         what is reported before an update (default: the stock version)
//   --report-version  what is reported after UPD_APPLY, instead of the version that is
//                     in the installed image (a device that did not take the update)
//   --flash-out   write the whole flash to FILE at the end
//   --drop-reply  do not send COUNT (default 1) update replies, starting with reply N (from 1)

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "fake_flash.h"
#include "../uart_update.h"
#include "../stats.h"
#include "../update_image.h"

static char version[32] = "0.2.0";
static const char *report_version = NULL;
static long drop_first = 0;
static long drop_count = 0;
static long replies = 0;
static bool started = false;

static void uart_puts(const char *s)
{
    fputs(s, stdout);
    fflush(stdout);
}

void upd_send(const char *line)
{
    replies++;
    if (replies >= drop_first && replies < drop_first + drop_count)
    {
        return;
    }
    uart_puts(line);
}

void stats_send(const char *line)
{
    uart_puts(line);
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

void upd_before_apply(void)
{
    stats_before_apply(now_us());
}

void stats_report_install(void)
{
    char msg[64];
    snprintf(msg, sizeof(msg), "EXTVER;jetkvm-dc;%s\n", version);
    uart_puts(msg);
}

void upd_apply_staged(void)
{
    upd_apply();
}

void upd_start_app(void)
{
    started = true;
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int main(int argc, char **argv)
{
    const char *flash_out = NULL;
    char line[128];
    int pos = 0;
    char msg[64];

    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--version") == 0 && i + 1 < argc)
        {
            snprintf(version, sizeof(version), "%s", argv[++i]);
        }
        else if (strcmp(argv[i], "--report-version") == 0 && i + 1 < argc)
        {
            report_version = argv[++i];
        }
        else if (strcmp(argv[i], "--flash-out") == 0 && i + 1 < argc)
        {
            flash_out = argv[++i];
        }
        else if (strcmp(argv[i], "--drop-reply") == 0 && i + 1 < argc)
        {
            drop_count = 1;
            sscanf(argv[++i], "%ld,%ld", &drop_first, &drop_count);
        }
        else
        {
            fprintf(stderr, "usage: upd_sim [--version V] [--report-version V] [--flash-out FILE] [--drop-reply N[,COUNT]]\n");
            return 2;
        }
    }

    fake_flash_reset(1);
    stats_start(STATS_START_POWER, now_us());
    bool power = true;
    uint64_t next_sample = now_us();
    uint32_t next_reading = now_ms() + 1000;
    for (;;)
    {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        if (poll(&pfd, 1, 1) > 0)
        {
            char ch;
            if (read(STDIN_FILENO, &ch, 1) != 1)
            {
                break;
            }
            // As on_uart_rx() of the firmware
            bool not_for_us = upd_rx_char(ch);
            not_for_us |= stats_rx_char(ch);
            if (pos < (int)sizeof(line) - 1)
            {
                line[pos++] = ch;
            }
            if (ch == '\n' || pos >= (int)sizeof(line) - 1)
            {
                line[pos] = '\0';
                if (!not_for_us && strcmp(line, "VERSION\n") == 0)
                {
                    snprintf(msg, sizeof(msg), "EXTVER;jetkvm-dc;%s\n", version);
                    uart_puts(msg);
                }
                else if (!not_for_us && (strcmp(line, "PWR_ON\n") == 0 || strcmp(line, "PWR_OFF\n") == 0))
                {
                    power = line[5] == 'N';
                    stats_power_command(power);
                }
                pos = 0;
            }
        }

        upd_poll(now_ms());
        if (now_us() >= next_sample)
        {
            next_sample += STATS_SAMPLE_US;
            stats_sample(now_us(), power, 19420, power ? 1095000 : 0);
        }
        stats_poll(now_us());
        stats_save_if_due(now_us());
        if (started)
        {
            // The new firmware starts: it has the version that is in the installed image
            started = false;
            const char *image = (const char *)fake_flash + UPD_APP_OFFSET;
            bool full = (uint8_t)image[UPD_FULL_VERSION] != 0xff;
            snprintf(version, sizeof(version), "%.*s", full ? 31 : 16,
                     report_version ? report_version : image + (full ? UPD_FULL_VERSION : UPD_DESC_VERSION));
            stats_start(STATS_START_JUMP, now_us());
        }
        if ((int32_t)(now_ms() - next_reading) >= 0)
        {
            next_reading += 1000;
            uart_puts(power ? "1;19420.00;1094.73;21279.30;1\n" : "0;19420.00;0.00;0.00;1\n");
        }
    }

    if (flash_out)
    {
        FILE *f = fopen(flash_out, "wb");
        if (f == NULL || fwrite(fake_flash, 1, FAKE_FLASH_SIZE, f) != FAKE_FLASH_SIZE || fclose(f) != 0)
        {
            perror(flash_out);
            return 1;
        }
    }
    return 0;
}
