# the engine only reads WebP, the editor writes it too
file(GLOB WEBP_SRCS src/dec/*.c src/dsp/*.c src/enc/*.c src/utils/*.c sharpyuv/*.c)

add_library(webp STATIC ${WEBP_SRCS})

target_include_directories(webp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

if(NOT EMSCRIPTEN OR EMSCRIPTEN_THREAD_SUPPORT)
    find_package(Threads REQUIRED)
    target_link_libraries(webp PRIVATE Threads::Threads)
    target_compile_definitions(webp PRIVATE WEBP_USE_THREAD)
endif()

if(EMSCRIPTEN AND EMSCRIPTEN_THREAD_SUPPORT)
    target_compile_options(webp PRIVATE -pthread)
endif()
