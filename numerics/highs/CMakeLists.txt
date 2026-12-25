cmake_minimum_required(VERSION 3.28)

project(eta_highs LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# The Eta SDK: eta_core, its headers, and the eta, etai and stdlib of the
# Eta release this package builds against. The eta-packages top level finds
# it once; a package configured on its own finds it here. Point
# CMAKE_PREFIX_PATH at the Eta install, e.g. -DCMAKE_PREFIX_PATH=C:/eta.
if(NOT TARGET Eta::core)
    include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/EtaVersion.cmake")
    find_package(Eta ${ETA_REQUIRED_VERSION} REQUIRED)
endif()

if(POLICY CMP0167)
    cmake_policy(SET CMP0167 OLD)
endif()

find_package(Boost 1.88 REQUIRED)

# HiGHS is always built from the pinned upstream sources and linked in
# statically, so every build has the same HiGHS and a release is one file.
include(cmake/FetchHiGHS.cmake)
eta_highs_fetch()

# The host's target triple and libs/ folder, as eta.toml's
# [[native.targets]] name them.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^([Aa][Rr][Mm]64|aarch64)$")
    set(_eta_highs_cpu "aarch64")
    set(_eta_highs_arch_dir "arm64")
else()
    set(_eta_highs_cpu "x86_64")
    set(_eta_highs_arch_dir "amd64")
endif()
if(WIN32)
    set(ETA_HIGHS_HOST_TRIPLE "${_eta_highs_cpu}-pc-windows-msvc")
elseif(APPLE)
    set(ETA_HIGHS_HOST_TRIPLE "${_eta_highs_cpu}-apple-darwin")
else()
    set(ETA_HIGHS_HOST_TRIPLE "${_eta_highs_cpu}-unknown-linux-gnu")
endif()

# The sidecar and the unit tests build the same sources the same way.
set(ETA_HIGHS_SOURCES
    src/eta/highs/highs_extension.cpp
    src/eta/highs/highs_model.cpp
    src/eta/highs/highs_primitives.cpp
    src/eta/highs/highs_values.cpp
)
function(eta_highs_configure_target target)
    set_target_properties(${target} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
    target_compile_definitions(${target} PRIVATE
        ETA_NATIVE_EXPORT_SYMBOLS=1
        ETA_HIGHS_PACKAGE_VERSION="${ETA_HIGHS_PACKAGE_VERSION}"
    )
    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX=1 WIN32_LEAN_AND_MEAN=1)
    endif()
    target_include_directories(${target} PRIVATE
        ${Boost_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(${target} PRIVATE highs Eta::core)
endfunction()

# The version the sidecar reports is the one in eta.toml.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS eta.toml)
file(READ eta.toml _eta_highs_manifest)
if(NOT _eta_highs_manifest MATCHES "\nversion = \"([0-9]+\\.[0-9]+\\.[0-9]+)\"")
    message(FATAL_ERROR "No [package] version in ${CMAKE_CURRENT_SOURCE_DIR}/eta.toml")
endif()
set(ETA_HIGHS_PACKAGE_VERSION "${CMAKE_MATCH_1}")

add_library(eta_highs MODULE ${ETA_HIGHS_SOURCES})
eta_highs_configure_target(eta_highs)

# Route the sidecar MODULE directly into the source-tree libs/ location that
# eta.toml declares, so the package works from the source tree.
set(_eta_highs_libs_dir "${CMAKE_CURRENT_SOURCE_DIR}/libs/${_eta_highs_arch_dir}")
set_target_properties(eta_highs PROPERTIES
    OUTPUT_NAME eta_highs
    LIBRARY_OUTPUT_DIRECTORY          "${_eta_highs_libs_dir}"
    RUNTIME_OUTPUT_DIRECTORY          "${_eta_highs_libs_dir}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE  "${_eta_highs_libs_dir}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE  "${_eta_highs_libs_dir}"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG    "${_eta_highs_libs_dir}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG    "${_eta_highs_libs_dir}"
)

# No library search path: the default one names folders of the build machine
# (the Eta SDK's lib/), which a release must not carry. The host already has
# Eta's own libraries loaded.
set_target_properties(eta_highs PROPERTIES SKIP_BUILD_RPATH ON)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Keep HiGHS's symbols private, so they cannot clash with another copy of
    # it in the process.
    target_link_options(eta_highs PRIVATE
        "LINKER:--exclude-libs,$<TARGET_FILE_NAME:highs>:$<TARGET_FILE_NAME:highs_extras>")
endif()

# Record the new library's SHA-256 in eta.toml after every link. Eta checks
# this hash before it loads the sidecar, so a stale hash makes the first
# HiGHS call fail.
add_custom_command(TARGET eta_highs POST_BUILD
    COMMAND ${CMAKE_COMMAND}
        -DPACKAGE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -DSIDECAR_BINARY=$<TARGET_FILE:eta_highs>
        -DHOST_TARGET_TRIPLE=${ETA_HIGHS_HOST_TRIPLE}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageHiGHSSidecar.cmake
    VERBATIM
)

# Tests: always built and registered. The Eta smoke test loads the sidecar
# through the host and calls its primitives, as a program does.
enable_testing()

add_executable(eta_highs_unit_tests
    tests/unit/highs_tests.cpp
    ${ETA_HIGHS_SOURCES}
)
eta_highs_configure_target(eta_highs_unit_tests)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # eta_core uses nng, a shared library in the Eta install. eta has it loaded
    # when it loads the sidecar; this program has to link it.
    target_link_libraries(eta_highs_unit_tests PRIVATE "${ETA_STDLIB_DIR}/../lib/libnng.so.2")
endif()
add_test(NAME eta_highs_unit_tests
    COMMAND eta_highs_unit_tests ${CMAKE_CURRENT_SOURCE_DIR})

# eta, etai and the stdlib come from the Eta SDK (EtaConfig.cmake).
add_test(
    NAME eta_highs_eta_smoke
    COMMAND ${CMAKE_COMMAND}
        -DPACKAGE_SOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -DFIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/eta_fixture
        -DSIDECAR_BINARY=$<TARGET_FILE:eta_highs>
        -DSIDECAR_ARCH_DIR=${_eta_highs_arch_dir}
        -DETA_ETA_EXECUTABLE=${ETA_EXECUTABLE}
        -DETA_ETAI_EXECUTABLE=${ETAI_EXECUTABLE}
        -DETA_STDLIB_DIR=${ETA_STDLIB_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/eta/run_highs_eta_smoke.cmake
)
