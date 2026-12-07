# can-adjust firmware (ESP-IDF >= 5.4, pinned in CI to v5.5.6)
#   idf.py -B build-devkit -D SDKCONFIG=build-devkit/sdkconfig \
#          -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.devkit-sim" build
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(can-adjust)
