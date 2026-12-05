# Building the PTP Grandmaster for the Waveshare ESP32-P4-ETH

Local notes for this checkout (ESP-IDF v6.1.1, ESP32-P4 rev v3.2).

## Build and flash

```sh
source ~/.espressif/tools/activate_idf_v6.1.1.sh
cd ~/Projects/esp32/GNSSTimeServer/src/PTP/Master
idf.py set-target esp32p4        # only needed once / after deleting build/ or sdkconfig
idf.py build
idf.py -p /dev/cu.usbmodem5C940406941 flash monitor
```

- `monitor` shows the console log (exit with `Ctrl-]`).
- If anything else holds the serial port (`screen`, `mpremote`), close it first:
  `lsof | grep usbmodem`.
- After changing `sdkconfig.defaults`, delete `sdkconfig` (and ideally `build/`)
  so the new defaults are applied.

## OTA password

Network OTA (`/api/ota`, `/ota` page) uses HTTP Basic Auth with the credential
from `password.txt` in this directory (gitignored): one line, either the
password (user `admin`) or `user:password`. Without the file the build warns
and OTA is disabled, so don't OTA-flash such a build unless you have USB.

## Configuration

`idf.py menuconfig` -> **PTP Grandmaster Configuration**

- `CONFIG_PTP_DISPLAY_ENABLE` (default **off**): 128x64 I2C OLED + screen button.
  Turn on once the display is attached.
- **OLED controller**: SH1106 (default, as in the original project), SSD1306
  or SSD1315. The local `sdkconfig` currently has the display enabled with SSD1315.
- `CONFIG_PTP_DISPLAY_CYCLE_S` (default 5): advance to the next screen every N
  seconds (0 = only on button press). The board has no button wired by default.

Other settings are `#define`s near the top of `main/main.c` (e.g. `PTP_DOMAIN`).

## GNSS module (TAU1201 or LG290P)

`idf.py menuconfig` -> **PTP Grandmaster Configuration** -> **GNSS receiver**.

- **Allystar TAU1201** (default): configured in RAM every boot (`main/allystar_timing.c`).
- **Quectel LG290P** (`main/lg290p_timing.c`): the baud rate is auto-detected
  (`CONFIG_PTP_GNSS_BAUD` first, then 460800/115200/921600/230400/9600). Every
  setting is read back and only written if it differs; then the module saves
  to its flash and resets once. Options:
  - antenna position: survey-in at every start (default, `CONFIG_PTP_LG290P_SURVEY_MIN_S`
    observations, optional accuracy limit), fixed ECEF position
    (`CONFIG_PTP_LG290P_FIXED_ECEF="X,Y,Z"`, printed in the log after a survey),
    or rover. Survey-in and fixed position need base-station mode; the firmware
    re-enables NMEA (RMC/GGA/GSV/GSA/ZDA) and switches RTCM off on the UART.
  - elevation mask (default 10 deg), PPS only with a fix (default on).
  - status: `/api/status` -> `gnss_module` (state, firmware, baud, survey
    progress) and the "TIMING CFG" display screen.

  Breakout wiring: 5V and GND for power, module TXD -> GPIO32, module RXD <-
  GPIO33 (any of its UARTs; the dedicated UART header is easiest), PPS -> GPIO20.

## Wiring (Waveshare ESP32-P4-ETH header)

| Function            | GPIO | Notes                                   |
|---------------------|------|-----------------------------------------|
| GNSS TX -> ESP RX   | 32   | UART1, 115200 baud                      |
| GNSS RX <- ESP TX   | 33   |                                         |
| GNSS PPS            | 20   |                                         |
| Status LED          | 2    | active high                             |
| PPS LED             | 3    | active high                             |
| OLED SDA            | 7    | only with `CONFIG_PTP_DISPLAY_ENABLE`   |
| OLED SCL            | 8    |                                         |
| Screen button       | 4    | to GND (GPIO1 of the original board is not on this header) |

Ethernet (on-board IP101, nothing to wire): MDC 31, MDIO 52, PHY reset 51,
PHY address 1, 50 MHz RMII clock in on GPIO50.

## Changes made for this board / IDF v6

- `sdkconfig.defaults`: target ESP32-P4 rev >= v3.0 instead of the pre-v3 silicon.
- `main/Kconfig.projbuild`: `PTP_DISPLAY_ENABLE` option; `main.c` skips OLED
  init and display/button tasks when it is off.
- `main/idf_component.yml`: IP101 PHY driver from the component registry
  (moved out of ESP-IDF in v6.0).
- `main/CMakeLists.txt`, `components/u8g2-hal-esp-idf/CMakeLists.txt`: explicit
  `esp_driver_*` components (IDF v6 no longer pulls them in via `driver`).
- `main/main.c`: `phc_ioctl()` shim — IDF 5.x PTP ioctls vs IDF 6.x
  `esp_eth_mac_*_ptp_*()` functions (PTP clock uses digital rollover as in 5.x);
  `MALLOC_CAP_TCM` -> `MALLOC_CAP_SPM`; button moved to GPIO4.

## Additional features

- PPS edge captured in hardware (GPIO ETM -> GPTimer capture); the ISR
  back-dates the PHC reading by the measured latency (`pps_isr_latency_ns`).
- NTP server on UDP 123 (`main/ntp_server.h`): stratum 1 / refid GPS while
  locked or in holdover, LI=3 otherwise.
- Web page: satellites (`/api/sats`), PTP/NTP clients (`/api/clients`),
  5-minute offset graph (`/api/offsets`), Operations card (lock history,
  PTP traffic, NTP, GNSS DOP). FreeRTOS task/health diagnostics were removed.
- ITU-T G.8275.2 master port (`main/g8275_2.h`, `CONFIG_PTP_G8275_2_ENABLE`,
  domain `CONFIG_PTP_G8275_2_DOMAIN`, default 44): PTP over UDP/IPv4 with
  unicast negotiation, alongside the Layer-2 port. Clients point at the
  device's IP; up to 8 clients, Sync/Delay up to 16/s, Announce up to 8/s,
  grants up to 300 s. Hardware timestamps via a raw L2TAP TX socket and a
  link-time wrap of `esp_vfs_l2tap_eth_filter_frame` (RX).
- ITU-T G.8275.1 master (`main/g8275_1.h`, `CONFIG_PTP_G8275_1_ENABLE`, domain
  `CONFIG_PTP_G8275_1_DOMAIN`, default 24): Layer-2 multicast to
  01-80-C2-00-00-0E (or 01-1B-19-00-00-00, Kconfig), Sync 16/s, Announce 8/s,
  E2E, two-step, master-only. Runs next to the domain-0 default-profile port on
  the same interface. Meant for a directly attached G.8275.1 boundary clock,
  e.g. MikroTik CRS: `/system ptp add name=ptp1 profile=g8275.1` and
  `/system ptp port add ptp=ptp1 interface=<port to the ESP32>` plus the client ports.
- Prometheus metrics at `GET /metrics` (`main/metrics.h`, prefix `ptpgm_`):
  servo/offset (incl. 5-minute rms/min/max), lock history, PPS capture, GNSS
  fix/DOP/per-satellite C/N0, PTP traffic and clients, NTP, heap, chip
  temperature, reset reason. Example scrape config:

  ```yaml
  - job_name: ptp-grandmaster
    scrape_interval: 15s
    static_configs:
      - targets: ['<device-ip>:80']
  ```
- The page source is `main/index.html`; after editing it run
  `python3 tools/gen_status_page.py` to regenerate `main/status_page.h`.
