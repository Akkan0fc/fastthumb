cmake_minimum_required(VERSION 3.16)
project(fastthumb LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(fastthumb src/fastthumb.c)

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
