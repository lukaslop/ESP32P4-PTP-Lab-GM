# ESP32-P4 GNSS PTP Grandmaster

A GNSS-disciplined PTP grandmaster and stratum-1 NTP server on the ESP32-P4
(hardware-timestamping Ethernet MAC), with IEEE 1588 default profile, ITU-T
G.8275.1 / G.8275.2 and IEEE 802.1AS (gPTP / AVB) ports.

It started as a fork of the PTP grandmaster in
[Montecri/GNSSTimeServer](https://github.com/Montecri/GNSSTimeServer) with
two goals: **ITU-T G.8275.1 support** and **tighter timing**. Things escalated
a bit from there, see [Origin](#origin-and-how-this-escalated).

> [!CAUTION]
> **This whole project has been vibecoded.** Nearly all of the changes in this
> fork were written by an AI coding assistant (Anthropic's Claude), steered and
> tested only loosely on a couple of lab units. Large parts were never
> reviewed line by line by a human, many features were tested only
> superficially (or not at all against real third-party equipment), and the
> security features (logins, SSH, HTTPS, ACLs) have not been audited.
>
> **Do not trust it with anything critical.** It is meant for labs, testing and
> tinkering, not for production timing, telecom/broadcast/finance networks,
> safety-relevant systems or anything exposed to an untrusted network. Verify
> its output against a reference you trust before relying on it, and expect
> bugs.

## Download

Firmware built by GitHub Actions from the latest commit on `main` (untested
development builds, see the warning above):

| File | Use |
|---|---|
| [PTP_Master-full.bin](https://github.com/lukaslop/ESP32P4-PTP-Lab-GM/releases/download/latest-build/PTP_Master-full.bin) | first flash over USB: `esptool --chip esp32p4 write_flash 0x0 PTP_Master-full.bin` |
| [PTP_Master-ota.bin](https://github.com/lukaslop/ESP32P4-PTP-Lab-GM/releases/download/latest-build/PTP_Master-ota.bin) | update of a running unit via the web UI (`/ota`) |
| [SHA256SUMS](https://github.com/lukaslop/ESP32P4-PTP-Lab-GM/releases/download/latest-build/SHA256SUMS) | checksums |

Build details and older versions: [releases](https://github.com/lukaslop/ESP32P4-PTP-Lab-GM/releases).
Published versions carry the same file names, so
`https://github.com/lukaslop/ESP32P4-PTP-Lab-GM/releases/latest/download/PTP_Master-ota.bin`
always points to the newest release.

These builds have no factory admin password: set one (`auth.password`) on
`/settings` or on the serial console right after the first start. Until then,
anyone on the network can.

## Origin and how this escalated

This is a fork of [Montecri/GNSSTimeServer](https://github.com/Montecri/GNSSTimeServer)
by Cristiano Monteiro, specifically of its PTP grandmaster in
[`src/PTP/Master`](https://github.com/Montecri/GNSSTimeServer/tree/main/src/PTP/Master)
(forked at commit `97558d0`, December 2026). The PTP servo, hardware PPS / PHC
handling, BMCA, OLED screens and web dashboard all go back to the original
project; see its README and the article
[An IoT Maker Tale, Part II](https://www.linkedin.com/pulse/iot-maker-tale-part-ii-from-stratum-1-ntprdate-ptpv2-monteiro-ja6ef)
for the background.

**The plan** was small: feed a network of ITU-T **G.8275.1** boundary clocks
(the telecom profile, here MikroTik CRS switches) from an inexpensive GNSS
grandmaster, and squeeze the **timing** as far as the hardware allows. That
meant the G.8275.1 port itself, and then everything between the PPS edge and
the wire: PPS capture in hardware instead of an interrupt (and later with a
160 MHz timer), a PTP hardware clock with a finer 16 ns step, a retuned
servo, and better receivers: the u-blox ZED-F9P with its sawtooth (qErr)
correction and the Quectel LG290P, next to the original Allystar TAU1201.

**Then it escalated.** Once two units with different receivers existed, they
needed a way to be configured without rebuilding the firmware; settings need
a login, a login wants SSH, SSH wants keys and post-quantum key exchange, and
before long there were G.8275.2 and gPTP ports, an NTP server, HTTPS, IPv6,
mDNS, ACLs, static routes, OTA with rollback, GNSS spoofing detection, a
temperature model for holdover and Prometheus metrics. All of it written with
an AI assistant in a few weeks, which is what the warning above is about.

The PTP master's code now lives in the root of this repository; the original
NTP/RDATE server, the PTP slave and the hardware resources (case, Fritzing
sketches, images) were removed. Their history is still in git.

## Differences to the original

**The original goals: G.8275.1 and tighter timing**
- **ITU-T G.8275.1** master port (Layer 2, forwardable or non-forwardable
  multicast, 16 Sync/s), next to the original default-profile Layer-2 port.
- PPS captured in hardware (GPIO ETM -> timer capture, or MCPWM capture at
  160 MHz) instead of in an interrupt; PTP hardware clock on PLL_F80M with a
  16 ns increment; retuned servo; Energy-Efficient Ethernet disabled on
  link-up.
- Timing receivers besides the TAU1201: **u-blox ZED-F9P** (UBX only, TIM-TP
  qErr sawtooth correction) and **Quectel LG290P**.
- Calibration offsets (antenna cable, PPS input, PHY TX/RX latency) and a PPS
  or square-wave output from the PTP clock for measurements.

**Platform**
- Built for the **Waveshare ESP32-P4-ETH** (original: Guition
  JC-ESP32P4-M3-DEV); pins are settings, other P4 boards with an IP101 PHY
  should work but are untested.
- ESP-IDF **v6.1.1** (original: v5.5.4); OLED driver ported to the new I2C
  master driver.

**The escalation**
- More PTP: **ITU-T G.8275.2** (UDP/IPv4 unicast negotiation) and **IEEE
  802.1AS / gPTP** for AVB/TSN/Milan; cross-check of another grandmaster.
- A **stratum-1 NTP server** (UDP 123, IPv4 and IPv6).
- GNSS: automatic receiver detection with baud rate detection (one firmware
  for all units), stored survey position, integrity monitoring (antenna,
  jamming, spoofing, position and time-step checks that put the clock into
  holdover), position on the status page.
- Temperature-compensated holdover (drift per degC learned while locked).
- All configuration as **runtime settings** (web settings page, CLI, JSON
  import/export), rollback of network changes that make the unit unreachable,
  factory reset with the screen button.
- **CLI** on the serial console and over **SSH** (wolfSSH, public keys,
  post-quantum ML-KEM key exchange), live log over SSH and in the browser.
- **HTTPS** (self-signed certificate made on the unit), optional login for the
  whole web UI, settings always behind the admin login.
- **OTA updates with automatic rollback** if the new firmware does not come up
  healthy.
- Network: static IPv4 or DHCP with fallback, **IPv6** (SLAAC or static),
  **mDNS**, static routes, client **ACLs** for all unicast IP services.
- Reworked status page, **Prometheus metrics** at `/metrics`, quiet logging by
  default.

**Removed**: the NTP/RDATE server for ESP8266/ESP32, the PTP slave, the 3D
printable case and the other hardware resources of the original repository.

## Hardware and wiring

Developed on the **Waveshare ESP32-P4-ETH** (ESP32-P4 rev v3.2, on-board IP101
Ethernet PHY). Needed besides the board: a GNSS receiver with PPS output (see
[GNSS receiver](#gnss-receiver)) and its antenna; optional a 1.3" SH1106
OLED (I2C), two LEDs and a push button.

Default pins on the board's header. Every pin is a setting (`pin.*`), limited
to free header GPIOs:

| Function            | GPIO | Notes                                   |
|---------------------|------|-----------------------------------------|
| GNSS TX -> ESP RX   | 32   | UART1, baud rate detected automatically |
| GNSS RX <- ESP TX   | 33   |                                         |
| GNSS PPS            | 20   |                                         |
| Status LED          | 2    | active high                             |
| PPS LED             | 3    | active high                             |
| OLED SDA            | 7    | only with `display.enable`              |
| OLED SCL            | 8    |                                         |
| Screen button       | 4    | to GND; also the factory reset button   |

Ethernet is on-board (nothing to wire): MDC 31, MDIO 52, PHY reset 51, PHY
address 1, 50 MHz RMII clock from the PHY on GPIO50.

## Building and flashing

Prebuilt firmware: see [Download](#download). To build it yourself you need
[ESP-IDF](https://docs.espressif.com/projects/esp-idf/) **v6.1.1**:

```sh
source ~/.espressif/tools/activate_idf_v6.1.1.sh   # or wherever your ESP-IDF v6.1.1 lives
git clone https://github.com/lukaslop/ESP32P4-PTP-Lab-GM && cd ESP32P4-PTP-Lab-GM
echo 'admin:choose-a-password' > password.txt      # optional factory admin login, gitignored
idf.py set-target esp32p4                          # once, or after deleting build/ and sdkconfig
idf.py build
idf.py -p <serial port> flash monitor              # e.g. /dev/cu.usbmodem... or /dev/ttyACM0
```

- `password.txt` holds one line, either the password (user `admin`) or
  `user:password`. It becomes the factory default of `auth.password`. Without
  it the build warns and the unit starts without a login (see below).
- `monitor` shows the console log (exit with `Ctrl-]`). Close anything else
  that holds the serial port first (`screen`, `mpremote`, ...).
- After changing `sdkconfig.defaults`, delete `sdkconfig` (and ideally
  `build/`) so the new defaults are applied.
- Flash over USB at least once with this tree: OTA never updates the
  bootloader, and the automatic fallback after a crash needs the bootloader
  built with `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`.

## First start and configuration

- **Admin login.** Settings, OTA, reboot and SSH use one admin login
  (`auth.password`, user `admin` unless `password.txt` names one). Without a
  factory password the unit starts **without a login**: set one on
  `http://<unit>/settings` or on the serial console
  (`config set auth.password <password>`) right away, until then anyone on the
  network can.
- **Network.** DHCP by default; without a DHCP server the unit falls back to
  the static address after 30 s (`net.ip`, default 192.168.5.2,
  `net.dhcp_fallback_s`). Find the unit by its MAC-derived hostname
  (`<word>-<word>-<word>-<word>`, shown on the OLED, the serial console and via
  mDNS as `<hostname>.local`).
- **Settings.** Everything is a runtime setting stored in the unit: the web page
  `/settings`, or `config` on the CLI (serial console without login, SSH with
  the admin login; `help` lists all commands). Network changes are rolled back
  automatically if nobody reaches the unit within 5 minutes afterwards. The
  values in `idf.py menuconfig` -> *PTP Grandmaster Configuration* are only
  the factory defaults, plus build-time hardware options (RMII clock source,
  PPS capture timer).
- **Factory reset.** Hold the screen button (`pin.button`, GPIO4) while
  powering up and keep holding it for 5 s (the status LED blinks): all
  settings are erased.
- **Status.** `http://<unit>/` (status page), `/log` (live log),
  `/metrics` (Prometheus), `status` / `gnss` / `ptp` / `net` on the CLI.

## GNSS receiver

Detected automatically at every start (setting `gnss.module`, default `auto`):

- **u-blox** (tested: ZED-F9P), UBX protocol only, TIM-TP qErr correction of
  the PPS sawtooth (`gnss.qerr`), antenna / jamming / spoofing monitoring
- **Quectel LG290P** (`gnss.pps_fix_only`)
- **Allystar TAU1201**
- any other receiver that sends NMEA is used unconfigured (worse PPS jitter)

The module and baud rate found are remembered, so the next start finds the
receiver at once; it is then switched to `gnss.baud` (auto: 921600 for
u-blox/LG290P, 460800 for the TAU1201).

Antenna position (`gnss.position`): `auto` (default) surveys once
(`gnss.survey_min_s`, `gnss.survey_acc_cm`) and stores the result in
`gnss.fixed_ecef`, later starts use it as fixed position; `survey` surveys at
every start; `fixed` uses `gnss.fixed_ecef`; `none` runs in navigation mode.
Clear `gnss.fixed_ecef` to survey again after moving the antenna. Also:
`gnss.elev_mask`, and `gnss.integrity` (what to do on spoofing, an implausible
position or a time step: hold over, warn or ignore).

LG290P breakout wiring: 5 V and GND, module TXD -> GPIO32, module RXD <-
GPIO33 (any of its UARTs; the dedicated UART header is easiest), PPS -> GPIO20.

## OTA updates

Upload `PTP_Master-ota.bin` (or `build/PTP_Master.bin`) on `http://<unit>/ota`
with the admin login, or with curl:

```sh
curl -u admin:<password> -H 'Content-Type: application/octet-stream' \
     --data-binary @build/PTP_Master.bin http://<unit>/api/ota
```

A new firmware confirms itself once it is healthy (Ethernet link, IPv4
address, web server, timing core) and otherwise rolls back to the previous one
after 300 s (`/api/ota/info` -> `image_state`, `sys` on the CLI).

## Features and settings

**PTP and NTP**
- Default-profile PTPv2 port (IEEE 1588, Layer 2, domain 0, E2E, two-step)
  with BMCA (`ptp.priority1/2`), from the original project.
- **ITU-T G.8275.1** (`ptp.g8275_1`, `ptp.g8275_1_domain` default 24,
  `ptp.g8275_1_mac`): Layer-2 multicast to 01-80-C2-00-00-0E (non-forwardable)
  or 01-1B-19-00-00-00 (forwardable), Sync 16/s, Announce 8/s, master only.
  For a directly attached G.8275.1 boundary clock, e.g. MikroTik CRS:
  `/system ptp add name=ptp1 profile=g8275.1`,
  `/system ptp port add ptp=ptp1 interface=<port to the unit>`.
- **ITU-T G.8275.2** (`ptp.g8275_2`, `ptp.g8275_2_domain` default 44): PTP over
  UDP/IPv4 with unicast negotiation; clients point at the unit's IP. Up to 8
  clients, Sync/Delay up to 16/s, Announce up to 8/s, grants up to 300 s.
- **IEEE 802.1AS / gPTP** for AVB, TSN and Milan (`ptp.gptp`, off by default,
  `ptp.gptp_delay_max_ns`): Layer 2, peer-to-peer delay, Sync 8/s, Announce
  1/s; sends only while the neighbour answers peer delay (asCapable) and no
  better grandmaster announces. Needs 802.1AS-capable neighbours (AVB/TSN
  switch or a directly connected device); ordinary switches drop these
  frames.
- **NTP server** on UDP 123 (IPv4 and IPv6): stratum 1 / refid GPS while
  locked or in holdover, LI=3 otherwise.
- **Cross-check** (`ptp.xcheck`): a passive unit measures the active
  grandmaster on the default domain.

**Clock**
- PPS captured in hardware (GPIO ETM -> GPTimer capture, or MCPWM capture),
  PTP hardware clock on PLL_F80M; servo and holdover from the original
  project.
- **Calibration** (`cal.*`): antenna cable delay, PPS input delay, PHY
  transmit/receive latency.
- **PPS output** from the PTP clock on a free pin (`pin.pps_out`, off by
  default; `pps_out.freq` 1 PPS ... 16384 Hz).
- **Temperature-compensated holdover** (`holdover.temp_comp`, `holdover` on
  the CLI): drift per degC learned while locked, kept across reboots.

**Network and access**
- Static IPv4 or DHCP with fallback (`net.*`), **IPv6** (`net.ipv6`: SLAAC,
  static, off), **mDNS** (`net.mdns`), static routes (`net.routes` or
  `net route add <prefix> via <gateway>`; applied after a reboot under the
  rollback guard).
- **ACLs** (`acl.allow` / `acl.deny` or the `acl` command, IPv4/IPv6
  prefixes) for web, HTTPS, SSH, NTP and G.8275.2; a change that would lock
  out the client making it is refused.
- **HTTPS** on port 443 (`web.https`: on / only / off) with a self-signed
  ECDSA certificate made on the unit; fingerprint in `sys` and `/api/status`.
  `web.auth` puts the whole web UI including `/metrics` behind the login; the
  settings always are.
- **CLI** on the serial console (no login) and over **SSH** (port 22, admin
  password and/or public keys via `ssh key add`, `ssh.password_auth`;
  ML-KEM post-quantum key exchange). `log follow [info]` streams the log.

**Monitoring**
- Status page: clock, GNSS receiver and position, satellites, 5-minute
  offset graph, PTP ports and clients, NTP clients, operations statistics.
- **Prometheus** metrics at `GET /metrics` (prefix `ptpgm_`): servo and offset,
  lock history, PPS capture, GNSS, PTP traffic and clients, NTP, heap, chip
  temperature, reset reason:

  ```yaml
  - job_name: ptp-grandmaster
    scrape_interval: 15s
    # basic_auth: {username: admin, password: ...}   # with web.auth
    static_configs:
      - targets: ['<unit>:80']
  ```

## Development notes

- The web pages are embedded as C headers: after editing `main/index.html` run
  `python3 tools/gen_status_page.py` (writes `main/status_page.h`); for
  `main/ota.html` run `python3 build_ota_page.py ota.html ota_page.h` in
  `main/`. `settings.html` and `log.html` are embedded directly.
- Porting notes for ESP-IDF v6: the IP101 driver comes from the component
  registry (`main/idf_component.yml`); `esp_driver_*` components are named
  explicitly; `main.c` has a `phc_ioctl()` shim for the v6
  `esp_eth_mac_*_ptp_*()` functions; `MALLOC_CAP_TCM` became
  `MALLOC_CAP_SPM`; wolfSSL is built as gnu17 because C23 reserves
  `thread_local`.

## License

The code of this project, the original and everything added in this fork,
is **MIT licensed** ([LICENSE](LICENSE)). Bundled third-party code keeps its
own license: wolfSSH and wolfSSL (**GPLv3**), u8g2 (BSD-2-Clause), the u8g2
ESP-IDF HAL and Espressif components (Apache-2.0).

Because the firmware links wolfSSH and wolfSSL, **firmware binaries are
distributed under the GPLv3**, including the ones published here. The MIT
source code stays MIT. Details per directory:
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
