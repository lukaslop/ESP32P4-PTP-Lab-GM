# Third-party licenses

The source code of this project is MIT licensed (see `/LICENSE`).

The firmware links the following components, fetched by the ESP-IDF component
manager (`main/idf_component.yml`) or kept in `components/`:

| Component | License | Used for |
|---|---|---|
| wolfSSL (`wolfssl/wolfssl`) | GPLv3 or commercial | cryptography for the SSH CLI |
| wolfSSH 1.6.0 (vendored in `components/wolfssh`, from github.com/wolfSSL/wolfssh tag `v1.6.0-stable`) | GPLv3 or commercial | SSH server (`main/cli_ssh.c`) |
| ESP-IDF, `espressif/ip101` | Apache-2.0 | framework, PHY driver |
| u8g2 (`components/u8g2`) | BSD-2-Clause | OLED display |

Because wolfSSL/wolfSSH are GPLv3, **firmware binaries built from this tree are
covered by the GPLv3** when distributed: whoever ships a binary has to offer
the corresponding source code under the GPLv3. The MIT license of this
project's own source files is unaffected.
