# Portable core: DataStore, settings registry, units, protocol, HostLink, SourceRouter, DeviceFetcher,
# Improv, Updater. Standard C++ only; built as an ESP-IDF component for the device and as a plain library for the
# simulator and host tests.
set(CORE_SOURCES src/alarm_clock.cpp src/captive_dns.cpp src/countdown.cpp src/data_store.cpp src/device_fetcher.cpp
    src/host_link.cpp src/improv.cpp src/mask.cpp src/protocol.cpp src/sensor_math.cpp src/settings.cpp src/settings_json.cpp
    src/source_router.cpp src/sources.cpp src/status.cpp src/time_zone.cpp src/units.cpp src/backlight.cpp src/sound.cpp src/ota.cpp src/pages.cpp src/custom_pages.cpp src/motion.cpp src/log_lines.cpp src/updater.cpp)

if(ESP_PLATFORM)
    idf_component_register(SRCS ${CORE_SOURCES} src/settings_nvs.cpp INCLUDE_DIRS include REQUIRES nvs_flash)
    # Optimized for size: JSON, settings and protocol run a few times a second, and ArduinoJson's
    # templates at -O2 made this the second largest part of the app (220 KB of code).
    target_compile_options(${COMPONENT_LIB} PRIVATE -Os)
else()
    add_library(app_core STATIC ${CORE_SOURCES})
    target_include_directories(app_core PUBLIC include)
    target_compile_features(app_core PUBLIC cxx_std_20)
    target_link_libraries(app_core PUBLIC ArduinoJson)
endif()
