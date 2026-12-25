// Host tests of the update over the UART: protocol, image checks, install with power
// loss at every flash operation, first stage, stored settings.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fake_flash.h"
#include "../flash_store.h"
#include "../uart_update.c"

static int checks = 0;
static int failures = 0;

#define CHECK(cond) do { \
        checks++; \
        if (!(cond)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

// What the firmware provides
static char sent[256];
static int sent_count = 0;
static int apply_calls = 0;
static int start_calls = 0;
static bool apply_for_real = false;

void upd_send(const char *line)
{
    snprintf(sent, sizeof(sent), "%s", line);
    sent_count++;
}

void upd_before_apply(void)
{
}

void upd_apply_staged(void)
{
    apply_calls++;
    if (apply_for_real)
    {
        upd_apply();
    }
}

void upd_start_app(void)
{
    start_calls++;
}

// Test images
#define OLD_SIZE 9000
#define NEW_MAX 9731
static uint8_t old_img[OLD_SIZE];
static uint8_t new_img[NEW_MAX];
static uint32_t new_size;
static uint8_t settings[UPD_SECTOR_SIZE];
static uint8_t boot_area[UPD_BOOT_SIZE];

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

// What the firmware does when it starts: report once after an install, then clear the marker
static int reported = 0;

static bool fw_start(void)
{
    if (!upd_marker_pending())
    {
        return false;
    }
    reported++;
    upd_marker_clear();
    return true;
}

static void seal_image(uint8_t *img, uint32_t size)
{
    put32(img + 8, size - UPD_HEADER_SIZE);
    put32(img + 12, upd_crc32(0, img + UPD_HEADER_SIZE, size - UPD_HEADER_SIZE));
}

static void make_image(uint8_t *img, uint32_t size, uint8_t fill)
{
    for (uint32_t i = 0; i < size; i++)
    {
        img[i] = (uint8_t)(fill + i * 7 + (i >> 8));
    }
    put32(img, UPD_MAGIC);
    put32(img + 4, UPD_HEADER_VERSION);
    put32(img + UPD_VTOR_OFFSET, 0x20042000);
    put32(img + UPD_VTOR_OFFSET + 4, UPD_FLASH_BASE + UPD_APP_OFFSET + 0x1f7);
    put32(img + UPD_DESC_OFFSET, UPD_DESC_MAGIC);
    put32(img + UPD_DESC_OFFSET + 4, UPD_DESC_KEEPS_PWR);
    put32(img + UPD_DESC_OFFSET + 8, UPD_FLASH_BASE + UPD_APP_OFFSET + 0x231);
    memset(img + UPD_DESC_VERSION, 0, 16);
    strcpy((char *)img + UPD_DESC_VERSION, "9.9.9");
    put32(img + UPD_DESC_SIZE, size);
    seal_image(img, size);
}

// A device as it is in the field: first stage, old firmware, stored settings
static void setup(uint32_t seed)
{
    fake_flash_reset(seed);
    new_size = NEW_MAX;
    make_image(old_img, OLD_SIZE, 0x11);
    make_image(new_img, new_size, 0x77);
    memset(boot_area, 0xb0, sizeof(boot_area));
    memset(settings, 0xff, sizeof(settings));
    settings[0] = POWER_OFF;
    settings[1] = RESTORE_MODE_OFF;
    settings[256] = POWER_ON;
    settings[257] = RESTORE_MODE_LAST_STATE;
    memcpy(fake_flash, boot_area, sizeof(boot_area));
    memcpy(fake_flash + UPD_APP_OFFSET, old_img, OLD_SIZE);
    memcpy(fake_flash + 512 * 1024, settings, sizeof(settings));

    state = UPD_IDLE;
    reported = 0;
    rx_pos = 0;
    rx_bad = false;
    rx_overflow = false;
    line_ready = false;
    sent[0] = '\0';
    sent_count = 0;
    apply_calls = 0;
    start_calls = 0;
    apply_for_real = false;
}

static bool slot_is(const uint8_t *img, uint32_t size)
{
    return memcmp(fake_flash + UPD_APP_OFFSET, img, size) == 0;
}

static bool rest_untouched(void)
{
    return memcmp(fake_flash, boot_area, sizeof(boot_area)) == 0 &&
           memcmp(fake_flash + 512 * 1024, settings, sizeof(settings)) == 0;
}

// Sends a line as the interrupt handler would get it, true if no character of it
// was left to the other command handling at the end of the line
static bool feed(const char *line)
{
    bool is_update = false;
    for (const char *s = line; *s; s++)
    {
        is_update = upd_rx_char(*s);
    }
    return is_update;
}

static uint32_t now = 1000;

// One command, returns the reply ("" if there was none)
static const char *cmd(const char *line)
{
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s\n", line);
    sent[0] = '\0';
    // The KVM sends an empty line in front of every command. It is not for the
    // stock command handling (which would log it to USB from the interrupt).
    if (!feed("\n"))
    {
        failures++;
        printf("FAIL empty line left to the stock command handling\n");
    }
    feed(buf);
    upd_poll(now);
    return sent;
}

static void base64_encode(const uint8_t *data, int len, char *out)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < len; i += 3)
    {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= data[i + 2];
        *out++ = tab[v >> 18];
        *out++ = tab[(v >> 12) & 63];
        *out++ = i + 1 < len ? tab[(v >> 6) & 63] : '=';
        *out++ = i + 2 < len ? tab[v & 63] : '=';
    }
    *out = '\0';
}

static const char *begin(const uint8_t *img, uint32_t size)
{
    char line[64];
    snprintf(line, sizeof(line), "UPD_BEGIN;%u;%08x", size, upd_crc32(0, img, size));
    return cmd(line);
}

static const char *data(const uint8_t *img, uint32_t offset, int len)
{
    char line[1024];
    int n = snprintf(line, sizeof(line), "UPD_DATA;%u;", offset);
    base64_encode(img + offset, len, line + n);
    return cmd(line);
}

// BEGIN and all DATA lines, true if every reply was the expected OK
static bool transfer(const uint8_t *img, uint32_t size, int chunk)
{
    char expect[32];
    if (strcmp(begin(img, size), "UPD;OK;0\n") != 0)
    {
        return false;
    }
    for (uint32_t offset = 0; offset < size; offset += (uint32_t)chunk)
    {
        int len = size - offset < (uint32_t)chunk ? (int)(size - offset) : chunk;
        snprintf(expect, sizeof(expect), "UPD;OK;%u\n", offset + (uint32_t)len);
        if (strcmp(data(img, offset, len), expect) != 0)
        {
            return false;
        }
    }
    return true;
}

static const char *send_image(const uint8_t *img, uint32_t size)
{
    if (!transfer(img, size, UPD_CHUNK_SIZE))
    {
        return "transfer failed";
    }
    return cmd("UPD_END");
}

static void test_crc32(void)
{
    CHECK(upd_crc32(0, (const uint8_t *)"123456789", 9) == 0xcbf43926);
    CHECK(upd_crc32(0, (const uint8_t *)"", 0) == 0);
    CHECK(upd_crc32(upd_crc32(0, (const uint8_t *)"1234", 4), (const uint8_t *)"56789", 5) == 0xcbf43926);
}

static void test_base64(void)
{
    uint8_t out[8];
    CHECK(base64_decode("TWFu", out, 8) == 3 && memcmp(out, "Man", 3) == 0);
    CHECK(base64_decode("TWE=", out, 8) == 2 && memcmp(out, "Ma", 2) == 0);
    CHECK(base64_decode("TQ==", out, 8) == 1 && out[0] == 'M');
    CHECK(base64_decode("+/+/", out, 8) == 3 && out[0] == 0xfb && out[1] == 0xff && out[2] == 0xbf);
    CHECK(base64_decode("TWFuTWFu", out, 8) == 6);
    CHECK(base64_decode("", out, 8) == -1);
    CHECK(base64_decode("TWF", out, 8) == -1);
    CHECK(base64_decode("TW=u", out, 8) == -1);
    CHECK(base64_decode("T===", out, 8) == -1);
    CHECK(base64_decode("====", out, 8) == -1);
    CHECK(base64_decode("TQ==TWFu", out, 8) == -1);
    CHECK(base64_decode("TW-u", out, 8) == -1);
    CHECK(base64_decode("TW u", out, 8) == -1);
    CHECK(base64_decode("TWFuTWFuTWFu", out, 8) == -2);

    // Every length up to a full chunk and back
    uint8_t raw[UPD_CHUNK_SIZE], back[UPD_CHUNK_SIZE];
    char text[UPD_CHUNK_SIZE * 2];
    for (int len = 1; len <= UPD_CHUNK_SIZE; len++)
    {
        for (int i = 0; i < len; i++)
        {
            raw[i] = (uint8_t)(i * 31 + len);
        }
        base64_encode(raw, len, text);
        CHECK(base64_decode(text, back, sizeof(back)) == len && memcmp(raw, back, (size_t)len) == 0);
    }
}

static void test_numbers(void)
{
    uint32_t v;
    CHECK(*parse_dec("0;", &v) == ';' && v == 0);
    CHECK(*parse_dec("491520;x", &v) == ';' && v == 491520);
    CHECK(parse_dec(";", &v) == NULL);
    CHECK(parse_dec("-1;", &v) == NULL);
    CHECK(*parse_dec("1234567890", &v) == '0');     // stops after 9 digits
    CHECK(parse_crc("00000000", &v) && v == 0);
    CHECK(parse_crc("cbf43926", &v) && v == 0xcbf43926);
    CHECK(!parse_crc("CBF43926", &v));
    CHECK(!parse_crc("cbf4392", &v));
    CHECK(!parse_crc("cbf439260", &v));
    CHECK(!parse_crc("cbf4392g", &v));
}

static void test_lines(void)
{
    setup(1);
    // Lines of the stock firmware are not taken
    CHECK(!feed("PWR_ON\n"));
    CHECK(!feed("VERSION\n"));
    CHECK(!feed("\r\n"));
    CHECK(!feed(" \n"));
    CHECK(!feed("UPD\n"));
    CHECK(!feed("XUPD_INFO\n"));
    upd_poll(now);
    CHECK(sent_count == 0);

    // Update lines are taken, from the fourth character on, whatever their length
    CHECK(!upd_rx_char('U') && !upd_rx_char('P') && !upd_rx_char('D') && upd_rx_char('_'));
    CHECK(upd_rx_char('I') && upd_rx_char('N') && upd_rx_char('F') && upd_rx_char('O'));
    CHECK(sent_count == 0);
    CHECK(upd_rx_char('\n'));
    CHECK(sent_count == 0);                 // nothing is sent from the interrupt
    upd_poll(now);
    CHECK(strcmp(sent, "UPD;INFO;1;491520;192;idle\n") == 0);
    CHECK(!upd_rx_char('P'));               // next line starts clean
    feed("WR_ON\n");

    // A long data line: every character after the prefix is taken, also where the
    // 128 byte buffer of the other commands is full, also a tail that looks like a command
    CHECK(strcmp(cmd("UPD_BEGIN;300;00000000"), "UPD;OK;0\n") == 0);
    char line[400] = "UPD_DATA;0;";
    memset(line + 11, 'A', 248);
    strcpy(line + 11 + 248, "VERSION=\n");
    bool all = true;
    for (int i = 4; line[i]; i++)
    {
        feed("");
    }
    for (int i = 0; line[i]; i++)
    {
        bool taken = upd_rx_char(line[i]);
        if (i >= 3 && !taken)
        {
            all = false;
        }
    }
    CHECK(all);
    upd_poll(now);
    CHECK(strcmp(sent, "UPD;OK;191\n") == 0);

    // Empty lines in front of a command, as the KVM sends them, and in a row
    sent_count = 0;
    CHECK(feed("\n") && feed("UPD_INFO\n"));
    upd_poll(now);
    CHECK(sent_count == 1 && strcmp(sent, "UPD;INFO;1;491520;192;receiving\n") == 0);
    CHECK(feed("\n\n\n") && feed("UPD_INFO\n") && feed("\n"));
    upd_poll(now);
    CHECK(sent_count == 2);
    CHECK(!feed("PWR_ON\n") && feed("\n") && !feed("PWR_OFF\n"));

    // A zero character in a line: no command, whatever is in front of it
    static const char with_nul[] = "UPD_INFO\0trailing\n";
    static const char abort_nul[] = "UPD_ABORT\0\n";
    sent_count = 0;
    for (size_t i = 0; i < sizeof(with_nul) - 1; i++)
    {
        upd_rx_char(with_nul[i]);
    }
    upd_poll(now);
    for (size_t i = 0; i < sizeof(abort_nul) - 1; i++)
    {
        upd_rx_char(abort_nul[i]);
    }
    upd_poll(now);
    CHECK(sent_count == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;receiving\n") == 0);

    // Unknown update commands get no reply, like unknown lines in the stock firmware
    CHECK(strcmp(cmd("UPD_FOO"), "") == 0);
    CHECK(strcmp(cmd("UPD_INFO;1"), "") == 0);
    CHECK(strcmp(cmd("UPD_END "), "") == 0);
    CHECK(strcmp(cmd("UPD_INFO\r"), "") == 0);

    // A second command before the first was run is dropped
    sent_count = 0;
    feed("UPD_INFO\n");
    feed("UPD_ABORT\n");
    upd_poll(now);
    upd_poll(now);
    CHECK(sent_count == 1 && strncmp(sent, "UPD;INFO;", 9) == 0);

    // A data line longer than the buffer is refused, the next line is fine
    CHECK(strcmp(cmd("UPD_BEGIN;300;00000000"), "UPD;OK;0\n") == 0);
    char big[600] = "UPD_DATA;0;";
    memset(big + 11, 'A', 400);
    big[411] = '\0';
    CHECK(strcmp(cmd(big), "UPD;ERR;size\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;receiving\n") == 0);

    // A line without end does no harm
    for (int i = 0; i < 5000; i++)
    {
        upd_rx_char('U');
    }
    feed("\n");
    CHECK(strcmp(cmd("UPD_ABORT"), "UPD;OK;ABORTED\n") == 0);
}

static void test_transfer(void)
{
    setup(2);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;idle\n") == 0);
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;receiving\n") == 0);
    CHECK(transfer(new_img, new_size, UPD_CHUNK_SIZE));
    CHECK(strcmp(cmd("UPD_END"), "UPD;OK;VERIFIED\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;verified\n") == 0);
    CHECK(memcmp(fake_flash + UPD_STAGE_OFFSET, new_img, new_size) == 0);
    // The running firmware and the settings are as before, nothing is installed
    CHECK(slot_is(old_img, OLD_SIZE) && rest_untouched() && !upd_marker_pending());
    CHECK(strcmp(cmd("UPD_END"), "UPD;OK;VERIFIED\n") == 0);     // lost reply, asked again
    CHECK(apply_calls == 0);
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;OK;APPLYING\n") == 0);
    CHECK(apply_calls == 1);
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;ERR;state\n") == 0);
    CHECK(apply_calls == 1);

    // Other chunk sizes, down to one byte, and a size that is a whole number of pages
    for (int chunk = 1; chunk <= UPD_CHUNK_SIZE; chunk += 37)
    {
        setup(2);
        CHECK(transfer(new_img, new_size, chunk));
        CHECK(strcmp(cmd("UPD_END"), "UPD;OK;VERIFIED\n") == 0);
        CHECK(memcmp(fake_flash + UPD_STAGE_OFFSET, new_img, new_size) == 0);
    }
    setup(2);
    make_image(new_img, 8192, 0x33);
    CHECK(strcmp(send_image(new_img, 8192), "UPD;OK;VERIFIED\n") == 0);

    // The largest image fits exactly, the staging area ends inside the flash
    CHECK(UPD_STAGE_OFFSET + UPD_APP_SIZE <= FAKE_FLASH_SIZE);
    CHECK(UPD_APP_OFFSET + UPD_APP_SIZE == 512 * 1024);
    static uint8_t huge[UPD_APP_SIZE];
    setup(2);
    make_image(huge, UPD_APP_SIZE, 0x55);
    CHECK(strcmp(send_image(huge, UPD_APP_SIZE), "UPD;OK;VERIFIED\n") == 0);
    CHECK(slot_is(old_img, OLD_SIZE) && rest_untouched());
    apply_for_real = true;
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;OK;APPLYING\n") == 0);
    CHECK(start_calls == 1 && slot_is(huge, UPD_APP_SIZE) && rest_untouched());
    CHECK(memcmp(fake_flash + UPD_MARK_OFFSET + UPD_PAGE_SIZE, fake_flash + UPD_MARK_OFFSET + UPD_PAGE_SIZE + 1,
                 UPD_SECTOR_SIZE - UPD_PAGE_SIZE - 1) == 0 && fake_flash[UPD_MARK_OFFSET + UPD_PAGE_SIZE] == 0xff);
}

static void test_offsets(void)
{
    setup(3);
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    CHECK(strcmp(data(new_img, 0, 0), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(data(new_img, 100, 100), "UPD;ERR;offset\n") == 0);
    CHECK(strcmp(data(new_img, 0, 100), "UPD;OK;100\n") == 0);
    // The previous chunk again: same answer, nothing stored twice
    CHECK(strcmp(data(new_img, 0, 100), "UPD;OK;100\n") == 0);
    CHECK(strcmp(data(new_img, 0, 100), "UPD;OK;100\n") == 0);
    CHECK(strcmp(data(new_img, 0, 99), "UPD;ERR;offset\n") == 0);
    CHECK(strcmp(data(new_img, 100, 192), "UPD;OK;292\n") == 0);
    CHECK(strcmp(data(new_img, 0, 100), "UPD;ERR;offset\n") == 0);      // not the previous one
    CHECK(strcmp(data(new_img, 100, 192), "UPD;OK;292\n") == 0);
    CHECK(strcmp(data(new_img, 293, 10), "UPD;ERR;offset\n") == 0);
    CHECK(strcmp(data(new_img, 291, 10), "UPD;ERR;offset\n") == 0);
    CHECK(strcmp(cmd("UPD_DATA;292"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_DATA;x;TWFu"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_DATA;292;TW!u"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_DATA;292;TWF"), "UPD;ERR;encoding\n") == 0);
    // More than a chunk in one line
    char line[400] = "UPD_DATA;292;";
    memset(line + 13, 'A', 260);
    CHECK(strcmp(cmd(line), "UPD;ERR;size\n") == 0);
    // Errors did not move the offset: the rest goes through and verifies
    for (uint32_t offset = 292; offset < new_size; offset += 192)
    {
        data(new_img, offset, new_size - offset < 192 ? (int)(new_size - offset) : 192);
    }
    // Repeat of the last chunk, then more data than announced
    CHECK(strcmp(data(new_img, new_size - (new_size - 292) % 192, (new_size - 292) % 192), "UPD;OK;9731\n") == 0);
    CHECK(strcmp(data(new_img, new_size, 1), "UPD;ERR;size\n") == 0);
    CHECK(strcmp(cmd("UPD_END"), "UPD;OK;VERIFIED\n") == 0);
    CHECK(memcmp(fake_flash + UPD_STAGE_OFFSET, new_img, new_size) == 0);
}

static void test_states(void)
{
    setup(4);
    // upd_active(): from UPD_BEGIN until the transfer is over, the interrupt stays quiet then
    CHECK(!upd_active());
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0 && upd_active());
    CHECK(strcmp(cmd("UPD_ABORT"), "UPD;OK;ABORTED\n") == 0 && !upd_active());
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0 && upd_active());
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;OK;APPLYING\n") == 0 && !upd_active());
    setup(4);
    CHECK(strcmp(data(new_img, 0, 10), "UPD;ERR;state\n") == 0);
    CHECK(strcmp(cmd("UPD_END"), "UPD;ERR;state\n") == 0);
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;ERR;state\n") == 0);
    CHECK(strcmp(cmd("UPD_ABORT"), "UPD;OK;ABORTED\n") == 0);

    CHECK(strcmp(cmd("UPD_BEGIN"), "") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;1000"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;1000;CBF43926"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;1000;cbf4392"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;1000;cbf43926;"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;0;cbf43926"), "UPD;ERR;size\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;16;cbf43926"), "UPD;ERR;size\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;491521;cbf43926"), "UPD;ERR;size\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;999999999;cbf43926"), "UPD;ERR;size\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;4294967297;cbf43926"), "UPD;ERR;encoding\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;491520;cbf43926"), "UPD;OK;0\n") == 0);
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;ERR;state\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;receiving\n") == 0);
    CHECK(strcmp(cmd("UPD_ABORT"), "UPD;OK;ABORTED\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;idle\n") == 0);
    CHECK(strcmp(data(new_img, 0, 10), "UPD;ERR;state\n") == 0);

    // BEGIN drops a transfer, also a verified one, also when it is refused itself
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
    CHECK(strcmp(data(new_img, 0, 10), "UPD;ERR;state\n") == 0);
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;ERR;state\n") == 0);
    CHECK(strcmp(data(new_img, 0, 10), "UPD;OK;10\n") == 0);
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    CHECK(strcmp(data(new_img, 10, 10), "UPD;ERR;offset\n") == 0);
    CHECK(strcmp(cmd("UPD_BEGIN;0;cbf43926"), "UPD;ERR;size\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;idle\n") == 0);

    // ABORT after VERIFIED
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
    CHECK(strcmp(cmd("UPD_ABORT"), "UPD;OK;ABORTED\n") == 0);
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;ERR;state\n") == 0);
    CHECK(apply_calls == 0 && slot_is(old_img, OLD_SIZE) && rest_untouched());
}

static void test_refused_images(void)
{
    static uint8_t img[NEW_MAX + 64];

    // Truncated
    setup(5);
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    data(new_img, 0, 192);
    CHECK(strcmp(cmd("UPD_END"), "UPD;ERR;size\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;idle\n") == 0);

    // One byte changed on the way
    setup(5);
    memcpy(img, new_img, new_size);
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    img[5000] ^= 1;
    for (uint32_t offset = 0; offset < new_size; offset += 192)
    {
        data(img, offset, new_size - offset < 192 ? (int)(new_size - offset) : 192);
    }
    CHECK(strcmp(cmd("UPD_END"), "UPD;ERR;crc\n") == 0);
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;ERR;state\n") == 0);

    // Not an update image at all
    setup(5);
    memset(img, 0x5a, new_size);
    CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;idle\n") == 0);

    // Header version
    setup(5);
    memcpy(img, new_img, new_size);
    put32(img + 4, 2);
    CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);

    // Size in the header: file longer, file shorter
    setup(5);
    memcpy(img, new_img, new_size);
    CHECK(strcmp(send_image(img, new_size + 1), "UPD;ERR;image\n") == 0);
    setup(5);
    CHECK(strcmp(send_image(new_img, new_size - 1), "UPD;ERR;image\n") == 0);
    setup(5);
    memcpy(img, new_img, new_size);
    put32(img + 8, 0xffffffff);
    CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    setup(5);
    make_image(img, 200, 1);                // too small for a vector table
    put32(img + 8, 200 - 16);
    put32(img + 12, upd_crc32(0, img + 16, 200 - 16));
    CHECK(strcmp(send_image(img, 200), "UPD;ERR;image\n") == 0);

    // Payload crc in the header
    setup(5);
    memcpy(img, new_img, new_size);
    img[12] ^= 0x80;
    CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);

    // Built for another layout: linked for the start of flash (as stock), for another
    // slot, behind the end of the image, stack not in RAM, not thumb
    static const uint32_t bad_pc[] = { 0x100001f7, 0x100841f7, 0x10008000 + NEW_MAX + 1, 0x10008105, 0x100081f6, 0x100041f7, 0x200001f7 };
    for (unsigned i = 0; i < sizeof(bad_pc) / sizeof(bad_pc[0]); i++)
    {
        setup(5);
        memcpy(img, new_img, new_size);
        put32(img + UPD_VTOR_OFFSET + 4, bad_pc[i]);
        seal_image(img, new_size);
        CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    }
    static const uint32_t bad_sp[] = { 0, 0x20000000, 0x20042004, 0x20041ffe, 0x10008000, 0xffffffff };
    for (unsigned i = 0; i < sizeof(bad_sp) / sizeof(bad_sp[0]); i++)
    {
        setup(5);
        memcpy(img, new_img, new_size);
        put32(img + UPD_VTOR_OFFSET, bad_sp[i]);
        seal_image(img, new_size);
        CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    }
    // Not the firmware of this board, or one that does not say that its start-up keeps
    // the power pin: any RP2040 program linked for the slot looks like this
    setup(5);
    memcpy(img, new_img, new_size);
    memset(img + UPD_DESC_OFFSET, 0xff, 0x30 - UPD_DESC_OFFSET);
    seal_image(img, new_size);
    CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    setup(5);
    memcpy(img, new_img, new_size);
    put32(img + UPD_DESC_OFFSET, UPD_DESC_MAGIC ^ 0x01000000);
    seal_image(img, new_size);
    CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    setup(5);
    memcpy(img, new_img, new_size);
    put32(img + UPD_DESC_OFFSET + 4, 0);
    seal_image(img, new_size);
    CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    static const uint32_t bad_keep[] = { 0, 0xffffffff, 0x10000231, 0x10008230, 0x10008000 + NEW_MAX + 1, 0x20000231 };
    for (unsigned i = 0; i < sizeof(bad_keep) / sizeof(bad_keep[0]); i++)
    {
        setup(5);
        memcpy(img, new_img, new_size);
        put32(img + UPD_DESC_OFFSET + 8, bad_keep[i]);
        seal_image(img, new_size);
        CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    }

    // A binary that was cut off before it was packaged: header and crc fit the short
    // file, the vectors are still in range, but the image says how long it was linked
    setup(5);
    memcpy(img, new_img, new_size);
    seal_image(img, new_size - 2000);
    CHECK(strcmp(send_image(img, new_size - 2000), "UPD;ERR;image\n") == 0);
    setup(5);
    memcpy(img, new_img, new_size);
    put32(img + UPD_DESC_SIZE, new_size + 4);
    seal_image(img, new_size);
    CHECK(strcmp(send_image(img, new_size), "UPD;ERR;image\n") == 0);
    CHECK(apply_calls == 0 && slot_is(old_img, OLD_SIZE) && rest_untouched() && !upd_marker_pending());

    // The first stage uses the same check: such an image in the slot is not started
    setup(5);
    memcpy(img, new_img, new_size);
    put32(img + UPD_DESC_OFFSET + 4, 0);
    seal_image(img, new_size);
    memcpy(fake_flash + UPD_APP_OFFSET, img, new_size);
    CHECK(!upd_boot_prepare() && fake_ops == 0);

    // The good one still goes through after all that
    setup(5);
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
}

static void test_timeout(void)
{
    setup(6);
    now = 5000;
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    now += UPD_TIMEOUT_MS - 1;
    upd_poll(now);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;receiving\n") == 0);
    // A data line starts the 30 s again, other lines do not
    CHECK(strcmp(data(new_img, 0, 100), "UPD;OK;100\n") == 0);
    now += UPD_TIMEOUT_MS - 1;
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;receiving\n") == 0);
    now += 1;
    upd_poll(now);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;idle\n") == 0);
    CHECK(strcmp(data(new_img, 100, 100), "UPD;ERR;state\n") == 0);
    // A data line that comes too late does not save the transfer
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    now += UPD_TIMEOUT_MS;
    CHECK(strcmp(data(new_img, 0, 100), "UPD;ERR;state\n") == 0);
    // After the timeout a new transfer works
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
    // A verified image waits for APPLY, it is not a transfer that stopped
    now += 10 * UPD_TIMEOUT_MS;
    upd_poll(now);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;verified\n") == 0);
    // The millisecond counter wraps after 49 days
    now = 0xffffff00;
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    now += 1000;
    CHECK(strcmp(data(new_img, 0, 100), "UPD;OK;100\n") == 0);
    now += UPD_TIMEOUT_MS;
    upd_poll(now);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;idle\n") == 0);
    now = 1000;
}

static void test_flash_error(void)
{
    // A page that does not take the data
    setup(7);
    CHECK(strcmp(begin(new_img, new_size), "UPD;OK;0\n") == 0);
    CHECK(strcmp(data(new_img, 0, 192), "UPD;OK;192\n") == 0);
    fake_fail_at = fake_ops + 1;            // erase, then the program that fails
    CHECK(strcmp(data(new_img, 192, 192), "UPD;ERR;flash\n") == 0);
    CHECK(strcmp(cmd("UPD_INFO"), "UPD;INFO;1;491520;192;idle\n") == 0);
    fake_fail_at = -1;
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);

    // The staged image changes between VERIFIED and APPLY
    fake_flash[UPD_STAGE_OFFSET + 3000] ^= 0x10;
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;ERR;flash\n") == 0);
    CHECK(apply_calls == 0 && slot_is(old_img, OLD_SIZE) && rest_untouched());

    // upd_apply itself checks again and changes nothing
    apply_for_real = true;
    upd_apply();
    CHECK(start_calls == 0 && fake_ops > 0 && slot_is(old_img, OLD_SIZE) && !upd_marker_pending());

    // A file that was received in full but refused at UPD_END (crc announced wrong) is
    // never installed, also not when the firmware slot goes bad later
    setup(7);
    char line[64];
    snprintf(line, sizeof(line), "UPD_BEGIN;%u;%08x", new_size, upd_crc32(0, new_img, new_size) ^ 1);
    CHECK(strcmp(cmd(line), "UPD;OK;0\n") == 0);
    for (uint32_t offset = 0; offset < new_size; offset += 192)
    {
        data(new_img, offset, new_size - offset < 192 ? (int)(new_size - offset) : 192);
    }
    CHECK(strcmp(cmd("UPD_END"), "UPD;ERR;crc\n") == 0);
    CHECK(upd_image_check(UPD_STAGE_OFFSET) == new_size);       // the bytes are a whole image
    fake_flash[UPD_APP_OFFSET + 4000] ^= 1;
    long ops = fake_ops;
    CHECK(!upd_boot_prepare() && fake_ops == ops && !slot_is(new_img, new_size));
}

static void test_first_stage(void)
{
    // Normal start: nothing is written
    setup(8);
    CHECK(upd_boot_prepare() && fake_ops == 0 && slot_is(old_img, OLD_SIZE));

    // A verified image that was not applied is not installed by a power cycle
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
    long ops = fake_ops;
    CHECK(upd_boot_prepare() && fake_ops == ops && slot_is(old_img, OLD_SIZE));

    // Marker set, power lost before the install: the first stage installs
    upd_marker_set();
    CHECK(upd_marker_pending());
    CHECK(upd_boot_prepare() && slot_is(new_img, new_size) && rest_untouched());
    // The new firmware reports, clears the marker, and does not report again
    CHECK(fw_start());
    CHECK(!upd_marker_pending() && !fw_start() && reported == 1);
    ops = fake_ops;
    CHECK(upd_boot_prepare() && fake_ops == ops && slot_is(new_img, new_size));

    // Power is lost after the report went out and before the marker is cleared (the
    // firmware clears it after the line, not before): the next start reports again
    setup(8);
    memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
    upd_marker_set();
    CHECK(upd_boot_prepare() && slot_is(new_img, new_size));
    CHECK(upd_marker_pending());
    reported++;                             // line out, power lost
    CHECK(upd_boot_prepare() && fw_start() && reported == 2);
    CHECK(upd_boot_prepare() && !fw_start() && reported == 2);

    // A new firmware that never clears the marker (it does not get that far) is
    // started UPD_TRIAL_MAX times by the first stage, then no more
    setup(8);
    memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
    upd_marker_set();
    for (int i = 0; i < UPD_TRIAL_MAX; i++)
    {
        CHECK(upd_boot_prepare() && slot_is(new_img, new_size));
    }
    ops = fake_ops;
    CHECK(!upd_boot_prepare() && !upd_boot_prepare() && fake_ops == ops);
    CHECK(rest_untouched() && slot_is(new_img, new_size));
    // One that does clear it is started for ever, and nothing is written for that
    setup(8);
    memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
    upd_marker_set();
    for (int i = 0; i < UPD_TRIAL_MAX - 1; i++)
    {
        CHECK(upd_boot_prepare());
    }
    CHECK(fw_start());
    ops = fake_ops;
    for (int i = 0; i < 3 * UPD_TRIAL_MAX; i++)
    {
        CHECK(upd_boot_prepare());
    }
    CHECK(fake_ops == ops);
    // The next update starts counting again
    make_image(new_img, new_size, 0x21);
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
    upd_marker_set();
    for (int i = 0; i < UPD_TRIAL_MAX; i++)
    {
        CHECK(upd_boot_prepare() && slot_is(new_img, new_size));
    }
    CHECK(!upd_boot_prepare());

    // A hand flash wins. Install interrupted (marker set, staged image good, slot half
    // written), then the .uf2 is flashed: slot rewritten, marker sector and the first
    // sector of the staging area erased, as tools/mkupd.py puts it into the .uf2.
    for (int trials = 0; trials <= UPD_TRIAL_MAX; trials += UPD_TRIAL_MAX)
    {
        setup(8);
        memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
        upd_marker_set();
        memcpy(fake_flash + UPD_APP_OFFSET, new_img, 5000);
        for (int i = 0; i < trials; i++)        // or: installed, and never confirmed
        {
            upd_boot_prepare();
        }
        CHECK(trials == 0 || !upd_boot_prepare());
        memset(fake_flash + UPD_APP_OFFSET, 0xff, 12288);
        memcpy(fake_flash + UPD_APP_OFFSET, old_img, OLD_SIZE);
        memset(fake_flash + UPD_MARK_OFFSET, 0xff, UPD_SECTOR_SIZE);
        memset(fake_flash + UPD_STAGE_OFFSET, 0xff, UPD_SECTOR_SIZE);
        ops = fake_ops;
        CHECK(upd_boot_prepare() && fake_ops == ops && slot_is(old_img, OLD_SIZE) && !fw_start());
        CHECK(rest_untouched());
    }

    // A marker that was only written in part is no marker
    for (int len = 0; len < 28; len++)
    {
        uint8_t full[UPD_PAGE_SIZE], part[UPD_PAGE_SIZE];
        setup(8);
        memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
        upd_marker_set();
        CHECK(upd_marker_pending());
        memcpy(full, fake_flash + UPD_MARK_OFFSET, UPD_PAGE_SIZE);
        memset(part, 0xff, UPD_PAGE_SIZE);
        memcpy(part, full, (size_t)len);
        memcpy(fake_flash + UPD_MARK_OFFSET, part, UPD_PAGE_SIZE);
        ops = fake_ops;
        CHECK(!upd_marker_pending());
        CHECK(upd_boot_prepare() && fake_ops == ops && slot_is(old_img, OLD_SIZE) && !fw_start());
    }

    // Marker for another image than the staged one does nothing
    setup(8);
    memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
    upd_marker_set();
    make_image(new_img, new_size, 0x99);
    memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
    CHECK(!upd_marker_pending());
    CHECK(upd_boot_prepare() && slot_is(old_img, OLD_SIZE));

    // Marker but the staged image is damaged: the old firmware starts
    setup(8);
    memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
    upd_marker_set();
    fake_flash[UPD_STAGE_OFFSET + 4000] ^= 1;
    ops = fake_ops;
    CHECK(upd_boot_prepare() && fake_ops == ops && slot_is(old_img, OLD_SIZE));

    // Firmware damaged, staged image good, no marker: nobody asked for that image to
    // be installed, so it is not. The first stage waits for a hand flash.
    setup(8);
    memcpy(fake_flash + UPD_STAGE_OFFSET, new_img, new_size);
    fake_flash[UPD_APP_OFFSET + 4000] ^= 1;
    CHECK(!upd_boot_prepare() && fake_ops == 0 && !slot_is(new_img, new_size));

    // Nothing to start
    setup(8);
    fake_flash[UPD_APP_OFFSET + 4000] ^= 1;
    CHECK(!upd_boot_prepare() && fake_ops == 0);
    setup(8);
    memset(fake_flash + UPD_APP_OFFSET, 0xff, UPD_APP_SIZE);
    CHECK(!upd_boot_prepare() && fake_ops == 0);

    // Flash of a board that ran the stock firmware, then the hand flash: junk where
    // the marker and the staging area are does not matter
    setup(8);
    for (uint32_t i = UPD_MARK_OFFSET; i < FAKE_FLASH_SIZE; i++)
    {
        fake_flash[i] = (uint8_t)(i * 13);
    }
    CHECK(upd_boot_prepare() && fake_ops == 0 && !fw_start());
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
    apply_for_real = true;
    CHECK(strcmp(cmd("UPD_APPLY"), "UPD;OK;APPLYING\n") == 0);
    CHECK(start_calls == 1 && slot_is(new_img, new_size) && rest_untouched() && fw_start());
}

// After a power loss: the first stage runs, itself losing power at every one of its
// flash operations once (cut2), and then has to start the old or the new firmware
static void check_boots(const uint8_t *snapshot, bool may_be_old, bool may_be_new, int *olds, int *news)
{
    for (volatile long cut2 = -1; ; cut2++)
    {
        memcpy(fake_flash, snapshot, FAKE_FLASH_SIZE);
        fake_ops = 0;
        fake_cut_at = cut2;
        bool ok;
        volatile bool cut = false;
        if (setjmp(fake_power_loss) == 0)
        {
            ok = upd_boot_prepare();
        }
        else
        {
            cut = true;
            fake_cut_at = -1;
            ok = upd_boot_prepare();
        }
        bool is_old = slot_is(old_img, OLD_SIZE);
        bool is_new = slot_is(new_img, new_size);
        CHECK(ok);
        CHECK(is_old != is_new);
        CHECK((is_old && may_be_old) || (is_new && may_be_new));
        CHECK(upd_image_check(UPD_APP_OFFSET) == (is_old ? OLD_SIZE : new_size));
        CHECK(rest_untouched());
        // The firmware that starts clears the marker, with power loss there as well
        long ops = fake_ops;
        fake_cut_at = ops;
        if (setjmp(fake_power_loss) == 0)
        {
            fw_start();
        }
        fake_cut_at = -1;
        CHECK(upd_boot_prepare() && slot_is(is_old ? old_img : new_img, is_old ? OLD_SIZE : new_size));
        if (is_old) (*olds)++; else (*news)++;
        if (cut2 >= 0 && !cut)
        {
            break;
        }
    }
}

static void test_power_loss(void)
{
    static uint8_t snapshot[FAKE_FLASH_SIZE];
    int olds = 0, news = 0;
    volatile int cuts = 0;

    // Variants: marker sector blank or used before, new image smaller or larger than the old one
    for (volatile int variant = 0; variant < 4; variant++)
    {
        for (volatile long cut = 0; ; cut++)
        {
            setup(100 + (uint32_t)cut);
            if (variant & 1)
            {
                upd_marker_clear();
            }
            if (variant & 2)
            {
                new_size = 4096 + 300;
                make_image(new_img, new_size, 0x42);
            }
            CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
            apply_for_real = true;
            long first_op = fake_ops;
            long marker_ops = (variant & 1) ? 2 : 1;
            fake_cut_at = first_op + cut;
            if (setjmp(fake_power_loss) == 0)
            {
                CHECK(strcmp(cmd("UPD_APPLY"), "UPD;OK;APPLYING\n") == 0);
                // No power loss any more: the install went through and the firmware was started
                CHECK(start_calls == 1 && slot_is(new_img, new_size) && rest_untouched());
                CHECK(fake_ops - first_op == cut);
                break;
            }
            cuts++;
            CHECK(start_calls == 0);
            memcpy(snapshot, fake_flash, FAKE_FLASH_SIZE);
            // Before the marker is complete the old firmware stays, after it the new one comes
            check_boots(snapshot, cut < marker_ops, cut >= marker_ops - 1, &olds, &news);
        }
    }
    printf("power loss during install: %d points, %d restarts checked, %d started the old firmware, %d the new one\n",
           cuts, olds + news, olds, news);
    CHECK(cuts > 100 && olds > 0 && news > 0);

    // Power loss while an image is received: always the old firmware
    olds = news = cuts = 0;
    for (volatile long cut = 0; ; cut++)
    {
        setup(500 + (uint32_t)cut);
        fake_cut_at = cut;
        if (setjmp(fake_power_loss) == 0)
        {
            CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
            break;
        }
        cuts++;
        memcpy(snapshot, fake_flash, FAKE_FLASH_SIZE);
        check_boots(snapshot, true, false, &olds, &news);
    }
    printf("power loss during transfer: %d points, %d restarts checked, all started the old firmware\n", cuts, olds);
    CHECK(cuts > 30 && news == 0);
}

// Two builds of the same base version, installed in both orders and over themselves: no
// version is compared, by the updater or by the first stage
static void set_version(uint8_t *img, uint32_t size, const char *full)
{
    memset(img + UPD_DESC_VERSION, 0, 16);
    memcpy(img + UPD_DESC_VERSION, full, 9);
    memset(img + UPD_FULL_VERSION, 0, 32);
    strcpy((char *)img + UPD_FULL_VERSION, full);
    seal_image(img, size);
}

static void test_no_order(void)
{
    static const char *const early = "0.2.0-dev202601010000", *const late = "0.2.0-dev202601020000";
    const char *const pairs[][2] = { { late, early }, { early, late }, { late, late } };
    for (int i = 0; i < 6; i++)
    {
        const char *before = pairs[i / 2][0], *after = pairs[i / 2][1];
        setup(200 + (uint32_t)i);
        set_version(old_img, OLD_SIZE, before);
        set_version(new_img, new_size, after);
        memcpy(fake_flash + UPD_APP_OFFSET, old_img, OLD_SIZE);
        CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
        CHECK(strcmp((char *)fake_flash + UPD_APP_OFFSET + UPD_FULL_VERSION, before) == 0);
        if (i % 2 == 0)
        {
            apply_for_real = true;
            CHECK(strcmp(cmd("UPD_APPLY"), "UPD;OK;APPLYING\n") == 0 && start_calls == 1);
        }
        else
        {
            upd_marker_set();       // power lost right after this: the first stage installs
            CHECK(upd_boot_prepare());
        }
        CHECK(slot_is(new_img, new_size) && rest_untouched() && fw_start());
        CHECK(strcmp((char *)fake_flash + UPD_APP_OFFSET + UPD_FULL_VERSION, after) == 0);
        CHECK(upd_boot_prepare() && slot_is(new_img, new_size));
    }
}

static void test_settings(void)
{
    // Settings written by the stock firmware are read, through a whole update
    setup(9);
    flash_store_init();
    CHECK(get_power_state() == POWER_ON && get_restore_mode() == RESTORE_MODE_LAST_STATE);
    CHECK(strcmp(send_image(new_img, new_size), "UPD;OK;VERIFIED\n") == 0);
    apply_for_real = true;
    cmd("UPD_APPLY");
    CHECK(start_calls == 1 && fw_start());
    flash_store_init();
    CHECK(get_power_state() == POWER_ON && get_restore_mode() == RESTORE_MODE_LAST_STATE);

    // And written as before: next free entry, the neighbours stay
    set_power_state(POWER_OFF);
    CHECK(fake_flash[512 * 1024 + 512] == POWER_OFF && fake_flash[512 * 1024 + 513] == RESTORE_MODE_LAST_STATE);
    CHECK(memcmp(fake_flash + 512 * 1024, settings, 512) == 0);
    CHECK(slot_is(new_img, new_size));
    for (int i = 0; i < 40; i++)            // through the erase of the full sector
    {
        set_power_state(i & 1);
    }
    flash_store_init();
    CHECK(get_power_state() == POWER_ON && get_restore_mode() == RESTORE_MODE_LAST_STATE);
    CHECK(slot_is(new_img, new_size) && upd_boot_prepare() && !upd_marker_pending());
    CHECK(memcmp(fake_flash + UPD_STAGE_OFFSET, new_img, new_size) == 0);

    // No settings yet: the defaults of the stock firmware
    setup(9);
    memset(fake_flash + 512 * 1024, 0xff, UPD_SECTOR_SIZE);
    flash_store_init();
    CHECK(get_power_state() == POWER_OFF && get_restore_mode() == RESTORE_MODE_OFF);
}

int main(void)
{
    test_crc32();
    test_base64();
    test_numbers();
    test_lines();
    test_transfer();
    test_offsets();
    test_states();
    test_refused_images();
    test_timeout();
    test_flash_error();
    test_first_stage();
    test_power_loss();
    test_no_order();
    test_settings();
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
