cmake_minimum_required(VERSION 3.16)
project(fastthumb LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(FASTTHUMB_SYSTEM_DAV1D "Link against system dav1d headers instead of runtime dlopen v7 ABI" OFF)

add_executable(fastthumb src/fastthumb.c)

if(FASTTHUMB_SYSTEM_DAV1D)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(DAV1D REQUIRED IMPORTED_TARGET dav1d)
    target_compile_definitions(fastthumb PRIVATE FASTTHUMB_USE_SYSTEM_DAV1D=1)
    target_link_libraries(fastthumb PRIVATE PkgConfig::DAV1D)
endif()

if(MSVC)
    target_compile_options(fastthumb PRIVATE /W4 /O2)
else()
    target_compile_options(fastthumb PRIVATE -Wall -Wextra -O2)
    target_link_libraries(fastthumb PRIVATE m)
    if(NOT WIN32)
        target_link_libraries(fastthumb PRIVATE ${CMAKE_DL_LIBS})
    endif()
endif()

install(TARGETS fastthumb RUNTIME DESTINATION bin)
