# ESP32-P4 GNSS PTP Grandmaster

A GNSS-disciplined PTP grandmaster and stratum-1 NTP server on the ESP32-P4
(hardware-timestamping Ethernet MAC), with IEEE 1588 default profile, ITU-T
G.8275.1 / G.8275.2 and IEEE 802.1AS (gPTP / AVB) ports.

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
| [PTP_Master-full.bin](https://github.com/lukas2511/GNSSTimeServer/releases/download/latest-build/PTP_Master-full.bin) | first flash over USB: `esptool --chip esp32p4 write_flash 0x0 PTP_Master-full.bin` |
| [PTP_Master-ota.bin](https://github.com/lukas2511/GNSSTimeServer/releases/download/latest-build/PTP_Master-ota.bin) | update of a running unit via the web UI (`/ota`) |
| [SHA256SUMS](https://github.com/lukas2511/GNSSTimeServer/releases/download/latest-build/SHA256SUMS) | checksums |

Build details and older versions: [releases](https://github.com/lukas2511/GNSSTimeServer/releases).
Published versions carry the same file names, so
`https://github.com/lukas2511/GNSSTimeServer/releases/latest/download/PTP_Master-ota.bin`
always points to the newest release.

These builds have no factory admin password: set one (`auth.password`) on
`/settings` or on the serial console right after the first start. Until then,
anyone on the network can.

## Origin

This is a fork of [Montecri/GNSSTimeServer](https://github.com/Montecri/GNSSTimeServer)
by Cristiano Monteiro, specifically of its PTP grandmaster in
[`src/PTP/Master`](https://github.com/Montecri/GNSSTimeServer/tree/main/src/PTP/Master)
(forked at commit `97558d0`, December 2026). The PTP master's code now lives
in the root of this repository; the original NTP/RDATE server, the PTP slave
and the hardware resources (case, Fritzing sketches, images) were removed.
Their history is still in git. The PTP servo, hardware PPS / PHC handling, BMCA, OLED
screens and web dashboard all go back to the original project; see its
README and the article
[An IoT Maker Tale, Part II](https://www.linkedin.com/pulse/iot-maker-tale-part-ii-from-stratum-1-ntprdate-ptpv2-monteiro-ja6ef)
for the background.

## Differences to the original

**Hardware and platform**
- Built for the **Waveshare ESP32-P4-ETH** (original: Guition
  JC-ESP32P4-M3-DEV); pins are settings, other P4 boards with an IP101 PHY
  should work but are untested.
- ESP-IDF **v6.1.1** (original: v5.5.4); OLED driver ported to the new I2C
  master driver.
- PTP hardware clock on PLL_F80M (16 ns increment); PPS captured in hardware
  (GPIO ETM -> timer capture, or MCPWM capture at 160 MHz) instead of in an
  ISR; retuned servo; Energy-Efficient Ethernet disabled on link-up.

**GNSS**
- Automatic receiver detection: **u-blox ZED-F9P** (UBX only, TIM-TP qErr
  sawtooth correction), **Quectel LG290P**, **Allystar TAU1201** (original:
  TAU1201 only), plain NMEA as fallback; baud rate detection and switching;
  UART pins configurable. One firmware build for all units.
- Survey-in, fixed or stored antenna position (reused after restarts),
  elevation mask, PPS-only-with-fix and other receiver options as settings.
- Integrity monitoring: antenna status, jamming and spoofing indicators,
  position plausibility and time-step checks that put the clock into holdover.
- Position (lat/lon/height, accuracy) on the status page.

**Timing and PTP**
- **ITU-T G.8275.1** master port (Layer 2, forwardable or non-forwardable
  multicast), **ITU-T G.8275.2** master port (UDP/IPv4 unicast negotiation)
  and an **IEEE 802.1AS / gPTP** grandmaster port for AVB/TSN/Milan, next to
  the original default-profile Layer-2 port.
- **Stratum-1 NTP server** (UDP 123, IPv4 and IPv6).
- Calibration offsets (antenna cable, PPS input, PHY TX/RX latency), PPS or
  square-wave output from the PTP clock on a free pin.
- Temperature-compensated holdover (drift per degC learned while locked).
- Cross-check: a passive unit measures the active grandmaster.

**Configuration and management**
- All configuration as **runtime settings** in NVS (web settings page, CLI,
  JSON import/export), with automatic rollback of network changes that make
  the unit unreachable and a factory reset via the boot button.
- **CLI** on the serial console and over **SSH** (wolfSSH, public-key or
  password login, post-quantum ML-KEM key exchange), live log over SSH and in
  the browser.
- Web UI over **HTTPS** (self-signed certificate made on the unit), optional
  login for the whole UI, settings always behind the admin login.
- **OTA updates with automatic rollback** if the new firmware does not come
  up healthy.
- Network: static IPv4 or DHCP with fallback, **IPv6** (SLAAC or static),
  **mDNS**, static routes, client **ACLs** for all unicast IP services.
- Status page reworked (satellites, offset graph, clients, GNSS receiver,
  PTP ports), **Prometheus metrics** at `/metrics`, quiet logging by default.

**Removed**: the NTP/RDATE server for ESP8266/ESP32, the PTP slave, the 3D
printable case and the other hardware resources of the original repository.

## Building and using it

See [BUILDING-WAVESHARE-P4-ETH.md](BUILDING-WAVESHARE-P4-ETH.md) for building,
flashing, wiring, the admin password and an overview of all features. In
short:

```sh
source ~/.espressif/tools/activate_idf_v6.1.1.sh   # ESP-IDF v6.1.1
echo 'admin:choose-a-password' > password.txt      # factory admin login (gitignored)
idf.py set-target esp32p4
idf.py build
idf.py -p <serial port> flash monitor
```

Then open `http://<unit>/` for the status page and `/settings` for the
configuration, or use `ssh admin@<unit>` / the serial console (`help`).

## License

The code of this project, the original and everything added in this fork,
is **MIT licensed** ([LICENSE](LICENSE)). Bundled third-party code keeps its
own license: wolfSSH and wolfSSL (**GPLv3**), u8g2 (BSD-2-Clause), the u8g2
ESP-IDF HAL and Espressif components (Apache-2.0).

Because the firmware links wolfSSH and wolfSSL, **firmware binaries are
distributed under the GPLv3**, including the ones published here. The MIT
source code stays MIT. Details per directory:
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
