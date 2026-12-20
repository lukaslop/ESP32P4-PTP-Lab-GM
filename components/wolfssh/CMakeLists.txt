# wolfSSH v1.6.0-stable (https://github.com/wolfSSL/wolfssh, tag
# v1.6.0-stable, commit 8221e4e), vendored: the ESP-IDF component registry
# stops at 1.4.20, which lacks the ML-KEM hybrid key exchange OpenSSH uses
# by default (mlkem768x25519-sha256) and several security fixes.
# Unmodified sources: src/*.c and wolfssh/*.h from the release (test.h
# left out). GPLv3, see LICENSING. Configuration comes from wolfSSL's
# user_settings.h (WOLFSSL_USER_SETTINGS, ESP_ENABLE_WOLFSSH, see the
# project CMakeLists.txt).
idf_component_register(
    SRC_DIRS "src"
    EXCLUDE_SRCS "src/misc.c" # included inline by internal.c (NO_INLINE not defined)
    INCLUDE_DIRS "."
    REQUIRES wolfssl
    PRIV_REQUIRES esp_timer driver
)
target_compile_definitions(${COMPONENT_LIB} PUBLIC WOLFSSH_USER_SETTINGS)
# No termios on ESP-IDF: that code reads the local terminal's modes, which only
# an SSH client needs; the server side of WOLFSSH_TERM is unaffected.
target_compile_definitions(${COMPONENT_LIB} PRIVATE NO_TERMIOS)
# C23 keywords used as identifiers in the wolfSSL family (see project CMakeLists)
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu17)
