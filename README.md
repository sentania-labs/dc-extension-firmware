<div align="center">
    <img alt="JetKVM logo" src="https://jetkvm.com/logo-blue.png" height="28">

### DC Power Extension Firmware

[Discord](https://jetkvm.com/discord) | [Website](https://jetkvm.com) | [Issues](https://github.com/jetkvm/cloud-api/issues) | [Docs](https://jetkvm.com/docs)

[![Twitter](https://img.shields.io/twitter/url/https/twitter.com/jetkvm.svg?style=social&label=Follow%20%40JetKVM)](https://twitter.com/jetkvm)

</div>

This is a power monitoring and control module for the JetKVM platform, built on the Raspberry Pi RP2040, the same chip as the Raspberry Pi Pico.

## Features
- Voltage, current, and power measurements via INA219 sensor
- Power state control through UART interface
- Reports for the JetKVM: start history (power losses), voltage range, sags, peak current, energy, whether the load followed the last power command

If you've found an issue and want to report it, please check our [Issues](https://github.com/jetkvm/dc-extension-firmware/issues) page. Make sure the description contains information about the firmware version you're using, your hardware setup, and a clear explanation of the steps to reproduce the issue.

## Firmware update

The firmware can be updated by the JetKVM over the UART, without a reset and without a change of the power output. For this the flash holds a small first stage in front of the firmware:

| Flash offset | Size | Content |
|---|---|---|
| `0x000000` | 32 KB | first stage (`boot/stage1.c`), only written by a hand flash |
| `0x008000` | 480 KB | firmware |
| `0x080000` | 4 KB | stored settings |
| `0x081000` | 4 KB | install marker: set by `UPD_APPLY`, cleared by the new firmware when it runs |
| `0x082000` | 480 KB | staging area for a received update |
| `0x0fa000` | 16 KB | counters and start history (`stats.c`) |

The build makes two files:

- `jetkvm-dc-<version>.uf2`: first stage and firmware, for a flash by hand (hold the boot button while plugging in USB, copy the file). It also erases the install marker and the start of the staging area, so what is flashed by hand is what runs afterwards. The stored settings are kept. Do this with the server off: a hand flash resets the chip, and the power output is expected to be off until the firmware runs again.
- `jetkvm-dc-<version>.upd`: the firmware alone, for updates over the UART.

Only an image that was verified and for which `UPD_APPLY` was sent is ever installed. An image has to say that it is the firmware of this board and that its start-up keeps the power output through the update (`upd_desc` in `jetkvm-dc.c`); the build checks that this is true. A new firmware that never comes up is started 5 times by the first stage, then the board waits in USB boot mode for a flash by hand.

`tools/upd_send.py` sends a `.upd` file the way the JetKVM does. `make -C test` runs the host tests.

## Reports

Commands and replies are ASCII lines on the UART, like the others. Every reply starts with `STAT;`. The firmware only reports, nothing of this changes the power output. Firmware without the reports, the stock one among them, does not answer: ask `STAT_INFO` to find out, not the version.

| Command | Reply |
|---|---|
| `STAT_INFO` | `STAT;INFO;<protocol>;<sample ms>;<save s>;<starts kept>;<sag %>;<load floor mA>;<load window ms>` |
| `STAT_STARTS` | `STAT;STARTS;<starts>;<power-on starts>;<entries>;<uptime s>` |
| `STAT_START;<i>` | `STAT;START;<i>;<number>;<power, run, watchdog, jump or other>;<s the run before lasted>`, 0 is the newest |
| `STAT_RANGE;CLEAR`, `STAT_RANGE;START` | `STAT;RANGE;<which>;<min mV>;<max mV>;<max mA>;<sags>;<sag now>` since the last clear or this start |
| `STAT_ENERGY` | `STAT;ENERGY;<mWh>;<s covered>` |
| `STAT_LOAD` | `STAT;LOAD;<on, off or none>;<waiting, confirmed, unconfirmed or unknown>;<mA>;<s ago>` |
| `STAT_CLEAR` | `STAT;OK;CLEAR`: energy and the range since the last clear begin anew |
| `UPD_LAST` | `STAT;UPD_LAST;<none, jump, finished or failed>;<starts by the first stage>` |

`-1` means not known. Voltage and current are sampled every 5 ms. A sag is a sample below 90 % of the usual voltage (an average over about a minute) while the output is on.

The counters are saved to flash at least every 10 minutes, at every start, before an update, and within a minute after a sag or a clear. That is about 53,500 records of 128 bytes a year over four sectors, 4,200 erases of each sector in ten years. With a sag in every single minute it would be 41,000. Typical flash parts are rated for 100,000.

# Development

The firmware is written in C using the Raspberry Pi Pico SDK. Knowledge of C programming and embedded systems is recommended. To get started, see [Getting Started with the Raspberry Pi Pico-Series](https://rptl.io/pico-get-started) for information on how to install the SDK and build the project.

A build is named after the stock firmware it is based on and the time it was built: `0.2.0-dev<UTC yyyymmddHHMM>`. Plain `0.2.0` is the stock firmware, no build of this source has that name. CI on a branch or pull request takes the time of the build, a git tag of this form builds exactly its name. A local build is `0.2.0-dev0` unless it gets `cmake -DJETKVM_VERSION_SUFFIX=-dev<time>`. The base version is in `CMakeLists.txt`. Versions are never compared: any valid image can be installed over any other, newer or older.

The firmware is linked for the slot behind the first stage (`memmap_app.ld`). Do not flash `jetkvm-dc.elf` or `jetkvm-dc.bin` on their own to a board without the first stage, use the `.uf2`. The start-up code runs its own early resets in the place of `runtime_init_early_resets` of the pico-sdk (see `pwr_keep_early_resets` in `jetkvm-dc.c`); the build is checked with pico-sdk 2.0.0 and 2.3.1.
