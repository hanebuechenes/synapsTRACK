cmake_minimum_required(VERSION 3.20)
project(synapsTRACK VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SYNAPSTRACK_BUILD_CLI "Build CLI binary synapstrack_cli" ON)
option(SYNAPSTRACK_BUILD_TESTS "Build render test binary synapstrack_render" ON)
option(SYNAPSTRACK_WITH_SDL2 "Build ImGui+SDL2 frontend target synapstrack_gui" OFF)

add_compile_options(-Wall -Wextra -Wpedantic)

add_library(synapstrack_core STATIC
    src/dsp/dsp_registry.cpp
    src/dsp/adapters/synaps_dsp_adapter.cpp
    src/seq/midi_loader.cpp
    src/seq/sequencer.cpp
    src/mix/track.cpp
    src/mix/mixer.cpp
    src/io/project_io.cpp
    src/io/brain_client.cpp
    src/io/wav_writer.cpp
)

target_include_directories(synapstrack_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/../synapsDSP/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../synapsDSP
)

# Hier spaeter deine synapsDSP-Library oder -Quellen einbinden:
# target_link_libraries(synapstrack_core PUBLIC synapsdsp)
target_link_libraries(synapstrack_core PUBLIC m dl)

if(SYNAPSTRACK_BUILD_CLI)
    add_executable(synapstrack_cli
        src/main.cpp
    )
    target_link_libraries(synapstrack_cli PRIVATE synapstrack_core)
endif()

if(SYNAPSTRACK_WITH_SDL2)
    find_package(SDL2 REQUIRED)
    include(FetchContent)

    set(IMGUI_LOCAL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
    if(EXISTS "${IMGUI_LOCAL_DIR}/imgui.cpp")
        set(imgui_SOURCE_DIR "${IMGUI_LOCAL_DIR}")
    else()
        FetchContent_Declare(
            imgui
            GIT_REPOSITORY https://github.com/ocornut/imgui.git
            GIT_TAG v1.91.5
            GIT_SHALLOW TRUE
        )
        FetchContent_MakeAvailable(imgui)
    endif()

    add_library(synapstrack_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl2.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer2.cpp
    )
    target_include_directories(synapstrack_imgui
        PUBLIC
            ${imgui_SOURCE_DIR}
            ${imgui_SOURCE_DIR}/backends
    )
    target_link_libraries(synapstrack_imgui PUBLIC SDL2::SDL2)

    add_executable(synapstrack_gui
        src/ui/sdl_main.cpp
    )
    target_link_libraries(synapstrack_gui PRIVATE synapstrack_core synapstrack_imgui SDL2::SDL2)
endif()

if(SYNAPSTRACK_BUILD_TESTS)
    add_executable(synapstrack_render
        tests/test_render.cpp
    )
    target_compile_definitions(synapstrack_render PRIVATE SYNAPSTRACK_TEST_MAIN=1)
    target_link_libraries(synapstrack_render PRIVATE synapstrack_core)
endif()
