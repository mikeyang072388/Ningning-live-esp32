idf_component_register(SRCS "live_esp32.cpp" INCLUDE_DIRS "include"
    REQUIRES json mbedtls esp_timer esp_websocket_client)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
