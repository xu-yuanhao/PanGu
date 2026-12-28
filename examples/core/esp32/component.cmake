idf_component_register(SRCS "main.c" "probe.c" "yyjson.c" "core.c" "fork.c"
                            "loop.c" "state.c" "provider.c" "transcript.c"
                            "streaming_json.c" "proxy.c" "proxy_request.c"
                       INCLUDE_DIRS "../include" "."
                       PRIV_REQUIRES esp_driver_uart esp_timer)
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu17)
