# Native sound: DirectSound as the Xbox had it, on SDL.
find_package(SDL3 REQUIRED CONFIG GLOBAL)
add_library(duke_audio STATIC src/dsound.cpp)
target_include_directories(duke_audio PUBLIC include)
target_link_libraries(duke_audio PUBLIC duke_runtime SDL3::SDL3)
