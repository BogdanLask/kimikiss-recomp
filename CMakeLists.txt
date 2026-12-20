cmake_minimum_required(VERSION 3.21)

project(KimiKissRecomp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Build the PS2Recomp toolchain plus the game runner, but skip the optional
# tools that need extra SDKs or are not used for a first boot.
set(PS2X_BUILD_RECOMP ON)
set(PS2X_BUILD_ANALYZER ON)
set(PS2X_BUILD_RUNTIME ON)
set(PS2X_BUILD_TEST OFF)
set(PS2X_BUILD_STUDIO OFF)

# Game-project hooks implemented in the vendored ps2xRuntime/CMakeLists.txt.
# The generated C++ is intentionally untracked and must be produced with
# ps2_recomp from game/kimikiss/kimikiss.toml before building ps2EntryRunner.
set(PS2X_RUNNER_SOURCE_DIR "${CMAKE_SOURCE_DIR}/generated/ee" CACHE PATH
    "Directory containing generated recompiled sources" FORCE)
set(PS2X_RUNNER_EXTRA_SOURCES "${CMAKE_SOURCE_DIR}/src/kimikiss_overrides.cpp" CACHE STRING
    "KimiKiss-specific runtime overrides" FORCE)
set(PS2X_RUNNER_MAIN "" CACHE FILEPATH
    "Optional custom ps2EntryRunner entry point" FORCE)

add_subdirectory(third_party/PS2Recomp)
