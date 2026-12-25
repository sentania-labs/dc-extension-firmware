#ifndef UART_UPDATE_H
#define UART_UPDATE_H

#include <stdint.h>
#include <stdbool.h>

#define UPD_PROTO       1
#define UPD_CHUNK_SIZE  192     // raw bytes per UPD_DATA line
#define UPD_LINE_SIZE   288
#define UPD_TIMEOUT_MS  30000

// Every received character goes here (interrupt context). True if the line it belongs
// to is not for the other command handling: an update command, or an empty line (the
// KVM sends one in front of every command).
bool upd_rx_char(char ch);

// True from UPD_BEGIN until the transfer is over. Nothing in the UART interrupt may
// wait then (USB output), the receive FIFO is 32 characters.
bool upd_active(void);

// Main loop: runs a received update command and the transfer timeout
void upd_poll(uint32_t now_ms);

// Provided by the firmware
void upd_send(const char *line);
void upd_before_apply(void);        // right before UPD_APPLY is acknowledged, bounded: the KVM waits
void upd_apply_staged(void);

#endif // UART_UPDATE_H
