file(TO_CMAKE_PATH "$ENV{NINGNING_PRIVATE_DIR}" NINGNING_PRIVATE_DIR_CMAKE)
idf_component_register(SRCS "main.cpp" "Audio.cpp" "OpusAudio.cpp" "../../common/StandaloneWifi.cpp" "View.cpp"
    "../../common/fonts/live_font_16.c" "../../common/fonts/live_font_18.c"
    "../../common/fonts/live_font_22.c" "../../common/fonts/live_font_28.c"
    INCLUDE_DIRS "." "../../common" "../../common/fonts"
    PRIV_INCLUDE_DIRS "${NINGNING_PRIVATE_DIR_CMAKE}"
    REQUIRES live_esp32 esp32_s3_touch_lcd_4b esp_wifi esp_event esp_netif
        nvs_flash esp_app_format esp_driver_uart esp_driver_gpio
        esp_http_client espressif__esp_audio_codec)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Wno-missing-field-initializers)

set(cjk_size 28)
set(cjk_bits 2)
include("../../common/fonts/Cjk.cmake")
