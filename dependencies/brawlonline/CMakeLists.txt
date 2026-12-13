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

add_library(brawlonline_picojson STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/picojson/picojson.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/picojson/picojson.h
)
target_include_directories(brawlonline_picojson PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/picojson)
add_library(brawlonline::picojson ALIAS brawlonline_picojson)
