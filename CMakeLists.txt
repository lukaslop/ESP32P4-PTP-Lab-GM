# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# wolfSSL / wolfSSH (SSH CLI, main/cli_ssh.c): configured by the component's
# user_settings.h, with its wolfSSH section enabled.
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DWOLFSSL_USER_SETTINGS -DESP_ENABLE_WOLFSSH -DWOLFSSL_WOLFSSH")
set(WOLFSSL_USER_SETTINGS ON)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)
project(PTP_Master)

# wolfSSL 5.8.2 uses "thread_local" as an identifier (esp_sdk_mem_lib.c),
# which is a keyword in C23 (the IDF 6 default): build it as C17.
idf_component_get_property(wolfssl_lib wolfssl__wolfssl COMPONENT_LIB)
target_compile_options(${wolfssl_lib} PRIVATE -std=gnu17)
# Client keys for SSH public key login: Ed25519 (needs streaming verify in
# wolfSSH) and ECDSA P-384/P-521 on top of the component's P-256. PUBLIC so
# wolfSSH and main see the same wolfSSL configuration.
target_compile_definitions(${wolfssl_lib} PUBLIC WOLFSSL_ED25519_STREAMING_VERIFY HAVE_ECC384 HAVE_ECC521)
# Self-signed certificate for the HTTPS web UI (main/https_cert.c)
target_compile_definitions(${wolfssl_lib} PUBLIC WOLFSSL_CERT_GEN WOLFSSL_CERT_EXT WOLFSSL_ALT_NAMES WOLFSSL_DER_TO_PEM)
