cmake_minimum_required(VERSION 3.21)

project(lib64 LANGUAGES C VERSION 0.2.0)

# The Commodore 64 emulator in C17 (src/, include/lib64/): no platform surface and no system call, its memory and its
# media the caller's. lib64::roms carries the ROM images it ships, and lib64::sid renders SID tunes over its public API.
# Over libdesktop, in C too: lib64::host (host/), the machine run live - its thread, its sound, the host's keys - which
# Diffractor and ImageWalker 3.0 build over the libdesktop they bring in first, and app8bit (app/), the desktop
# emulator and debugger, which lib64 on its own builds with LIB64_APPS. The suites, C on tests/dd_test.h, are built only
# when lib64 is the top-level project.

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# dd's C settings, the same script in every repository: dd_c_target(target) on every first-party C target.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dd-c.cmake")

option(DD_SIBLINGS "Build dependencies from sibling checkouts where present" ON)
set(_lib64_default_apps OFF)
if(DD_SIBLINGS AND NOT IS_SYMLINK "${PROJECT_SOURCE_DIR}/../libdesktop"
   AND EXISTS "${PROJECT_SOURCE_DIR}/../libdesktop/include/libdesktop/platform/audio.h")
    set(_lib64_default_apps ON)
endif()
option(LIB64_APPS "Build the desktop app (app8bit) on libdesktop when lib64 is the top-level project" ${_lib64_default_apps})
option(LIB64_SANITIZE "Instrument lib64, its dependencies and tests with ASan (and fatal UBSan with GCC)" OFF)

if(PROJECT_IS_TOP_LEVEL OR DD_WORKSPACE_BUILD)
    include(CTest)
endif()
set(LIB64_TESTS OFF)
if((PROJECT_IS_TOP_LEVEL OR DD_WORKSPACE_BUILD) AND BUILD_TESTING)
    set(LIB64_TESTS ON)
endif()
# C++ is for the header checks, which compile each public header as C++ too: a public header is C that also compiles
# as C++ (dd's docs/c.md).
if(LIB64_TESTS)
    enable_language(CXX)
endif()
get_property(_lib64_languages GLOBAL PROPERTY ENABLED_LANGUAGES)
list(REMOVE_ITEM _lib64_languages NONE RC)

if(LIB64_SANITIZE)
    if(MSVC)
        # ASan cannot be combined with the run-time checks CMake's Debug flags ask for.
        foreach(lang IN LISTS _lib64_languages)
            string(REGEX REPLACE "/RTC[1csu]+" "" CMAKE_${lang}_FLAGS_DEBUG "${CMAKE_${lang}_FLAGS_DEBUG}")
        endforeach()
        set(CMAKE_MSVC_RUNTIME_CHECKS "")
        add_compile_options(/fsanitize=address)
        add_link_options(/INCREMENTAL:NO)
    elseif(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
    else()
        add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address)
    endif()
endif()

# Release builds are compiled for speed. A release preset that builds RelWithDebInfo for its PDBs would otherwise have
# CMake downgrade /O2's implied /Ob2 to /Ob1, limiting inlining to functions marked inline. Replaced rather than
# appended, since appending /Ob2 leaves both on the command line and makes every compile report D9025.
if(MSVC)
    foreach(lang IN LISTS _lib64_languages)
        if(DEFINED CMAKE_${lang}_FLAGS_RELWITHDEBINFO)
            string(REGEX REPLACE "(^| )/Ob1( |$)" "\\1/Ob2\\2"
                CMAKE_${lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${lang}_FLAGS_RELWITHDEBINFO}")
        endif()
    endforeach()
endif()

# Every build tree writes its executables to bin/, so a 32-bit tree carries the width in their names rather than
# overwriting the 64-bit ones. A sanitizer build keeps its own in the build tree.
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
    set(lib64_bits 32)
else()
    set(lib64_bits 64)
endif()
if(LIB64_SANITIZE)
    set(_lib64_output_dir "${PROJECT_BINARY_DIR}/bin")
else()
    set(_lib64_output_dir "${PROJECT_SOURCE_DIR}/bin")
endif()

function(lib64_output target)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_lib64_output_dir}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${_lib64_output_dir}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${_lib64_output_dir}"
        RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${_lib64_output_dir}")
endfunction()

set(lib64_public_headers
    include/dd.h
    include/lib64/assembler.h
    include/lib64/basic.h
    include/lib64/debug.h
    include/lib64/keyboard.h
    include/lib64/listing.h
    include/lib64/machine.h
    include/lib64/media.h
    include/lib64/roms.h
    include/lib64/sid.h
    include/lib64/sid_analysis.h
    include/lib64/sid_render.h
    include/lib64/video.h
)

# The emulator core. A host sees include/ alone - dd.h is there, beside lib64/ - and src/ is the library's own.
add_library(lib64 STATIC
    include/dd.h
    include/lib64/assembler.h
    include/lib64/basic.h
    include/lib64/debug.h
    include/lib64/keyboard.h
    include/lib64/listing.h
    include/lib64/machine.h
    include/lib64/media.h
    include/lib64/sid.h
    include/lib64/sid_analysis.h
    include/lib64/video.h
    src/assembler.c
    src/basic.c
    src/c64_base.c
    src/c64_base.h
    src/cartridge.c
    src/cartridge.h
    src/cpu.c
    src/cpu.h
    src/debug.c
    src/disk.c
    src/disk.h
    src/disk_image.c
    src/keyboard.c
    src/listing.c
    src/machine.c
    src/machine_bus.c
    src/machine_clock.c
    src/machine_media.c
    src/tap.c
    src/machine_sid.c
    src/machine_state.h
    src/opcodes.c
    src/opcodes.h
    src/sid.c
    src/sid.h
    src/sid_analysis.c
    src/vic.c
    src/vic.h
)
add_library(lib64::lib64 ALIAS lib64)
dd_c_target(lib64)

# lib64/version.h, from the project's version, beside the public headers.
configure_file(cmake/version.h.in "${PROJECT_BINARY_DIR}/include/lib64/version.h" @ONLY)
target_sources(lib64 PRIVATE "${PROJECT_BINARY_DIR}/include/lib64/version.h")

target_include_directories(lib64
    PUBLIC
        "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
        "$<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/include>"
    PRIVATE
        "${PROJECT_SOURCE_DIR}/src")
# The sound and the SID analysis use the C math library, which is a separate library off Windows.
if(NOT MSVC)
    target_link_libraries(lib64 PUBLIC m)
endif()

# The KERNAL, BASIC and character ROM images lib64 ships (lib64/roms.h): what a host passes in a c64_config when it
# brings no ROMs of its own. The images are their copyright holders'.
add_library(lib64_roms STATIC EXCLUDE_FROM_ALL
    include/lib64/roms.h
    src/rom-chars.c
    src/rom-kernal-basic.c
    src/rom-kernal.c
    src/rom_images.h
    src/roms.c
)
add_library(lib64::roms ALIAS lib64_roms)
dd_c_target(lib64_roms)
target_link_libraries(lib64_roms PUBLIC lib64::lib64)
target_include_directories(lib64_roms PRIVATE "${PROJECT_SOURCE_DIR}/src")

# SID tunes as a stream a player reads (lib64/sid_render.h), over lib64's public API alone: the host's reader, locks
# and allocator, and no system call.
add_library(lib64_sid STATIC
    include/lib64/sid_render.h
    src/sid_render.c
)
add_library(lib64::sid ALIAS lib64_sid)
dd_c_target(lib64_sid)
target_link_libraries(lib64_sid PUBLIC lib64::lib64)

# libdesktop: a consumer that brings lib64 in after it - Diffractor, ImageWalker 3.0 - has it already, and lib64 on its
# own fetches it for its app. Its pin is in cmake/dd-dependencies.json; a sibling ../libdesktop checkout is built in its
# place when there is one, so a local edit there reaches this build at once, while CI and a fresh clone build the pin.
if((PROJECT_IS_TOP_LEVEL OR DD_WORKSPACE_BUILD) AND LIB64_APPS AND NOT TARGET libdesktop::platform)
    include(FetchContent)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dependencies.cmake")
    dd_dependency_arguments("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dd-dependencies.json" libdesktop libdesktop_acquisition)
    FetchContent_Declare(libdesktop ${libdesktop_acquisition})
    FetchContent_MakeAvailable(libdesktop)
endif()

if(TARGET libdesktop::platform AND TARGET libdesktop::sys)
    # The machine run live (lib64/host/session.h): a session's thread, its sound through the platform's audio, and the
    # host's keys on the C64's, in C over libdesktop's platform with its caller's allocator. A host brings the ROMs,
    # c64_roms_builtin()'s or its own.
    add_library(lib64_host STATIC
        host/include/lib64/host/session.h
        host/src/session.c
    )
    add_library(lib64::host ALIAS lib64_host)
    dd_c_target(lib64_host)
    target_include_directories(lib64_host PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/host/include>")
    target_link_libraries(lib64_host PUBLIC lib64::lib64 lib64::roms libdesktop::platform)
endif()

if((PROJECT_IS_TOP_LEVEL OR DD_WORKSPACE_BUILD) AND LIB64_APPS)
    if(NOT TARGET libdesktop::ui OR NOT COMMAND libdesktop_add_app)
        message(FATAL_ERROR "app8bit requires libdesktop's views (libdesktop::ui and libdesktop_add_app). Use a compatible sibling checkout or configure with -DLIB64_APPS=OFF.")
    endif()
    # app8bit, the desktop emulator and debugger: C17 on libdesktop's views (app/app.h).
    libdesktop_add_app(app8bit
        SOURCES
            app/agent.c
            app/app.h
            app/machine.c
            app/main.c
            app/selftest.c
            app/symbols.c
            app/tools.c
            app/tools_debug.c
            app/views.c
        ICON        app/res/c64.ico
        DESCRIPTION "lib64 - Commodore 64 emulator"
        OUTPUT_NAME app8bit
    )
    dd_c_target(app8bit)
    target_link_libraries(app8bit PRIVATE lib64::lib64 libdesktop::ui)
    lib64_output(app8bit)
    # Named with the build's width and configuration, app8bit64r and app8bit64d, rather than a plain suffix.
    set_target_properties(app8bit PROPERTIES
        OUTPUT_NAME_DEBUG app8bit${lib64_bits}d
        OUTPUT_NAME_RELEASE app8bit${lib64_bits}r
    )

    include(FetchContent)
    include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dependencies.cmake")
    dd_dependency_arguments("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dd-dependencies.json" open-roms open_roms_acquisition)
    dd_dependency_arguments("${CMAKE_CURRENT_SOURCE_DIR}/cmake/dd-dependencies.json" pascual-basic pascual_acquisition)
    FetchContent_Declare(lib64_open_roms ${open_roms_acquisition})
    FetchContent_Declare(lib64_pascual_basic ${pascual_acquisition})
    FetchContent_MakeAvailable(lib64_open_roms lib64_pascual_basic)
    set(open_roms "${lib64_open_roms_SOURCE_DIR}")
    set(pascual_basic "${lib64_pascual_basic_SOURCE_DIR}")
    # Built into the app as bytes, so it runs from its executable alone. Lines of 16 keep within MSVC's line length.
    foreach(rom IN ITEMS kernal basic character)
        if(rom STREQUAL "character")
            set(image "${open_roms}/bin/chargen_openroms.rom")
        else()
            set(image "${pascual_basic}/bin/${rom}_c64.bin")
        endif()
        file(READ "${image}" bytes HEX)
        string(REPEAT "[0-9a-f]" 32 line)
        string(REGEX REPLACE "(${line})" "\\1\n" bytes "${bytes}")
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," app8bit_${rom}_bytes "${bytes}")
    endforeach()
    configure_file(cmake/open_roms.c.in "${PROJECT_BINARY_DIR}/generated/open_roms.c" @ONLY)
    target_sources(app8bit PRIVATE "${PROJECT_BINARY_DIR}/generated/open_roms.c")
    target_include_directories(app8bit PRIVATE app)
    install(TARGETS app8bit RUNTIME DESTINATION bin BUNDLE DESTINATION .)
    install(FILES LICENSE docs/app.md docs/open-roms.md DESTINATION share/lib64)
    install(DIRECTORY "${open_roms}/" DESTINATION share/lib64/open-roms-source
        PATTERN "bin" EXCLUDE PATTERN "testsuite" EXCLUDE)
    install(DIRECTORY "${pascual_basic}/" DESTINATION share/lib64/pascual-basic-source
        PATTERN "bin" EXCLUDE PATTERN "tests" EXCLUDE)
    if(EXISTS "${LIBDESKTOP_CMAKE_DIR}/../LICENSE")
        install(FILES "${LIBDESKTOP_CMAKE_DIR}/../LICENSE" DESTINATION share/lib64 RENAME libdesktop.LICENSE)
    endif()
endif()

if(LIB64_TESTS)
    add_subdirectory(examples/embed)

    # The suites reach the chips through src/, which no host can; one program runs them all.
    add_executable(lib64_tests
        tests/asm_tests.c
        tests/c64_test.c
        tests/c64_test.h
        tests/cia_tests.c
        tests/cpu_tests.c
        tests/dd_test.h
        tests/debug_tests.c
        tests/formats_tests.c
        tests/lib64_tests_main.c
        tests/listing_tests.c
        tests/machine_tests.c
        tests/media_tests.c
        tests/sid_audio_tests.c
        tests/sid_render_tests.c
        tests/sid_tests.c
        tests/vic_tests.c
    )
    dd_c_target(lib64_tests)
    target_link_libraries(lib64_tests PRIVATE lib64::lib64 lib64::roms lib64::sid)
    target_include_directories(lib64_tests PRIVATE "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests")
    lib64_output(lib64_tests)
    set_target_properties(lib64_tests PROPERTIES DEBUG_POSTFIX d)
    if(lib64_bits EQUAL 32)
        set_target_properties(lib64_tests PROPERTIES OUTPUT_NAME lib64_tests32)
    endif()

    set(lib64_suites cpu vic cia sid_audio sid asm listing machine media formats debug sid_render)
    foreach(suite IN LISTS lib64_suites)
        add_test(NAME lib64-${suite}
            COMMAND lib64_tests --data "${PROJECT_SOURCE_DIR}/tests/data" "${suite}.*")
        set_tests_properties(lib64-${suite} PROPERTIES LABELS "lib64;headless" TIMEOUT 300)
    endforeach()

    # The vendored dd.h and dd_test.h are dd's own (cmake/dd-h.cmake).
    add_test(NAME dd-h COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} -P ${PROJECT_SOURCE_DIR}/cmake/dd-h.cmake)
    set_tests_properties(dd-h PROPERTIES LABELS "lib64;headless")

    # The app's icon (tools/generate_icon.py): its rainbow and its lettering, drawn in memory.
    find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME lib64-icon COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/test_generate_icon.py")
        set_tests_properties(lib64-icon PROPERTIES LABELS "lib64;headless" TIMEOUT 60)
    endif()

    # dd's docs/build.md, "The checks": no source of the library calls the C runtime's allocator - its callers
    # provide one - and no file is allowed to.
    add_test(NAME alloc-sites COMMAND ${CMAKE_COMMAND} -DROOT=${PROJECT_SOURCE_DIR} "-DDIRS=src;include;host;app"
        "-DALLOWED=" -P ${PROJECT_SOURCE_DIR}/cmake/alloc-sites.cmake)
    # A scan that finds no files still exits 0, so the output must report that it checked at least one.
    set_tests_properties(alloc-sites PROPERTIES LABELS "lib64;headless" TIMEOUT 30
        PASS_REGULAR_EXPRESSION "alloc-sites: [1-9][0-9]* C files checked, none allocates outside the base")

    # Each public header compiled alone, as C and as C++ (dd's docs/c.md), in a translation unit of its own, so that
    # none leans on what another included before it.
    set(lib64_header_checks)
    set(lib64_included lib64/version.h)
    foreach(header IN LISTS lib64_public_headers)
        string(REGEX REPLACE "^include/" "" included "${header}")
        list(APPEND lib64_included "${included}")
    endforeach()
    if(TARGET lib64_host)
        list(APPEND lib64_included lib64/host/session.h)
    endif()
    foreach(included IN LISTS lib64_included)
        string(MAKE_C_IDENTIFIER "${included}" header_check)
        foreach(ext IN ITEMS c cpp)
            set(check "${CMAKE_CURRENT_BINARY_DIR}/header_checks/${header_check}.${ext}")
            file(CONFIGURE OUTPUT "${check}" CONTENT "#include \"${included}\"\n")
            list(APPEND lib64_header_checks "${check}")
        endforeach()
    endforeach()
    add_library(lib64_header_checks OBJECT ${lib64_header_checks})
    target_link_libraries(lib64_header_checks PRIVATE lib64::lib64 lib64::roms lib64::sid)
    if(TARGET lib64_host)
        target_link_libraries(lib64_header_checks PRIVATE lib64::host)
    endif()
    dd_c_target(lib64_header_checks)
    set_target_properties(lib64_header_checks PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    # The build compiles them; the test compiles any that changed since.
    add_test(NAME lib64-headers COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}" --config $<CONFIG>
        --target lib64_header_checks)
    set_tests_properties(lib64-headers PROPERTIES LABELS "lib64;headless")

    # The host's suite, in C on tests/dd_test.h: a session on its thread, in its caller's block, the host's keys and the
    # file limit. The machine itself is lib64's suites'.
    if(TARGET lib64_host)
        add_executable(lib64_host_tests
            tests/dd_test.h
            tests/host_tests.c
            tests/host_tests.h
            tests/host_tests_main.c
        )
        dd_c_target(lib64_host_tests)
        target_link_libraries(lib64_host_tests PRIVATE lib64::host lib64::roms)
        target_include_directories(lib64_host_tests PRIVATE "${PROJECT_SOURCE_DIR}/tests")
        lib64_output(lib64_host_tests)
        set_target_properties(lib64_host_tests PROPERTIES DEBUG_POSTFIX d)
        if(lib64_bits EQUAL 32)
            set_target_properties(lib64_host_tests PROPERTIES OUTPUT_NAME lib64_host_tests32)
        endif()
        add_test(NAME lib64-host COMMAND lib64_host_tests --data "${PROJECT_SOURCE_DIR}/tests/data")
        set_tests_properties(lib64-host PROPERTIES TIMEOUT 120 LABELS "lib64;headless")
    endif()

    # The app's: its manifest, its self-test (-test, in its own offscreen window) and its agent session, out of sight -
    # libdesktop's smoke test every application has, and tests/test_mcp_session.py, which drives its tools.
    if(TARGET app8bit)
        if(WIN32)
            add_test(NAME lib64_app_manifest COMMAND "${CMAKE_COMMAND}"
                "-DEXE=$<TARGET_FILE:app8bit>" -P "${PROJECT_SOURCE_DIR}/tests/manifest.cmake")
            set_tests_properties(lib64_app_manifest PROPERTIES TIMEOUT 30 LABELS "lib64;headless")
        endif()

        add_test(NAME lib64_app_headless COMMAND "$<TARGET_FILE:app8bit>" -test)
        set_tests_properties(lib64_app_headless PROPERTIES TIMEOUT 120 LABELS "lib64;headless")
        if(APPLE)
            set_tests_properties(lib64_app_headless PROPERTIES
                ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIO_DRIVER=dummy")
        elseif(NOT WIN32)
            # SDL's offscreen video driver opens the app's window with no display.
            set_tests_properties(lib64_app_headless PROPERTIES
                ENVIRONMENT "SDL_VIDEODRIVER=offscreen;SDL_AUDIO_DRIVER=dummy")
        endif()
        libdesktop_add_agent_test(app8bit LABELS "lib64;headless")
        find_package(Python3 3.9 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME app8bit-mcp
                COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/test_mcp_session.py"
                        "${LIBDESKTOP_CMAKE_DIR}/../tools" "$<TARGET_FILE:app8bit>")
            set_tests_properties(app8bit-mcp PROPERTIES LABELS "lib64;headless" TIMEOUT 120)
            if(APPLE)
                set_tests_properties(app8bit-mcp PROPERTIES ENVIRONMENT "SDL_VIDEODRIVER=dummy;SDL_AUDIO_DRIVER=dummy")
            elseif(NOT WIN32)
                set_tests_properties(app8bit-mcp PROPERTIES
                    ENVIRONMENT "SDL_VIDEODRIVER=offscreen;SDL_AUDIO_DRIVER=dummy")
            endif()
        endif()
        foreach(test_name IN ITEMS lib64_app_headless app8bit-agent app8bit-mcp)
            if(TEST ${test_name})
                set_property(TEST ${test_name} APPEND PROPERTY ENVIRONMENT "LIB64_ROM_DIR=")
            endif()
        endforeach()
    endif()
endif()
