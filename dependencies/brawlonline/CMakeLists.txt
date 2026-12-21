# Vendored BrawlOnline.net wire-protocol dependencies (see PINNED.json).
# Uses upstream enet/enet/CMakeLists.txt unmodified and applies BrawlOnline's IPv6 wrapper.

add_subdirectory(enet/enet EXCLUDE_FROM_ALL)

if(MSVC)
  target_compile_options(enet PRIVATE /W0)
else()
  target_compile_options(enet PRIVATE -w)
endif()

set(BRAWLONLINE_ENET_V4_RENAMES
  enet_socket_create=enet_v4_socket_create
  enet_socket_bind=enet_v4_socket_bind
  enet_socket_get_address=enet_v4_socket_get_address
  enet_socket_connect=enet_v4_socket_connect
  enet_socket_send=enet_v4_socket_send
  enet_socket_receive=enet_v4_socket_receive
  enet_socket_destroy=enet_v4_socket_destroy
  enet_address_set_host_ip=enet_v4_address_set_host_ip
  enet_address_set_host=enet_v4_address_set_host
  enet_address_get_host_ip=enet_v4_address_get_host_ip
  enet_address_get_host=enet_v4_address_get_host
)

set_source_files_properties(
  ${CMAKE_CURRENT_SOURCE_DIR}/enet/enet/win32.c
  ${CMAKE_CURRENT_SOURCE_DIR}/enet/enet/unix.c
  TARGET_DIRECTORY enet
  PROPERTIES COMPILE_DEFINITIONS "${BRAWLONLINE_ENET_V4_RENAMES}"
)

target_sources(enet PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/enet/ipv6/enet_ipv6.c)
target_include_directories(enet PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/enet/enet/include
  ${CMAKE_CURRENT_SOURCE_DIR}/enet/ipv6
)
target_compile_definitions(enet PUBLIC ENET_BRAWL_IPV6=1)
if(WIN32)
  target_link_libraries(enet PUBLIC ws2_32 winmm)
endif()
add_library(brawlonline::enet ALIAS enet)
if(NOT TARGET enet::enet)
  add_library(enet::enet ALIAS enet)
endif()

add_library(brawlonline_picojson STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/picojson/picojson.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/picojson/picojson.h
)
target_include_directories(brawlonline_picojson PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/picojson)
add_library(brawlonline::picojson ALIAS brawlonline_picojson)

# Optional/vendored brawl_online_core_standalone (shares mm/ticket/Ranked/Rooms/GameSetup stack).
set(CEMU_BRAWL_ONLINE_ROOT "" CACHE PATH "Path to brawlonline.net checkout or vendored core_vendor")
set(_bo_root "")
if(CEMU_BRAWL_ONLINE_ROOT AND EXISTS "${CEMU_BRAWL_ONLINE_ROOT}/core/standalone/CMakeLists.txt")
  set(_bo_root "${CEMU_BRAWL_ONLINE_ROOT}")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/core_vendor/core/standalone/CMakeLists.txt")
  set(_bo_root "${CMAKE_CURRENT_SOURCE_DIR}/core_vendor")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../brawlonline.net/core/standalone/CMakeLists.txt")
  get_filename_component(_bo_root "${CMAKE_CURRENT_SOURCE_DIR}/../../../brawlonline.net" ABSOLUTE)
endif()

if(_bo_root)
  message(STATUS "Cemu-Poyo: Enabling brawl_online_core_standalone from ${_bo_root}")
  set(BRAWL_ONLINE_ROOT "${_bo_root}" CACHE PATH "" FORCE)
  set(BRAWL_ONLINE_VERSION "cemu-poyo" CACHE STRING "" FORCE)
  set(BRAWL_ONLINE_GEKKONET_TARGET "GekkoNet" CACHE STRING "" FORCE)
  set(BRAWL_ONLINE_UI OFF CACHE BOOL "" FORCE)
  set(BRAWL_ONLINE_DOLPHIN_INPUT OFF CACHE BOOL "" FORCE)
  add_subdirectory("${_bo_root}/core/standalone" "${CMAKE_CURRENT_BINARY_DIR}/brawl_online_core" EXCLUDE_FROM_ALL)
  set(CEMU_HAS_BRAWL_ONLINE_CORE ON PARENT_SCOPE)
else()
  message(STATUS "Cemu-Poyo: brawl_online_core_standalone not found (set -DCEMU_BRAWL_ONLINE_ROOT=... or run sync_from_brawlonline.sh)")
  set(CEMU_HAS_BRAWL_ONLINE_CORE OFF PARENT_SCOPE)
endif()
