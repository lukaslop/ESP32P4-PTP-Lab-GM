idf_component_register(
    SRCS
        "main.c"
        "settings.c"
        "gnss_module.c"
        "holdover_model.c"
        "https_cert.c"
        "netsvc.c"
        "access.c"
        "ubx_timing.c"
        "lg290p_timing.c"
        "allystar_timing.c"
        "cli.c"
        "cli_ssh.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "settings.html" "log.html"
    REQUIRES
        # networking stack
        esp_eth esp_event esp_netif lwip
        # storage / OTA
        app_update esp_partition spi_flash nvs_flash
        # system runtime
        esp_system esp_timer freertos vfs
        # peripherals & display
        driver esp_driver_gpio esp_driver_gptimer esp_driver_mcpwm esp_driver_tsens esp_driver_uart esp_hw_support u8g2 u8g2-hal-esp-idf
        # web
        esp_http_server esp_https_server console mdns
        # SSH CLI (GPLv3, see cli_ssh.h)
        wolfssh wolfssl
        # local components
        mac_hostname
)
# g8275_2.h records hardware RX timestamps of UDP PTP frames on their way
# from the EMAC to lwIP by wrapping the L2TAP RX filter hook (passes frames
# straight through while the G.8275.2 port is disabled in the settings).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_vfs_l2tap_eth_filter_frame")

# OTA credential from <project>/password.txt (gitignored): one line,
# "password" (user admin) or "user:password". See ota_credentials.h.
set(OTA_PASSWORD_FILE "${PROJECT_DIR}/password.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${OTA_PASSWORD_FILE}")
if(EXISTS "${OTA_PASSWORD_FILE}")
    execute_process(
        COMMAND ${PYTHON} -c "import base64,sys; c=open(sys.argv[1]).read().strip(); c=c if ':' in c else 'admin:'+c; sys.stdout.write(base64.b64encode(c.encode()).decode())" "${OTA_PASSWORD_FILE}"
        OUTPUT_VARIABLE OTA_AUTH_B64
        RESULT_VARIABLE OTA_AUTH_RES)
    if(NOT OTA_AUTH_RES EQUAL 0 OR OTA_AUTH_B64 STREQUAL "" OR OTA_AUTH_B64 STREQUAL "YWRtaW46")
        message(FATAL_ERROR "Could not read an OTA credential from ${OTA_PASSWORD_FILE}")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE "OTA_BASIC_AUTH_B64_FROM_FILE=\"${OTA_AUTH_B64}\"")
else()
    message(WARNING "${OTA_PASSWORD_FILE} not found: this build has no factory admin password. A unit "
                    "without a stored password starts without a login: set auth.password on /settings or on the "
                    "serial console ('config set auth.password ...') right after the first start, until then anyone "
                    "on the network can. Settings, OTA and SSH work once it is set. To bake in a default, create "
                    "the file with the password (or user:password).")
endif()

# Extra lwIP hooks (static IPv4 routes, client ACL on IPv4 input): the header
# is included by lwIP's own lwip_default_hooks.h. Implementation in access.c.
idf_component_get_property(lwip_lib lwip COMPONENT_LIB)
target_compile_definitions(${lwip_lib} PRIVATE "ESP_IDF_LWIP_HOOK_FILENAME=\"lwip_hooks.h\"")
target_include_directories(${lwip_lib} PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
