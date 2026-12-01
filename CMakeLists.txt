cmake_minimum_required(VERSION 3.20)
project(discord_music_bot LANGUAGES CXX)

include(FetchContent)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_VOICE_SUPPORT ON CACHE BOOL "" FORCE)
set(DPP_BUILD_TEST OFF CACHE BOOL "" FORCE)
set(DPP_INSTALL OFF CACHE BOOL "" FORCE)
set(DPP_NO_VCPKG ON CACHE BOOL "" FORCE)
set(DPP_NO_CONAN ON CACHE BOOL "" FORCE)

FetchContent_Declare(
  dpp
  GIT_REPOSITORY https://github.com/brainboxdotcc/DPP.git
  GIT_TAG v10.1.7
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(dpp)

find_package(Threads REQUIRED)

add_executable(discord-music-bot src/main.cpp)
target_link_libraries(discord-music-bot PRIVATE dpp Threads::Threads)
target_compile_options(discord-music-bot PRIVATE -Wall -Wextra -Wpedantic)
