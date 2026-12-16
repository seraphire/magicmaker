idf_component_register(
    SRCS
        "main.c" "bootlog.c"
        "audio.c" "audiovar.c"
        "leds.c"
        "trigger.c"
        "pn532.c"
        "rc522.c"
        "rc522_uid.c"
        "store.c"
        "appcfg.c"
        "wifi.c"
        "portal.c"
        "cli.c"
        "ntp.c"
        "ota.c"
        "verscmp.c" "feedid.c" "cdpress.c" "pulsenv.c" "ssidmatch.c"
        "webota.c"
        "assets.c"
        "countdown.c"
        "media.c"
        "myname.c"
        "occasions.c"
        "person.c"
        "namekeep.c"
        "address.c"
        "telemetry.c"
        "taplog.c"
        "needhelp.c"
        "pending.c"
        "special.c"
        "quiet.c"
        "sounds.c"
        "bands.c"
        "feeds.c"
        "feedsync.c"
        "fspath.c"
        "binflag.c"
        "voicerule.c"
        "cuepack.c"
        "instrec.c"
        "embedded.c"
        "netdiag.c"
        "remote.c"
        "remote_router.c"
        "remote_log.c"
        "remote_audit.c"
    INCLUDE_DIRS "."
    # The web page ships INSIDE the app image, so the page and the firmware that
    # templates it can never disagree, and a device whose storage is missing,
    # stale or from another version still serves the real page. See
    # portal.c, "Which copy of the page answers".
    EMBED_FILES "../spiffs/www/index.html" "../spiffs/www/favicon.ico" "../spiffs/www/logo.png"
    REQUIRES driver esp_timer spiffs esp_hw_support esp_driver_i2c esp_driver_spi esp_adc nvs_flash
             esp_wifi esp_netif esp_event esp_http_server lwip console
             esp_http_client esp-tls mbedtls json app_update esp_app_format esp_https_ota esp_psram
)

# WHICH BUILD OF THIS VERSION - which the app descriptor used to answer and no
# longer does.
#
# PROJECT_VER is now set from FW_VERSION (top-level CMakeLists) so that the
# manifest, the OTA compare and the binary cannot disagree. That was the right
# trade, but it displaced git-describe out of the descriptor, and `status` was
# reading the commit identity from there. Two builds of 1.6.13.2 would have
# printed the same line and been different images.
#
# It matters more here than on most projects: the beta channel carries a fourth
# number that only moves when somebody bumps it, so a week of bench builds all
# call themselves 1.6.13.2 - and the device that most needs identifying is the
# one nobody can attach a cable to.
#
# Best-effort on purpose. A tarball export with no .git still builds; it just
# says so.
execute_process(
    COMMAND git rev-parse --short=7 HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
    OUTPUT_VARIABLE MM_GIT_SHA
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
execute_process(
    COMMAND git status --porcelain --untracked-files=no
    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
    OUTPUT_VARIABLE MM_GIT_DIRTY
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(NOT MM_GIT_SHA)
    set(MM_GIT_SHA "nogit")
elseif(MM_GIT_DIRTY)
    # A dirty build is the normal state on the bench and the dangerous one in a
    # release. Saying so in `status` costs five characters and answers "is this
    # the tagged build?" without anyone having to trust their memory.
    set(MM_GIT_SHA "${MM_GIT_SHA}+")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE MM_GIT_SHA="${MM_GIT_SHA}")

# Build the LittleFS data image from ./spiffs (WAVs + www/ setup page) and
# flash it alongside the app. FLASH_IN_PROJECT ties it into the normal build so
# `idf.py flash` writes the data image too - no manual step.
littlefs_create_partition_image(storage ../spiffs FLASH_IN_PROJECT)

# The built-in must-have clips (embedded.c). A separate block so the list is in
# one place; each becomes _binary_<name>_mp3_start/_end.
foreach(clip chime need-help wifi-setup wifi-trouble browse-magicmaker update-failed update-done)
    target_add_binary_data(${COMPONENT_TARGET} "embedded/${clip}.mp3" BINARY)
endforeach()
