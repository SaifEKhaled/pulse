# ---------------------------------------------------------------------------
# PULSE — src/ build configuration
# ---------------------------------------------------------------------------
# This file defines actual build targets (executables/libraries). The root
# CMakeLists.txt only sets project-wide settings and delegates here.

add_subdirectory(storage)

# Line format shared by the CLI and the benchmark.
add_library(pulse_lines STATIC line_format.cpp)
target_link_libraries(pulse_lines PUBLIC storage)

add_executable(pulse
    main.cpp
)

target_link_libraries(pulse PRIVATE storage pulse_lines)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
