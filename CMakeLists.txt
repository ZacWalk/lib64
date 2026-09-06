cmake_minimum_required(VERSION 3.21)

project(lib64 LANGUAGES CXX VERSION 0.1.0)

# Release builds are compiled for speed. A release preset that builds RelWithDebInfo for its PDBs would otherwise have
# CMake downgrade /O2's implied /Ob2 to /Ob1, limiting inlining to functions marked inline. Replaced rather than
# appended, since appending /Ob2 leaves both on the command line and makes every compile report D9025.
if(MSVC)
    foreach(lang IN ITEMS C CXX)
        if(DEFINED CMAKE_${lang}_FLAGS_RELWITHDEBINFO)
            string(REGEX REPLACE "(^| )/Ob1( |$)" "\\1/Ob2\\2"
                CMAKE_${lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${lang}_FLAGS_RELWITHDEBINFO}")
        endif()
    endforeach()
endif()

# The emulator core is standard C++23 with no platform surface: it builds with
# MSVC on Windows (x64, x86, ARM64), GCC on Linux and Clang on macOS. The app
# builds on Windows, Linux and macOS, and neither the app nor the suite is built
# when another project brings lib64 in through add_subdirectory or FetchContent.
include(CMakeDependentOption)
cmake_dependent_option(LIB64_BUILD_APP "Build the desktop app" ON
    "WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL Linux;PROJECT_IS_TOP_LEVEL" OFF)

if(LIB64_BUILD_APP)
    # libdesktop's pin is in cmake/dd-dependencies.json. A sibling ../libdesktop checkout is built in its place when
    # there is one, so a local edit there reaches this build at once; CI and a fresh clone build the pin. Only the
    # app needs it, so it is declared for this recipe rather than loaded with every dependency.
    option(DD_SIBLINGS "Build a dependency from the sibling checkout its declaration names, where one exists" ON)
    include(FetchContent)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dependencies.cmake")
    dd_dependency_arguments("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dd-dependencies.json" libdesktop libdesktop_acquisition)
    FetchContent_Declare(libdesktop ${libdesktop_acquisition})
    FetchContent_MakeAvailable(libdesktop)
endif()

function(lib64_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /MP /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

# Every build tree writes its executables to bin/, so a 32-bit tree carries the
# width in their names, as the Visual Studio projects did, rather than
# overwriting the 64-bit ones.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(lib64_bits 32)
else()
    set(lib64_bits 64)
endif()

# The emulator core: no platform surface, so the tests can drive it headlessly.
# A host sees include/ alone; src/ is the library's own.
add_library(lib64 STATIC
    include/lib64/assembler.h
    include/lib64/basic.h
    include/lib64/debug.h
    include/lib64/keyboard.h
    include/lib64/listing.h
    include/lib64/machine.h
    include/lib64/media.h
    include/lib64/result.h
    include/lib64/sid.h
    include/lib64/video.h
    src/assembler.cpp
    src/basic.cpp
    src/cartridge.cpp
    src/cpu.cpp
    src/debug.cpp
    src/disk.cpp
    src/listing.cpp
    src/machine.cpp
    src/opcodes.cpp
    src/result.cpp
    src/rom-chars.cpp
    src/rom-kernal-basic.cpp
    src/rom-kernal.cpp
    src/sid.cpp
    src/vic.cpp
)
add_library(lib64::lib64 ALIAS lib64)

# lib64/version.h, from the project's version, beside the public headers.
configure_file(cmake/version.h.in "${PROJECT_BINARY_DIR}/include/lib64/version.h" @ONLY)
target_sources(lib64 PRIVATE "${PROJECT_BINARY_DIR}/include/lib64/version.h")

target_compile_features(lib64 PUBLIC cxx_std_23)
target_include_directories(lib64
    PUBLIC
        "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
        "$<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/include>"
    PRIVATE
        src)
lib64_warnings(lib64)

# The host library: a C64 run live and SID tunes rendered for a desktop host, over libdesktop, which Diffractor,
# ImageWalker and any other host share. Built wherever libdesktop is - lib64's own app brings it in, and so does a host
# that adds lib64 after libdesktop - so the core keeps no platform surface of its own.
if(TARGET libdesktop::platform)
    add_library(lib64_host STATIC
        host/include/lib64/host/session.h
        host/include/lib64/host/sid_render.h
        host/src/session.cpp
        host/src/sid_render.cpp
    )
    add_library(lib64::host ALIAS lib64_host)
    target_compile_features(lib64_host PUBLIC cxx_std_23)
    target_include_directories(lib64_host PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/host/include>")
    target_link_libraries(lib64_host PUBLIC lib64::lib64 libdesktop::platform)
    lib64_warnings(lib64_host)
    if(MSVC)
        target_compile_options(lib64_host PRIVATE /EHsc)
    endif()
endif()

if(LIB64_BUILD_APP)
    libdesktop_add_app(app8bit
        SOURCES     app/app.cpp
        ICON        app/res/c64.ico
        DESCRIPTION "lib64 - Commodore 64 emulator"
        OUTPUT_NAME app8bit
    )
    target_link_libraries(app8bit PRIVATE lib64::lib64 libdesktop::ui)
    lib64_warnings(app8bit)
    if(MSVC)
        target_compile_options(app8bit PRIVATE /EHsc)
    endif()

    set_target_properties(app8bit PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${PROJECT_SOURCE_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PROJECT_SOURCE_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PROJECT_SOURCE_DIR}/bin"
    )
    # The historical names, app8bit64r / app8bit64d, rather than a plain suffix.
    set_target_properties(app8bit PROPERTIES
        OUTPUT_NAME_DEBUG app8bit${lib64_bits}d
        OUTPUT_NAME_RELEASE app8bit${lib64_bits}r
    )
endif()

if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
endif()
if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING)
    # The emulator's own console suite, which exercises the core directly: it
    # reaches the chips through src/, which no host can.
    add_executable(lib64_tests test/emulator-tests.cpp test/listing-tests.cpp)
    target_link_libraries(lib64_tests PRIVATE lib64::lib64)
    target_include_directories(lib64_tests PRIVATE src)
    lib64_warnings(lib64_tests)
    set_target_properties(lib64_tests PROPERTIES
        DEBUG_POSTFIX d
        RUNTIME_OUTPUT_DIRECTORY "${PROJECT_SOURCE_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PROJECT_SOURCE_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PROJECT_SOURCE_DIR}/bin"
    )
    if(lib64_bits EQUAL 32)
        set_target_properties(lib64_tests PROPERTIES OUTPUT_NAME lib64_tests32)
    endif()
    add_test(NAME lib64_emulator COMMAND lib64_tests)
    set_tests_properties(lib64_emulator PROPERTIES TIMEOUT 300 LABELS "lib64;headless")

    # The host library's suite: a session on its thread, the host's keys and a tune rendered.
    if(TARGET lib64_host)
        add_executable(lib64_host_tests test/host-tests.cpp)
        target_link_libraries(lib64_host_tests PRIVATE lib64::host)
        lib64_warnings(lib64_host_tests)
        if(MSVC)
            target_compile_options(lib64_host_tests PRIVATE /EHsc)
        endif()
        set_target_properties(lib64_host_tests PROPERTIES
            DEBUG_POSTFIX d
            RUNTIME_OUTPUT_DIRECTORY "${PROJECT_SOURCE_DIR}/bin"
            RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PROJECT_SOURCE_DIR}/bin"
            RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PROJECT_SOURCE_DIR}/bin"
        )
        if(lib64_bits EQUAL 32)
            set_target_properties(lib64_host_tests PROPERTIES OUTPUT_NAME lib64_host_tests32)
        endif()
        add_test(NAME lib64_host COMMAND lib64_host_tests)
        set_tests_properties(lib64_host PROPERTIES TIMEOUT 120 LABELS "lib64;headless")
    endif()

    if(LIB64_BUILD_APP)
        if(WIN32)
            add_test(NAME lib64_app_manifest COMMAND "${CMAKE_COMMAND}"
                "-DEXE=$<TARGET_FILE:app8bit>" -P "${PROJECT_SOURCE_DIR}/test/manifest.cmake")
            set_tests_properties(lib64_app_manifest PROPERTIES TIMEOUT 30 LABELS "lib64;headless")
        endif()

        add_test(NAME lib64_app_headless COMMAND "$<TARGET_FILE:app8bit>" -test)
        set_tests_properties(lib64_app_headless PROPERTIES TIMEOUT 120 LABELS "lib64;headless")
        if(NOT WIN32)
            # SDL's offscreen video driver opens the app's window with no display.
            set_tests_properties(lib64_app_headless PROPERTIES ENVIRONMENT "SDL_VIDEODRIVER=offscreen")
        endif()
        # The app's agent session, driven as an agent drives it, out of sight.
        libdesktop_add_agent_test(app8bit LABELS "lib64;headless")
        find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME app8bit-mcp
                COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/test/test_mcp_session.py"
                        "${libdesktop_SOURCE_DIR}/tools" "$<TARGET_FILE:app8bit>")
            set_tests_properties(app8bit-mcp PROPERTIES LABELS "lib64;headless" TIMEOUT 120)
            if(NOT WIN32)
                set_tests_properties(app8bit-mcp PROPERTIES ENVIRONMENT "SDL_VIDEODRIVER=offscreen;SDL_AUDIO_DRIVER=dummy")
            endif()
        endif()
    endif()
endif()
