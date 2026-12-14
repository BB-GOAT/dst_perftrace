cmake_minimum_required(VERSION 3.20)
project(dst_server_perftrace LANGUAGES CXX)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/patch_tracy.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/tracy/public" "${CMAKE_CURRENT_BINARY_DIR}/tracy"
    COMMAND_ERROR_IS_FATAL ANY)
add_library(dst_server_perftrace SHARED perftrace.cpp engine_trace.cpp "${CMAKE_CURRENT_BINARY_DIR}/tracy/TracyClient.cpp")
target_compile_features(dst_server_perftrace PRIVATE cxx_std_17)
target_compile_options(dst_server_perftrace PRIVATE /utf-8 /O2 /W3)
target_compile_definitions(dst_server_perftrace PRIVATE TRACY_ENABLE TRACY_ON_DEMAND
    TRACY_DELAYED_INIT TRACY_MANUAL_LIFETIME TRACY_NO_SYSTEM_TRACING TRACY_NO_CONTEXT_SWITCH
    TRACY_NO_SAMPLING TRACY_NO_CRASH_HANDLER TRACY_NO_FRAME_IMAGE TRACY_ONLY_LOCALHOST
    TRACY_DATA_PORT=8087 TRACY_BROADCAST_PORT=8086 TRACY_NO_EXIT)
target_include_directories(dst_server_perftrace PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/tracy")
set_target_properties(dst_server_perftrace PROPERTIES SUFFIX ".dll.pkg")
option(DCP_BUILD_TESTS "Build isolated native hook fixture" OFF)
if(DCP_BUILD_TESTS)
    add_library(dcp_trace_fixture SHARED tests/trace_fixture.cpp)
endif()
