idf_component_register(
    SRCS
        "main.c"
        "sniffer.c"
        "pcap.c"
        "usb_out.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_wifi
        nvs_flash
        esp_event
        esp_timer
        driver
)
