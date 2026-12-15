cmake_minimum_required(VERSION 3.24)
project(mullion VERSION 1.1.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(BUILD_PLUGIN "Build the Hyprland C++ plugin (mullion.so)" ON)
option(BUILD_OVERLAY "Build the standalone GTK4 layer-shell overlay daemon" ON)

find_package(PkgConfig REQUIRED)

# ---------------------------------------------------------------------------
# 1. Hyprland Plugin (mullion.so)
# ---------------------------------------------------------------------------
if(BUILD_PLUGIN)
  pkg_check_modules(HYPRLAND REQUIRED IMPORTED_TARGET hyprland pixman-1 libdrm)

  add_library(mullion MODULE plugin/main.cpp)
  set_target_properties(mullion PROPERTIES
    PREFIX ""
    OUTPUT_NAME "mullion"
    CXX_VISIBILITY_PRESET default
  )
  target_include_directories(mullion PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(mullion PRIVATE PkgConfig::HYPRLAND)
  target_compile_options(mullion PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-gnu-unique -DWLR_USE_UNSTABLE)

  install(TARGETS mullion LIBRARY DESTINATION lib/mullion)
endif()

# ---------------------------------------------------------------------------
# 2. Standalone GTK4 + gtk4-layer-shell Overlay Daemon (mullion-overlay)
# ---------------------------------------------------------------------------
if(BUILD_OVERLAY)
  pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
  pkg_check_modules(GTK4_LAYER_SHELL REQUIRED IMPORTED_TARGET gtk4-layer-shell-0)
  pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
  pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)

  find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

  set(PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${PROTO_GEN_DIR}")

  set(WLR_TOPLEVEL_XML "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-foreign-toplevel-management-unstable-v1.xml")
  set(HYPR_EXPORT_XML "${CMAKE_CURRENT_SOURCE_DIR}/protocols/hyprland-toplevel-export-v1.xml")

  set(WLR_TOPLEVEL_H "${PROTO_GEN_DIR}/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h")
  set(WLR_TOPLEVEL_C "${PROTO_GEN_DIR}/wlr-foreign-toplevel-management-unstable-v1-protocol.c")
  set(HYPR_EXPORT_H "${PROTO_GEN_DIR}/hyprland-toplevel-export-v1-client-protocol.h")
  set(HYPR_EXPORT_C "${PROTO_GEN_DIR}/hyprland-toplevel-export-v1-protocol.c")

  add_custom_command(
    OUTPUT "${WLR_TOPLEVEL_H}" "${WLR_TOPLEVEL_C}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${WLR_TOPLEVEL_XML}" "${WLR_TOPLEVEL_H}"
    COMMAND "${WAYLAND_SCANNER}" private-code  "${WLR_TOPLEVEL_XML}" "${WLR_TOPLEVEL_C}"
    DEPENDS "${WLR_TOPLEVEL_XML}"
    COMMENT "Generating wlr-foreign-toplevel-management-unstable-v1 Wayland client protocol"
  )

  add_custom_command(
    OUTPUT "${HYPR_EXPORT_H}" "${HYPR_EXPORT_C}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${HYPR_EXPORT_XML}" "${HYPR_EXPORT_H}"
    COMMAND "${WAYLAND_SCANNER}" private-code  "${HYPR_EXPORT_XML}" "${HYPR_EXPORT_C}"
    DEPENDS "${HYPR_EXPORT_XML}"
    COMMENT "Generating hyprland-toplevel-export-v1 Wayland client protocol"
  )

  add_executable(mullion-overlay
    overlay/main.cpp
    overlay/capture.cpp
    "${WLR_TOPLEVEL_C}"
    "${HYPR_EXPORT_C}"
    "${WLR_TOPLEVEL_H}"
    "${HYPR_EXPORT_H}"
  )
  target_include_directories(mullion-overlay PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    "${PROTO_GEN_DIR}"
  )
  target_link_libraries(mullion-overlay PRIVATE
    PkgConfig::GTK4
    PkgConfig::GTK4_LAYER_SHELL
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::CAIRO
  )
  target_compile_options(mullion-overlay PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wno-unused-parameter>
  )

  install(TARGETS mullion-overlay RUNTIME DESTINATION bin)
endif()
