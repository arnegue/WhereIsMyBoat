idf_component_register(SRCS "global.c" "smallBoat.c" "openwaters.c" "tile_downloader.c" "wifi.c" "wifi_ui.c" "display.c" "main.c" "nvs_wrapper.c" "mmsi_setup_ui.c" "../pngle/src/miniz.c" "../pngle/src/pngle.c"
                    INCLUDE_DIRS "." "../pngle/src"
                    REQUIRES json esp_http_client esp_wifi esp_timer mbedtls nvs_flash)
