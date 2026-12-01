# The client as an ESP-IDF component, built for an ESP32-S3 with the inkwell, inkcell and inkstand
# it pins: the check that the whole client - every source, the generated protobufs - compiles and
# links for a microcontroller, with its state in PSRAM. CI builds it.
#
#   . $IDF_PATH/export.sh
#   idf.py -DMESHCLIENT_NANOPB_PYTHON=$PWD/../../.venv/bin/python3 set-target esp32s3 build
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(meshclient-esp-idf-check)
