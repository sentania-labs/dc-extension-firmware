#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/binary_info.h"
#include "hardware/watchdog.h"
#include "hardware/structs/vreg_and_chip_reset.h"
#include "hardware/uart.h"
#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/resets.h"
#include "pico/runtime_init.h"
#include "hardware/sync.h"
#include "driver_ina219.h"
#include "flash_store.h"
#include "stats.h"
#include "uart_update.h"
#include "update_image.h"

#define UART_ID uart0
#define BAUD_RATE 115200

#define UART_TX_PIN 16
#define UART_RX_PIN 17

#define PWR_PIN 4

#define INA219_I2C_SDA_PIN 8
#define INA219_I2C_SCL_PIN 9

#ifdef PICO_PROGRAM_NAME
#define JETKVM_NAME PICO_PROGRAM_NAME
#else
#define JETKVM_NAME "jetkvm-dc"
#endif

#ifdef PICO_PROGRAM_VERSION_STRING
#define JETKVM_VERSION PICO_PROGRAM_VERSION_STRING
#else
#define JETKVM_VERSION "unknown"
#endif

#ifndef JETKVM_DESC_VERSION
#define JETKVM_DESC_VERSION JETKVM_VERSION
#endif

#ifdef PICO_PROGRAM_BUILD_DATE
#define JETKVM_BUILD_DATE PICO_PROGRAM_BUILD_DATE
#else
#define JETKVM_BUILD_DATE __DATE__
#endif

static const char *gpio_irq_str[] = {
    "LEVEL_LOW",  // 0x1
    "LEVEL_HIGH", // 0x2
    "EDGE_FALL",  // 0x4
    "EDGE_RISE"   // 0x8
};

void gpio_event_string(char *buf, uint32_t events)
{
    for (uint i = 0; i < 4; i++)
    {
        uint mask = (1 << i);
        if (events & mask)
        {
            // Copy this event string into the user string
            const char *event_str = gpio_irq_str[i];
            while (*event_str != '\0')
            {
                *buf++ = *event_str++;
            }
            events &= ~mask;

            // If more events add ", "
            if (events)
            {
                *buf++ = ',';
                *buf++ = ' ';
            }
        }
    }
    *buf++ = '\0';
}

static char event_str[128];

void gpio_callback(uint gpio, uint32_t events)
{
    gpio_event_string(event_str, events);
    printf("GPIO %d %s\n", gpio, event_str);
}

#define UART_BUF_SIZE 128
static char uart_buf[UART_BUF_SIZE];
static int uart_buf_pos = 0;

void set_power_pin(bool value){
    gpio_put(PWR_PIN, value);
    stats_power_command(value);
    set_power_state(value);
}

void uart_send_version() {
    char version_str[128];
    snprintf(
        version_str,
        sizeof(version_str),
        "EXTVER;%s;%s\n",
        JETKVM_NAME,
        JETKVM_VERSION,
        JETKVM_BUILD_DATE
    );
    uart_puts(UART_ID, version_str);
}

void on_uart_line(const char *line)
{
    // No output to USB from the interrupt while an update is received: it can wait
    // for the host, and the UART receive FIFO overflows meanwhile
    bool quiet = upd_active();

    if (!quiet) {
        printf("UART LINE: %s\n", line);
    }
    if (strcmp(line, "PWR_ON\n") == 0) {
        set_power_pin(1);
        if (!quiet) {
            printf("Power ON\n");
        }
    }
    else if (strcmp(line, "PWR_OFF\n") == 0) {
        set_power_pin(0);
        if (!quiet) {
            printf("Power OFF\n");
        }
    }
    else if (strcmp(line, "RESTORE_MODE_OFF\n") == 0) {
        set_restore_mode(RESTORE_MODE_OFF);
    }
    else if (strcmp(line, "RESTORE_MODE_ON\n") == 0) {
        set_restore_mode(RESTORE_MODE_ON);
    }
    else if (strcmp(line, "RESTORE_MODE_LAST_STATE\n") == 0) {
        set_restore_mode(RESTORE_MODE_LAST_STATE);
    } else if (strcmp(line, "VERSION\n") == 0) {
        uart_send_version();
    }
}

void upd_send(const char *line)
{
    uart_puts(UART_ID, line);
}

void stats_send(const char *line)
{
    uart_puts(UART_ID, line);
}

// Installs the staged firmware and starts it. The power pin is not touched and
// nothing may interrupt: the interrupt handlers are in the flash that is rewritten.
void upd_apply_staged()
{
    uart_tx_wait_blocking(UART_ID);
    stats_before_apply(time_us_64());
    uint32_t ints = save_and_disable_interrupts();
    upd_apply();
    restore_interrupts(ints);
}

// When the last character of an update command arrived
static volatile uint32_t upd_rx_ms;

void on_uart_rx()
{
    while (uart_is_readable(UART_ID))
    {
        uint8_t ch = uart_getc(UART_ID);
        bool not_for_us = upd_rx_char(ch);
        if (not_for_us)
        {
            upd_rx_ms = to_ms_since_boot(get_absolute_time());
        }
        not_for_us |= stats_rx_char(ch);

        if (uart_buf_pos < UART_BUF_SIZE - 1)
        {
            uart_buf[uart_buf_pos++] = ch;
        }

        if (ch == '\n' || uart_buf_pos >= UART_BUF_SIZE - 1)
        {
            uart_buf[uart_buf_pos] = '\0';
            if (!not_for_us)
            {
                on_uart_line(uart_buf);
            }
            uart_buf_pos = 0;
        }
    }
}

static ina219_handle_t ina219;

// A sensor or bus that does not answer must not stop the main loop (update commands
// and the transfer timeout run there). A transfer takes well under 1 ms.
#define INA219_I2C_TIMEOUT_US 20000

// For the samples between two readings (sample_poll)
#define INA219_ADDR     0x40
#define INA219_REG_BUS  0x02
#define INA219_REG_AMPS 0x04

uint8_t ina219_i2c_read(uint8_t addr, uint8_t reg, uint8_t *buf, uint16_t len) {
    printf("ina219: i2c read %d bytes from reg 0x%02x addr %d\n", len, reg, addr);
    int ret = i2c_write_timeout_us(i2c0, addr, &reg, 1, true, INA219_I2C_TIMEOUT_US);
    if (ret < 0) {
        printf("ina219: i2c write failed with error %d\n", ret);
        return 1;
    }
    ret = i2c_read_timeout_us(i2c0, addr, buf, len, false, INA219_I2C_TIMEOUT_US);
    if (ret < 0) {
        printf("ina219: i2c read failed with error %d\n", ret);
        return 1;
    }
    return 0;
}

uint8_t ina219_i2c_write(uint8_t addr, uint8_t reg, uint8_t *buf, uint16_t len) {
    uint8_t tmp_buf[len + 1];
    tmp_buf[0] = reg;
    memcpy(&tmp_buf[1], buf, len);
    int ret = i2c_write_timeout_us(i2c0, addr, tmp_buf, len + 1, false, INA219_I2C_TIMEOUT_US);
    if (ret < 0) {
        return 1;
    }
    return 0;
}

uint8_t ina219_i2c_init() {
    i2c_init(i2c0, 100000);
    gpio_set_function(INA219_I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(INA219_I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(INA219_I2C_SDA_PIN);
    gpio_pull_up(INA219_I2C_SCL_PIN);
    return 0;
}

uint8_t ina219_i2c_deinit() {
    // i2c_deinit(i2c_default);
    return 0;
}

// The driver wants a debug print function that returns nothing
void ina219_debug_print(const char *const fmt, ...) {
    va_list args;

    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
}

uint8_t power_init() {
    uint8_t res;

    // Initialize handle
    DRIVER_INA219_LINK_INIT(&ina219, ina219_handle_t);

    // Link functions
    DRIVER_INA219_LINK_IIC_INIT(&ina219, ina219_i2c_init);
    DRIVER_INA219_LINK_IIC_DEINIT(&ina219, ina219_i2c_deinit); 
    DRIVER_INA219_LINK_IIC_READ(&ina219, ina219_i2c_read);
    DRIVER_INA219_LINK_IIC_WRITE(&ina219, ina219_i2c_write);
    DRIVER_INA219_LINK_DELAY_MS(&ina219, sleep_ms);
    DRIVER_INA219_LINK_DEBUG_PRINT(&ina219, ina219_debug_print);

ina219_i2c_init();
    // Set I2C address
    res = ina219_set_addr_pin(&ina219, 0x40);
    if (res != 0) {
        printf("ina219: set addr pin failed \n");
        return res;
    }
    /* set the r */
    res = ina219_set_resistance(&ina219, 0.01);
    if (res != 0)
    {
        printf("ina219: set resistance failed.\n");
        return res;
    }
    
    /* init */
    res = ina219_init(&ina219);
    if (res != 0)
    {
        printf("ina219: init failed.\n");
        return res;
    }
    
    /* set bus voltage range */
    res = ina219_set_bus_voltage_range(&ina219, INA219_BUS_VOLTAGE_RANGE_32V);
    if (res != 0)
    {
        printf("ina219: set bus voltage range failed.\n");        
        return res;
    }
    
    /* set bus voltage adc mode */
    res = ina219_set_bus_voltage_adc_mode(&ina219, INA219_ADC_MODE_12_BIT_1_SAMPLES);
    if (res != 0)
    {
        printf("ina219: set bus voltage adc mode failed.\n");
        return res;
    }

    /* set shunt voltage adc mode */
    res = ina219_set_shunt_voltage_adc_mode(&ina219, INA219_ADC_MODE_12_BIT_1_SAMPLES);
    if (res != 0)
    {
        printf("ina219: set shunt voltage adc mode failed.\n");        
        return res;
    }
    
    /* set shunt bus voltage continuous */
    res = ina219_set_mode(&ina219, INA219_MODE_SHUNT_BUS_VOLTAGE_CONTINUOUS);
    if (res != 0)
    {
        printf("ina219: set mode failed.\n");
        return res;
    }
    
    /* set pga */
    res = ina219_set_pga(&ina219, INA219_PGA_160_MV);
    if (res != 0)
    {
        printf("ina219: set pga failed.\n");        
        return res;
    }
    
    uint16_t calibration;
    /* calculate calibration */
    res = ina219_calculate_calibration(&ina219, (uint16_t *)&calibration);
    if (res != 0)
    {
        printf("ina219: calculate calibration failed.\n");
        return res;
    }
    
    /* set calibration */
    res = ina219_set_calibration(&ina219, calibration);
    if (res != 0)
    {
        printf("ina219: set calibration failed.\n");
        return res;
    }

    return 0;
}

static bool power_ready;            // power_init() went through
static int sample_errors;           // in a row, sampling stops at SAMPLE_ERRORS_MAX
static uint64_t next_sample_us;

#define SAMPLE_ERRORS_MAX 2
#define SAMPLE_TIME_US    2500      // a sample takes about 1 ms, it must not delay a reading

// Registers of the sensor to units: bus voltage 4 mV per bit from bit 3, current
// 160 mV / 10 mOhm / 32768 = 488.28125 uA per bit (see power_init). "seq" is
// stats_power_seq() from before the read: if the output was switched during the read
// the values belong to neither state.
static void sample_done(uint8_t seq, uint16_t bus_mv, int16_t current_raw)
{
    bool out_on = gpio_get(PWR_PIN);
    if (seq == stats_power_seq())
    {
        stats_sample(time_us_64(), out_on, bus_mv, (int32_t)current_raw * 15625 / 32);
    }
}

// Reads one register without a line on the debug output
static bool sample_register(uint8_t reg, uint16_t *value)
{
    uint8_t buf[2];
    if (i2c_write_timeout_us(i2c0, INA219_ADDR, &reg, 1, true, INA219_I2C_TIMEOUT_US) != 1 ||
        i2c_read_timeout_us(i2c0, INA219_ADDR, buf, 2, false, INA219_I2C_TIMEOUT_US) != 2)
    {
        return false;
    }
    *value = (uint16_t)(buf[0] << 8 | buf[1]);
    return true;
}

// Samples between two readings. The power register is not read: that would clear the
// "conversion ready" bit the next reading checks. A sensor that does not answer costs
// time, so sampling stops then until a reading went through again.
static void sample_poll(int64_t until_reading_us)
{
    uint64_t now = time_us_64();
    uint16_t bus, current;

    if (!power_ready || sample_errors >= SAMPLE_ERRORS_MAX || now < next_sample_us || until_reading_us < SAMPLE_TIME_US)
    {
        return;
    }
    next_sample_us += STATS_SAMPLE_US;
    if (next_sample_us <= now)
    {
        next_sample_us = now + STATS_SAMPLE_US;
    }

    uint8_t seq = stats_power_seq();
    if (!sample_register(INA219_REG_BUS, &bus) || !sample_register(INA219_REG_AMPS, &current))
    {
        sample_errors++;
        return;
    }
    sample_errors = 0;
    if (!(bus & 1))                 // math overflow: the current is not valid
    {
        sample_done(seq, (uint16_t)((bus >> 3) * 4), (int16_t)current);
    }
}

uint8_t ina219_basic_read(float *mV, float *mA, float *mW)
{
    uint8_t res;
    int16_t s_raw;
    uint16_t u_raw;
    uint8_t seq = stats_power_seq();

    /* read bus voltage */
    res = ina219_read_bus_voltage(&ina219, (uint16_t *)&u_raw, mV);
    if (res != 0)
    {
        return 1;
    }
    
    /* read current */
    res = ina219_read_current(&ina219, (int16_t *)&s_raw, mA);
    if (res != 0)
    {
        return 1;
    }
    sample_done(seq, (uint16_t)(u_raw * 4), s_raw);
    
    /* read power */
    res = ina219_read_power(&ina219, (uint16_t *)&u_raw, mW);
    if (res != 0)
    {
        return 1;
    }
    
    return 0;
}

// True if this firmware was started by an update and not by a reset: the power pin
// is still driven by the firmware before. Any reset clears the output enable.
static bool pwr_pin_held;

// Runs in the place of runtime_init_early_resets of the SDK (which is not registered,
// PICO_RUNTIME_SKIP_INIT_EARLY_RESETS in CMakeLists.txt). Same as there, but the pin
// registers (IO_BANK0, PADS_BANK0) are left out of the reset while the power pin is held.
static void pwr_keep_early_resets(void)
{
    uint32_t keep = RESETS_RESET_IO_QSPI_BITS | RESETS_RESET_PADS_QSPI_BITS |
                    RESETS_RESET_PLL_USB_BITS | RESETS_RESET_USBCTRL_BITS |
                    RESETS_RESET_SYSCFG_BITS | RESETS_RESET_PLL_SYS_BITS;

    pwr_pin_held = !(resets_hw->reset & (RESETS_RESET_IO_BANK0_BITS | RESETS_RESET_PADS_BANK0_BITS)) &&
                   (sio_hw->gpio_oe & (1u << PWR_PIN)) &&
                   gpio_get_function(PWR_PIN) == GPIO_FUNC_SIO;
    if (pwr_pin_held)
    {
        keep |= RESETS_RESET_IO_BANK0_BITS | RESETS_RESET_PADS_BANK0_BITS;
    }
    reset_block_mask(~keep);
    unreset_block_mask_wait_blocking(RESETS_RESET_BITS & ~(
        RESETS_RESET_ADC_BITS | RESETS_RESET_RTC_BITS |
        RESETS_RESET_SPI0_BITS | RESETS_RESET_SPI1_BITS |
        RESETS_RESET_UART0_BITS | RESETS_RESET_UART1_BITS |
        RESETS_RESET_USBCTRL_BITS));
}

PICO_RUNTIME_INIT_FUNC_HW(pwr_keep_early_resets, PICO_RUNTIME_INIT_EARLY_RESETS);

// What this firmware says about itself in its update image. The updater and the first
// stage refuse an image without it. It names the function above, so it cannot be
// built without it; tools/check_image.py checks the rest in the build.
// The version field in the descriptor has 16 characters and cannot grow (the first stage
// of boards in use reads what is behind it). A development build has a longer version: it
// says "x.y.z-dev" there, and in full in the field behind the descriptor.
_Static_assert(sizeof(JETKVM_DESC_VERSION) <= 16, "version string too long for the update image");
_Static_assert(sizeof(JETKVM_VERSION) <= 32, "version string too long for the update image");
static const upd_desc_t upd_desc __attribute__((section(".upd_desc"), used)) = {
    UPD_DESC_MAGIC,
    UPD_DESC_KEEPS_PWR,
    pwr_keep_early_resets,
    JETKVM_DESC_VERSION
};
static const char upd_version[32] __attribute__((section(".upd_version"), used)) = JETKVM_VERSION;

// After a reset the pin gets its stored state, level first and then the driver.
// After an update it is left as it is.
static void power_pin_restore()
{
    flash_store_init();
    if (pwr_pin_held)
    {
        return;
    }
    uint8_t restore_mode = get_restore_mode();
    if (restore_mode == RESTORE_MODE_LAST_STATE){
        uint8_t last_power_state = get_power_state();
        gpio_put(PWR_PIN, last_power_state);
    } else {
        gpio_put(PWR_PIN, restore_mode);
    }
    gpio_set_dir(PWR_PIN, GPIO_OUT);
    gpio_set_function(PWR_PIN, GPIO_FUNC_SIO);
}

// Why this firmware was started, for the start history. The watchdog comes before the
// reset reason of the chip: that one keeps its value through a watchdog reset.
static stats_start_t start_kind()
{
    uint32_t chip = vreg_and_chip_reset_hw->chip_reset;
    if (pwr_pin_held)
    {
        return STATS_START_JUMP;
    }
    if (watchdog_caused_reboot())
    {
        return STATS_START_WATCHDOG;
    }
    if (chip & VREG_AND_CHIP_RESET_CHIP_RESET_HAD_POR_BITS)
    {
        return STATS_START_POWER;
    }
    if (chip & VREG_AND_CHIP_RESET_CHIP_RESET_HAD_RUN_BITS)
    {
        return STATS_START_RUN;
    }
    return STATS_START_OTHER;
}

#define REPLY_TIME_US   15000       // no reply so close to the next reading that it is late
#define SAVE_TIME_US    600000      // a sector erase takes at most 400 ms

// Commands and saves of the reports, in the time between two readings
static void stats_task(int64_t until_reading_us)
{
    if (until_reading_us >= REPLY_TIME_US)
    {
        stats_poll(time_us_64());
    }
    // A save turns the interrupts off for some ms, a few times a day for about 50 ms. A
    // short command waits in the UART FIFO that long, a data line of an update does not.
    uint32_t last_rx = upd_rx_ms;       // before the clock: the interrupt may set it any time
    bool transfer = upd_active() && to_ms_since_boot(get_absolute_time()) - last_rx < UPD_TIMEOUT_MS;
    if (until_reading_us >= SAVE_TIME_US && !transfer)
    {
        stats_save_if_due(time_us_64());
    }
}

int main()
{
    power_pin_restore();

    sleep_ms(1000);

    stdio_init_all();

    if (watchdog_caused_reboot())
    {
        printf("Rebooted by Watchdog!\n");
    }

    // watchdog_enable(8388, true);

    printf("Initing!\n");

    gpio_set_function(UART_TX_PIN, UART_FUNCSEL_NUM(UART_ID, UART_TX_PIN));
    gpio_set_function(UART_RX_PIN, UART_FUNCSEL_NUM(UART_ID, UART_RX_PIN));

    uart_init(UART_ID, BAUD_RATE);
    uart_set_hw_flow(UART_ID, false, false);
    uart_set_format(UART_ID, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(UART_ID, true);
    int UART_IRQ = UART_ID == uart0 ? UART0_IRQ : UART1_IRQ;
    irq_set_exclusive_handler(UART_IRQ, on_uart_rx);
    irq_set_enabled(UART_IRQ, true);
    uart_set_irq_enables(UART_ID, true, false);

    // First start of a firmware that came over the UART: report, and only when the
    // line is out clear the marker. A power cut in between sends it again.
    // The marker also says how this firmware got here, so that is noted in between.
    bool installed = upd_marker_pending();
    if (installed)
    {
        uart_send_version();
        uart_tx_wait_blocking(UART_ID);
    }
    stats_init(start_kind(), time_us_64());
    if (installed)
    {
        upd_marker_clear();
    }

    power_ready = power_init() == 0;

    float voltage;
    float current;
    float power;

    while (true)
    {
        watchdog_update();

        printf("Uptime: %llu s\n", time_us_64() / 1000000);
        if (ina219_basic_read(&voltage, &current, &power) == 0) {
            int power_state = gpio_get(PWR_PIN);
            uint8_t restore_mode = get_restore_mode();

            printf("Power state: %d\n", power_state);
            printf("Voltage: %.2f mV\n", voltage);
            printf("Current: %.2f mA\n", current);
            printf("Power: %.2f mW\n", power);
            char uart_msg[128];
            snprintf(uart_msg, sizeof(uart_msg), "%d;%.2f;%.2f;%.2f;%d\n", power_state, voltage, current, power, restore_mode);
            uart_puts(UART_ID, uart_msg);
            sample_errors = 0;
        } else {
            printf("Error reading INA219\n");
            uart_puts(UART_ID, "Error reading INA219\n");
        }

        absolute_time_t next_reading = make_timeout_time_ms(1000);
        while (!time_reached(next_reading))
        {
            upd_poll(to_ms_since_boot(get_absolute_time()));
            sample_poll(absolute_time_diff_us(get_absolute_time(), next_reading));
            stats_task(absolute_time_diff_us(get_absolute_time(), next_reading));
            sleep_ms(1);
        }
    }
}
