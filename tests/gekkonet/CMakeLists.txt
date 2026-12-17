cmake_minimum_required(VERSION 3.20)
project(GekkoSessionId LANGUAGES CXX)
enable_testing()

get_filename_component(lib "../../dependencies/gekkonet/GekkoLib" ABSOLUTE)
file(GLOB sources CONFIGURE_DEPENDS "${lib}/src/*.cpp")
list(REMOVE_ITEM sources "${lib}/src/backend.cpp")

# Control only the clock and the random draw in a build-tree copy. Keep the
# constructor, its distribution bounds and the entire protocol under test.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${lib}/src/backend.cpp")
file(READ "${lib}/src/backend.cpp" backend)
# Allow the initial request and disconnect (>200 ms), without health traffic (<500 ms).
string(REPLACE "steady_clock::now()" "steady_clock::time_point(milliseconds(300))" backend "${backend}")
string(REPLACE "magic(rd)" "DrawMagic(magic, rd)" backend "${backend}")
# Also run against the original constructor. It reseeds inside each session.
string(REPLACE "std::time(nullptr)" "legacySeed" backend "${backend}")
if(NOT MSVC)
    string(REPLACE "std::rand()" "LegacyMagic(legacySeed)" backend "${backend}")
endif()
if(NOT backend MATCHES "DrawMagic|legacySeed")
    message(FATAL_ERROR "GekkoNet session ID generation changed. Check the test fixture.")
endif()
file(CONFIGURE OUTPUT backend.inc CONTENT "@backend@" @ONLY)

add_executable(GekkoSessionId session_id.cpp ${sources})
target_compile_features(GekkoSessionId PRIVATE cxx_std_20)
target_compile_definitions(GekkoSessionId PRIVATE GEKKONET_STATIC GEKKONET_NO_ASIO)
target_include_directories(GekkoSessionId PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${lib}/include" "${lib}/include/private" "${lib}/thirdparty")

foreach(case IN ITEMS healthy left right mixed zero)
    add_test(NAME GekkoSessionId.${case} COMMAND GekkoSessionId ${case})
    set_tests_properties(GekkoSessionId.${case} PROPERTIES TIMEOUT 5)
endforeach()
