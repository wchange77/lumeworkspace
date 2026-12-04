# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(
    SRCS
        "../esp32s3_hid_main.c"
        "../../src/lume_ehid_frame.c"
        "../../src/lume_ehid_hid.c"
    INCLUDE_DIRS
        "../../include"
    PRIV_REQUIRES
        esp_driver_uart
        esp_hw_support
        esp_rom
        esp_system
        esp_timer
        soc
)
