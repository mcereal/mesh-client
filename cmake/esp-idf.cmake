# The client as an ESP-IDF component: what CMakeLists.txt does instead of the rest of itself when
# ESP-IDF's build includes it (ESP_PLATFORM is set). Put the repository under a firmware's
# components/ as meshclient, beside inkwell, inkcell and inkstand (each a component the same way),
# and `REQUIRES meshclient`. The firmware supplies what the client cannot find for itself on a
# microcontroller: the radio, through a host link (mesh/transport/host.h), and the panel, through a
# host UI backend (mesh/app/host.h).
#
# Every source the host build compiles, the protobufs generated from proto/meshtastic as it
# generates them, and nanopb's runtime. What has no backend on ESP-IDF - Bluetooth, serial ports,
# the resolver and TLS under fetches and MQTT - is inkwell's to refuse at run time; the client
# compiles unchanged and finds those links unavailable, as it does where libdbus is missing.
#
# The generator needs a Python with protobuf and grpcio-tools, which ESP-IDF's own does not have:
# MESHCLIENT_NANOPB_PYTHON names one (the .venv scripts/setup-macos.sh makes has both), and is
# ESP-IDF's Python otherwise, for a CI image that installed them into it.
include(${CMAKE_CURRENT_LIST_DIR}/sources.cmake)
set(mc ${MESHCLIENT_ROOT})
set(nanopb ${mc}/third_party/nanopb)

# The client's state is megabytes - the app, its store, its caches - and a microcontroller's internal
# RAM is hundreds of kilobytes, so its .bss goes to PSRAM: a firmware turns on
# CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY and this fragment places every zero-initialised object
# of the component there. Generated, because a fragment names its archive and ESP-IDF names a
# component after its directory.
set(fragment ${CMAKE_CURRENT_BINARY_DIR}/meshclient_extram.lf)
file(WRITE ${fragment} "[mapping:${COMPONENT_NAME}_extram]\narchive: lib${COMPONENT_NAME}.a\nentries:\n    * (extram_bss)\n")
idf_component_register(
    SRCS ${MESHCLIENT_SOURCES} ${mc}/src/core/generated/ca_roots.c
         ${nanopb}/pb_common.c ${nanopb}/pb_encode.c ${nanopb}/pb_decode.c
    INCLUDE_DIRS ${mc}/include ${nanopb}
    LDFRAGMENTS ${fragment}
    REQUIRES inkwell inkcell inkstand)

# The version the About screen reports: the project's, as a development build stamps it.
file(STRINGS ${mc}/CMakeLists.txt project_line REGEX "^project\\(meshclient VERSION ")
string(REGEX REPLACE "^project\\(meshclient VERSION ([0-9.]+).*" "\\1" mc_version "${project_line}")
target_compile_definitions(${COMPONENT_LIB} PUBLIC MESHCLIENT_VERSION="${mc_version}-dev"
                                                   MESHCLIENT_DEFAULT_UI_BACKEND="host")

# The protobufs, generated into the build tree exactly as the host build generates them.
if(NOT DEFINED MESHCLIENT_NANOPB_PYTHON)
    idf_build_get_property(MESHCLIENT_NANOPB_PYTHON PYTHON)
endif()
set(proto_root ${mc}/proto/meshtastic)
set(generated ${CMAKE_CURRENT_BINARY_DIR}/generated/nanopb)
set(pb2_dir ${CMAKE_CURRENT_BINARY_DIR}/nanopb-pb2)
file(MAKE_DIRECTORY ${generated}/meshtastic ${pb2_dir})
set(generated_sources)
foreach(name mesh portnums interdevice config module_config telemetry channel apponly device_ui
             xmodem atak admin connection_status field_metadata storeforward localonly clientonly)
    set(proto ${proto_root}/meshtastic/${name}.proto)
    set(out_c ${generated}/meshtastic/${name}.pb.c)
    set(out_h ${generated}/meshtastic/${name}.pb.h)
    add_custom_command(
        OUTPUT ${out_c} ${out_h}
        COMMAND ${CMAKE_COMMAND} -E env NANOPB_PB2_TEMP_DIR=${pb2_dir}
                ${MESHCLIENT_NANOPB_PYTHON} ${nanopb}/generator/nanopb_generator.py
                -D ${generated} -I ${proto_root} -I ${proto_root}/meshtastic ${proto}
        DEPENDS ${proto}
        COMMENT "Generating nanopb sources for ${name}.proto"
        VERBATIM)
    list(APPEND generated_sources ${out_c})
endforeach()
target_sources(${COMPONENT_LIB} PRIVATE ${generated_sources})
target_include_directories(${COMPONENT_LIB} PUBLIC ${generated})

# The host's warnings, but as gnu17 without -Wpedantic: ESP-IDF's own headers use asm and
# #include_next. The host builds hold the code to strict C17.
target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu17 -Wall -Wextra)
# No function may take more than 24 KB of stack. A desktop's main thread has megabytes and hid
# records of hundreds of kilobytes on it; a FreeRTOS task has what its creator gave it, and the
# overflow is a crash in whatever ran next. A record that size is static or the caller's, never a
# local - see mesh_ui_store_view_of().
target_compile_options(${COMPONENT_LIB} PRIVATE -Wframe-larger-than=24576
                                                -Werror=frame-larger-than=24576)
