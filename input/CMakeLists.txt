# Controllers, keyboard and mouse as Xbox gamepads.
find_package(SDL3 REQUIRED CONFIG GLOBAL)
add_library(duke_input STATIC src/input.cpp)
target_include_directories(duke_input PUBLIC include)
target_link_libraries(duke_input PUBLIC duke_runtime SDL3::SDL3)
