idf_component_register(SRCS "main.cpp" "llm_client.cpp" "llm_cache.cpp" "ota_manager.cpp" "wake_word.cpp" "asr_client.cpp"
                            "wifi_prov.cpp" "uart_link.cpp" "audio_hub.cpp" "tts_client.cpp" "tts_cache.cpp" "local_cue.cpp" "music_player.cpp" "local_asr.cpp" "reply_player.cpp" "web_portal.cpp" "device_cfg.cpp" "echo_ref_adc.cpp" "volume_prompt.cpp"
                       INCLUDE_DIRS "."
                       REQUIRES esp_wifi esp_netif nvs_flash esp_event esp_timer
                                esp_http_client esp_http_server lwip cjson mbedtls
                                esp_psram esp_driver_i2s esp_driver_i2c esp_driver_gpio
                                esp_driver_uart driver
                                esp_adc
                                esp_codec_dev
                                esp_https_ota app_update
                                esp-sr)
