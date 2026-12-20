# Licenses

## This project

Everything written for this project (the original GNSSTimeServer PTP master
and the changes of this fork) is under the **MIT license**, see
[LICENSE](LICENSE):

- `main/` (firmware, web pages, scripts)
- `components/mac_hostname/` (from the original project)
- `tools/`, the build files (`CMakeLists.txt`, `sdkconfig*`, `partitions_ota.csv`, ...),
  `.github/` and the documentation
- `components/wolfssh/CMakeLists.txt` (our build file for the vendored wolfSSH)

## Third-party code

These directories keep their own licenses; the license text is next to the
code.

| Code | License | License text | Notes |
|---|---|---|---|
| `components/wolfssh/` — wolfSSH 1.6.0 | **GPLv3** or commercial | `components/wolfssh/LICENSING`, `components/wolfssh/COPYING` | Sources unmodified from github.com/wolfSSL/wolfssh tag `v1.6.0-stable`; we added `CMakeLists.txt` and `COPYING` (GPLv3 text from gnu.org). SSH server. |
| `managed_components/wolfssl__wolfssl/` — wolfSSL 5.8.x (downloaded at build time, version in `dependencies.lock`) | **GPLv3 or later** or commercial | `LICENSE.txt` in the component | Cryptography for SSH and the HTTPS certificate. |
| `components/u8g2/` — u8g2 | BSD-2-Clause | `components/u8g2/LICENSE` | Unmodified. OLED graphics. |
| `components/u8g2-hal-esp-idf/` — u8g2 HAL for ESP-IDF | Apache-2.0 | `components/u8g2-hal-esp-idf/LICENSE` | **Modified**: ported to the ESP-IDF I2C master driver (`driver/i2c_master.h`). |
| `managed_components/espressif__ip101/` | Apache-2.0 | `LICENSE` in the component | Ethernet PHY driver. |
| `managed_components/espressif__mdns/` (downloaded at build time) | Apache-2.0 | `LICENSE` in the component | mDNS. |
| ESP-IDF v6.1.1 (not in this repository) | Apache-2.0, plus the licenses of its own components | see ESP-IDF | Framework. |

## What this means for firmware binaries

The MIT license covers the **source code** of this project, and it stays MIT:
you can take any of it into other projects under the MIT terms.

A **firmware binary** built from this repository links wolfSSL and wolfSSH,
which are GPLv3. Whoever distributes such a binary (including the builds
published on GitHub) has to do so under the **GPLv3** and offer the complete
corresponding source code. For a build from this repository that is the
repository at the commit it was built from (named in the release), together
with the component versions pinned in `dependencies.lock`.

A firmware without GPL code would need a build without SSH and without the
wolfSSL-generated HTTPS certificate; this is not available as a build option
at the moment.
