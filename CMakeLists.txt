cmake_minimum_required(VERSION 3.15)
project(ws_chat_server C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# MSVC: link the C runtime statically so the .exe also runs on a PC without the VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT WIN32)
    message(FATAL_ERROR "This project uses Winsock2 and must be built for Windows.")
endif()

# Everything except main.c goes into one static library, so the server and
# the unit tests compile the SAME code.
add_library(wschat_core STATIC
    src/base64.c
    src/client.c
    src/logger.c
    src/message.c
    src/ratelimit.c
    src/room.c
    src/server.c
    src/sha1.c
    src/socket.c
    src/websocket.c)
target_include_directories(wschat_core PUBLIC src)
target_link_libraries(wschat_core PUBLIC ws2_32)

if(MSVC)
    target_compile_options(wschat_core PUBLIC /W4 /utf-8)
    target_compile_definitions(wschat_core PUBLIC _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(wschat_core PUBLIC -Wall -Wextra -Wpedantic -Wno-unused-parameter)
    if(MINGW)
        # Self-contained .exe: no libgcc/libwinpthread DLLs needed on another PC.
        target_link_options(wschat_core PUBLIC -static)
    endif()
endif()

add_executable(wschat_server src/main.c)
target_link_libraries(wschat_server PRIVATE wschat_core)

# ---- tests ----
enable_testing()
add_executable(test_unit tests/test_unit.c)
target_link_libraries(test_unit PRIVATE wschat_core)
add_test(NAME unit COMMAND test_unit)

# Integration tests need Python + `pip install -r tests/requirements.txt`.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME integration
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_integration.py $<TARGET_FILE:wschat_server>
             WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
endif()
