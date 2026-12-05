# Walt Disney World inspired MagicBand Reader - ESP32-S3 firmware
# Stopgap build: button-triggered until the PN532 NFC reader arrives.
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# --- one version, taken from config.h --------------------------------------
# Without this, an image answers "what version are you?" two different ways.
# config.h's FW_VERSION said 1.6.13.2 while the app descriptor said e4c3b28 - a
# git hash, because ESP-IDF falls back to `git describe` when a project does not
# set PROJECT_VER, and this project did not.
#
# That is not cosmetic. FW_VERSION is what `requires_fw` is compared against
# when a pack decides whether this device is new enough for it (assets.c), and
# what the OTA check compares the manifest against (ota.c) - so the string has
# to be right through the whole v1 -> v2 migration, on hardware that cannot be
# rescued over a cable. Two answers in one image is a trap that springs quietly:
# nothing crashes, a device just qualifies for the wrong things.
#
# CONFIG.H WINS, and the reason it wins is that it is already the thing a
# release edits. tools/release.ps1 stamps FW_VERSION into this file and then
# refuses to publish a manifest whose version disagrees with the binary it built
# (:217-241 - the -SkipBuild guard in the middle of it exists because that
# particular mismatch is not cosmetic either, it is an infinite update loop).
# The app descriptor was the copy nobody maintained, because nothing ever asked
# a person to maintain it. Deriving it here means there is no second place left
# to forget.
#
# Read before project(): IDF only computes a version when PROJECT_VER is
# undefined at that point (tools/cmake/project.cmake, "if(NOT DEFINED
# PROJECT_VER)"). The sdkconfig route - CONFIG_APP_PROJECT_VER_FROM_CONFIG -
# would work too and is deliberately not used: sdkconfig is not where the
# release tool writes, so it would be a third copy rather than one fewer.
file(READ "${CMAKE_CURRENT_LIST_DIR}/main/config.h" _magic_config_h)
string(REGEX MATCH "#define[ \t]+FW_VERSION[ \t]+\"([^\"]+)\"" _magic_fw_match "${_magic_config_h}")
if(NOT _magic_fw_match)
    # Fail the build rather than fall back to git describe. A silent fallback
    # here would restore exactly the disagreement this block exists to end, and
    # would do it on the day somebody reformats that #define.
    message(FATAL_ERROR "FW_VERSION not found in main/config.h - PROJECT_VER cannot be derived")
endif()
set(PROJECT_VER "${CMAKE_MATCH_1}")
unset(_magic_config_h)
unset(_magic_fw_match)

project(magic_band_reader)

# Re-run CMake when config.h changes, or a version bump would land in the
# binary's code but not in its descriptor until the next clean build - the same
# two-answers problem, arriving by a different door. Registered after project()
# because that is where IDF registers its own version-file dependency, and there
# is nothing to gain from being cleverer about it than IDF is.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_LIST_DIR}/main/config.h")
