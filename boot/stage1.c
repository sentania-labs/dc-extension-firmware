// First stage: sits at the start of flash, is only written by a hand flash and never
// by an update. It finishes an install that lost power, checks the firmware and
// starts it. It does not touch any pin.

#include "pico/bootrom.h"
#include "update_image.h"

int main()
{
    if (upd_boot_prepare())
    {
        upd_start_app();
    }

    // No firmware and nothing to install: wait for a hand flash over USB
    reset_usb_boot(0, 0);
}
