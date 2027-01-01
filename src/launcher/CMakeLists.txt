# Small front program for the all-in-one Windows zip: unpacks a PAL disc image and starts the
# matching game. It needs no generated code, so it can also be configured on its own:
#   cmake -S src/launcher -B build/launcher -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake_minimum_required(VERSION 3.21)

project(dothack_launcher LANGUAGES CXX)

add_executable(dothack_launcher WIN32 dothack_launcher.cpp)

target_compile_features(dothack_launcher PRIVATE cxx_std_20)
target_compile_definitions(dothack_launcher PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)

set_target_properties(dothack_launcher PROPERTIES
    OUTPUT_NAME "dothack-recomp"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/extern/PS2Recomp/ps2xRuntime"
)

if(MSVC)
    target_compile_options(dothack_launcher PRIVATE /W4 /utf-8)
endif()
