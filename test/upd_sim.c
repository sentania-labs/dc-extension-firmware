// The update code of the firmware on the host, for tools/upd_send.py and for trying
// the KVM side without a board. Speaks on stdin and stdout what the firmware speaks
// on the UART: a reading every second, VERSION, and the update commands.
//
// upd_sim [--version V] [--flash-out FILE] [--drop-reply N[,COUNT]]
//   --version     version the "new firmware" reports after UPD_APPLY (default 0.3.0)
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
#include "../update_image.h"

static const char *version = "0.2.0";
static const char *new_version = "0.3.0";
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
            new_version = argv[++i];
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
            fprintf(stderr, "usage: upd_sim [--version V] [--flash-out FILE] [--drop-reply N[,COUNT]]\n");
            return 2;
        }
    }

    fake_flash_reset(1);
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
            bool is_update = upd_rx_char(ch);
            if (pos < (int)sizeof(line) - 1)
            {
                line[pos++] = ch;
            }
            if (ch == '\n' || pos >= (int)sizeof(line) - 1)
            {
                line[pos] = '\0';
                if (!is_update && strcmp(line, "VERSION\n") == 0)
                {
                    snprintf(msg, sizeof(msg), "EXTVER;jetkvm-dc;%s\n", version);
                    uart_puts(msg);
                }
                pos = 0;
            }
        }

        upd_poll(now_ms());
        if (started)
        {
            // The new firmware starts
            started = false;
            version = new_version;
            if (upd_boot_finish())
            {
                snprintf(msg, sizeof(msg), "EXTVER;jetkvm-dc;%s\n", version);
                uart_puts(msg);
            }
        }
        if ((int32_t)(now_ms() - next_reading) >= 0)
        {
            next_reading += 1000;
            uart_puts("1;19420.00;1094.73;21279.30;1\n");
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
