idf_component_register(
    SRCS "src/u8g2_esp32_hal.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_driver_gpio esp_driver_i2c esp_driver_spi freertos u8g2
)