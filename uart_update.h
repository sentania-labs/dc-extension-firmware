#ifndef UART_UPDATE_H
#define UART_UPDATE_H

#include <stdint.h>
#include <stdbool.h>

#define UPD_PROTO       1
#define UPD_CHUNK_SIZE  192     // raw bytes per UPD_DATA line
#define UPD_LINE_SIZE   288
#define UPD_TIMEOUT_MS  30000

// Every received character goes here (interrupt context). True while the current
// line is an update command, such a line is not for the other command handling.
bool upd_rx_char(char ch);

// Main loop: runs a received update command and the transfer timeout
void upd_poll(uint32_t now_ms);

// True once after the start that follows an install
bool upd_boot_finish(void);

// Provided by the firmware
void upd_send(const char *line);
void upd_apply_staged(void);

#endif // UART_UPDATE_H
