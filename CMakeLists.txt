cmake_minimum_required(VERSION 3.16)
project(ascii_player CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ── Найти OpenCV ─────────────────────────────────────────────────
# Если vcpkg: передай -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake
find_package(OpenCV REQUIRED)

add_executable(player WIN32 player.cpp)

# Нужен /SUBSYSTEM:CONSOLE чтобы видеть консоль
set_target_properties(player PROPERTIES
    LINK_FLAGS "/SUBSYSTEM:CONSOLE"
)

target_include_directories(player PRIVATE ${OpenCV_INCLUDE_DIRS})
target_link_libraries(player
    PRIVATE
    ${OpenCV_LIBS}
    winmm       # mciSendString, Beep
)

# Release по умолчанию
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

message(STATUS "OpenCV version: ${OpenCV_VERSION}")
message(STATUS "OpenCV libs:    ${OpenCV_LIBS}")
