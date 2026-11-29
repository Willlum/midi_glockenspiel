set(srcs
    "app/main.c"
    "app/drv8912.c"
    "app/midi_io.c"
    "app/solenoid.c"
    "app/midi_parser.c"
    "app/midi_playback.c"
    "app/net_manager.c"
    "app/device_status.c"
    "app/playback_controller.c"
    "app/setup_dns.c"
    "app/http_server.c"
)

set(include_dirs
    "app"
    "include"
)

set(requires driver fatfs esp_timer)

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS "${include_dirs}"
                       REQUIRES "${requires}"
                       PRIV_REQUIRES esp_http_server esp_wifi esp_netif nvs_flash esp_event json
                                      mdns lwip
)