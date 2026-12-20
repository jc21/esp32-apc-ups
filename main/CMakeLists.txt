idf_component_register(SRCS "main.c" INCLUDE_DIRS "." EMBED_TXTFILES "index.html" "settings.html" "style.css"
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_http_server esp_http_client
                  esp-tls mqtt json driver mbedtls usb app_update)
