idf_component_register(
    SRCS
        "main.c"
        "allystar_timing.c"
    INCLUDE_DIRS "."
    REQUIRES
        # networking stack
        esp_eth esp_event esp_netif lwip
        # storage / OTA
        app_update esp_partition spi_flash
        # system runtime
        esp_system esp_timer freertos vfs
        # peripherals & display
        driver esp_driver_gpio esp_driver_gptimer esp_driver_tsens esp_driver_uart esp_hw_support u8g2 u8g2-hal-esp-idf
        # web
        esp_http_server
        # local components
        mac_hostname
)
if(CONFIG_PTP_G8275_2_ENABLE)
    # g8275_2.h records hardware RX timestamps of UDP PTP frames on their way
    # from the EMAC to lwIP by wrapping the L2TAP RX filter hook.
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_vfs_l2tap_eth_filter_frame")
endif()
