#include "uart_update.h"
#include "update_image.h"
#include <stdio.h>
#include <string.h>

enum {
    UPD_IDLE,
    UPD_RECEIVING,
    UPD_VERIFIED
};

static const char *state_str[] = { "idle", "receiving", "verified" };

static volatile uint8_t state = UPD_IDLE;
static uint32_t image_size;
static uint32_t image_crc;
static uint32_t next_offset;
static uint32_t prev_len;
static uint32_t last_data_ms;
static uint8_t page_buf[UPD_PAGE_SIZE];

// Line being received (interrupt) and line waiting for the main loop
static char rx_buf[UPD_LINE_SIZE];
static int rx_pos = 0;
static bool rx_overflow = false;
static bool rx_bad = false;
static char line_buf[UPD_LINE_SIZE];
static volatile bool line_ready = false;
static bool line_overflow;

bool upd_rx_char(char ch)
{
    if (rx_pos < UPD_LINE_SIZE - 1)
    {
        rx_buf[rx_pos++] = ch;
    }
    else
    {
        rx_overflow = true;
    }
    if (ch == '\0')
    {
        // Would end the line early for the string functions: such a line is no command
        rx_bad = true;
    }

    bool is_update = rx_pos >= 4 && memcmp(rx_buf, "UPD_", 4) == 0;

    if (ch == '\n')
    {
        bool is_empty = rx_pos == 1 && !rx_overflow;
        // A command that arrives before the last one was run is dropped
        if (is_update && !rx_bad && !line_ready)
        {
            rx_buf[rx_overflow ? rx_pos : rx_pos - 1] = '\0';
            memcpy(line_buf, rx_buf, sizeof(line_buf));
            line_overflow = rx_overflow;
            line_ready = true;
        }
        rx_pos = 0;
        rx_overflow = false;
        rx_bad = false;
        return is_update || is_empty;
    }
    return is_update;
}

bool upd_active(void)
{
    return state != UPD_IDLE;
}

static void reply_err(const char *code)
{
    char msg[32];
    snprintf(msg, sizeof(msg), "UPD;ERR;%s\n", code);
    upd_send(msg);
}

static void reply_offset(void)
{
    char msg[32];
    snprintf(msg, sizeof(msg), "UPD;OK;%lu\n", (unsigned long)next_offset);
    upd_send(msg);
}

// Decimal number, at most 9 digits. Returns the character after it or NULL.
static const char *parse_dec(const char *s, uint32_t *value)
{
    int digits = 0;
    *value = 0;
    while (*s >= '0' && *s <= '9' && digits < 9)
    {
        *value = *value * 10 + (uint32_t)(*s++ - '0');
        digits++;
    }
    return digits ? s : NULL;
}

// Exactly 8 lower-case hex digits up to the end of the line
static bool parse_crc(const char *s, uint32_t *value)
{
    *value = 0;
    for (int i = 0; i < 8; i++)
    {
        char c = s[i];
        if (c >= '0' && c <= '9')
        {
            *value = (*value << 4) | (uint32_t)(c - '0');
        }
        else if (c >= 'a' && c <= 'f')
        {
            *value = (*value << 4) | (uint32_t)(c - 'a' + 10);
        }
        else
        {
            return false;
        }
    }
    return s[8] == '\0';
}

static int base64_value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// Standard base64 with padding. Returns the number of bytes, -1 if the text is not
// base64, -2 if it is more than max bytes.
static int base64_decode(const char *s, uint8_t *out, int max)
{
    size_t len = strlen(s);
    int n = 0;

    if (len == 0 || len % 4 != 0)
    {
        return -1;
    }
    for (size_t i = 0; i < len; i += 4)
    {
        int pad = 0;
        uint32_t group = 0;
        for (int j = 0; j < 4; j++)
        {
            int v = base64_value(s[i + j]);
            if (s[i + j] == '=' && i + 4 == len && j >= 2)
            {
                pad++;
                v = 0;
            }
            else if (v < 0 || pad)
            {
                return -1;
            }
            group = (group << 6) | (uint32_t)v;
        }
        for (int j = 0; j < 3 - pad; j++)
        {
            if (n >= max)
            {
                return -2;
            }
            out[n++] = (uint8_t)(group >> (16 - 8 * j));
        }
    }
    return n;
}

// Writes the page that ends at next_offset (or holds it) to the staging area
static bool flush_page(void)
{
    uint32_t page = (next_offset - 1) & ~(uint32_t)(UPD_PAGE_SIZE - 1);
    uint32_t used = next_offset - page;

    memset(page_buf + used, 0xff, UPD_PAGE_SIZE - used);
    if ((page & (UPD_SECTOR_SIZE - 1)) == 0)
    {
        upd_flash_erase(UPD_STAGE_OFFSET + page);
    }
    upd_flash_program(UPD_STAGE_OFFSET + page, page_buf);
    return memcmp(upd_flash_ptr(UPD_STAGE_OFFSET + page), page_buf, UPD_PAGE_SIZE) == 0;
}

static void on_begin(const char *args, uint32_t now_ms)
{
    uint32_t size, crc;
    const char *s = parse_dec(args, &size);

    state = UPD_IDLE;
    if (s == NULL || *s != ';' || !parse_crc(s + 1, &crc))
    {
        reply_err("encoding");
        return;
    }
    if (size <= UPD_HEADER_SIZE || size > UPD_APP_SIZE)
    {
        reply_err("size");
        return;
    }
    state = UPD_RECEIVING;
    image_size = size;
    image_crc = crc;
    next_offset = 0;
    prev_len = 0;
    last_data_ms = now_ms;
    reply_offset();
}

static void on_data(const char *args, uint32_t now_ms)
{
    uint8_t data[UPD_CHUNK_SIZE];
    uint32_t offset;
    const char *s = parse_dec(args, &offset);
    int len;

    if (state != UPD_RECEIVING)
    {
        reply_err("state");
        return;
    }
    if (line_overflow)
    {
        reply_err("size");
        return;
    }
    if (s == NULL || *s != ';' || (len = base64_decode(s + 1, data, sizeof(data))) == -1)
    {
        reply_err("encoding");
        return;
    }
    if (len < 0)
    {
        reply_err("size");
        return;
    }

    if (offset == next_offset)
    {
        if (offset + (uint32_t)len > image_size)
        {
            reply_err("size");
            return;
        }
        for (int i = 0; i < len; i++)
        {
            page_buf[next_offset++ % UPD_PAGE_SIZE] = data[i];
            if (next_offset % UPD_PAGE_SIZE == 0 && !flush_page())
            {
                state = UPD_IDLE;
                reply_err("flash");
                return;
            }
        }
        prev_len = (uint32_t)len;
    }
    else if (prev_len == 0 || offset != next_offset - prev_len || (uint32_t)len != prev_len)
    {
        reply_err("offset");
        return;
    }
    // else: the previous chunk again, its reply was lost

    last_data_ms = now_ms;
    reply_offset();
}

static void on_end(void)
{
    if (state == UPD_VERIFIED)
    {
        upd_send("UPD;OK;VERIFIED\n");
        return;
    }
    if (state != UPD_RECEIVING)
    {
        reply_err("state");
        return;
    }

    state = UPD_IDLE;
    if (next_offset != image_size)
    {
        reply_err("size");
    }
    else if (next_offset % UPD_PAGE_SIZE != 0 && !flush_page())
    {
        reply_err("flash");
    }
    else if (upd_crc32(0, upd_flash_ptr(UPD_STAGE_OFFSET), image_size) != image_crc)
    {
        reply_err("crc");
    }
    else if (upd_image_check(UPD_STAGE_OFFSET) != image_size)
    {
        reply_err("image");
    }
    else
    {
        state = UPD_VERIFIED;
        upd_send("UPD;OK;VERIFIED\n");
    }
}

static void on_apply(void)
{
    if (state != UPD_VERIFIED)
    {
        reply_err("state");
        return;
    }
    state = UPD_IDLE;
    if (upd_image_check(UPD_STAGE_OFFSET) != image_size)
    {
        reply_err("flash");
        return;
    }
    // Whatever has to be saved is saved now. From the acknowledgement on nothing is written
    // but the marker and the firmware.
    upd_before_apply();
    upd_send("UPD;OK;APPLYING\n");
    upd_apply_staged();
}

static void on_update_line(const char *line, uint32_t now_ms)
{
    char msg[64];

    if (strcmp(line, "UPD_INFO") == 0)
    {
        snprintf(msg, sizeof(msg), "UPD;INFO;%d;%d;%d;%s\n", UPD_PROTO, UPD_APP_SIZE, UPD_CHUNK_SIZE, state_str[state]);
        upd_send(msg);
    }
    else if (strncmp(line, "UPD_BEGIN;", 10) == 0)
    {
        on_begin(line + 10, now_ms);
    }
    else if (strncmp(line, "UPD_DATA;", 9) == 0)
    {
        on_data(line + 9, now_ms);
    }
    else if (strcmp(line, "UPD_END") == 0)
    {
        on_end();
    }
    else if (strcmp(line, "UPD_APPLY") == 0)
    {
        on_apply();
    }
    else if (strcmp(line, "UPD_ABORT") == 0)
    {
        state = UPD_IDLE;
        upd_send("UPD;OK;ABORTED\n");
    }
}

void upd_poll(uint32_t now_ms)
{
    // A transfer that stopped is dropped
    if (state == UPD_RECEIVING && now_ms - last_data_ms >= UPD_TIMEOUT_MS)
    {
        state = UPD_IDLE;
    }
    if (line_ready)
    {
        on_update_line(line_buf, now_ms);
        line_ready = false;
    }
}
