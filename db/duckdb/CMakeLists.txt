cmake_minimum_required(VERSION 3.28)

project(eta_duckdb LANGUAGES CXX)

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

set(ETA_DUCKDB_CORE_TARGET Eta::core)

# DuckDB is always built from the pinned upstream sources, so every build
# has the same DuckDB.
include(cmake/FetchDuckDB.cmake)
eta_duckdb_fetch()

set(ETA_DUCKDB_LIBRARY_TARGET "")
set(ETA_DUCKDB_INCLUDE_DIR "")
set(ETA_DUCKDB_NEEDS_STATIC_DEFINE OFF)
set(ETA_DUCKDB_NEEDS_RUNTIME_DLL_COPY OFF)
set(ETA_DUCKDB_STATIC_LOADER_TARGET "")

# Static on every platform: a release ships the sidecar as one file, so it
# cannot load a separate duckdb.dll.
if(TARGET duckdb_static)
    set(ETA_DUCKDB_LIBRARY_TARGET duckdb_static)
    set(ETA_DUCKDB_NEEDS_STATIC_DEFINE ON)
elseif(TARGET duckdb)
    set(ETA_DUCKDB_LIBRARY_TARGET duckdb)
    if(WIN32)
        set(ETA_DUCKDB_NEEDS_RUNTIME_DLL_COPY ON)
    endif()
endif()

if(DEFINED ETA_DUCKDB_SOURCE_DIR AND NOT "${ETA_DUCKDB_SOURCE_DIR}" STREQUAL "")
    set(ETA_DUCKDB_INCLUDE_DIR "${ETA_DUCKDB_SOURCE_DIR}/src/include")
endif()

if("${ETA_DUCKDB_LIBRARY_TARGET}" STREQUAL "" OR "${ETA_DUCKDB_INCLUDE_DIR}" STREQUAL "")
    message(FATAL_ERROR "Fetching DuckDB did not define a duckdb library target and its headers.")
endif()

if(ETA_DUCKDB_NEEDS_STATIC_DEFINE)
    # duckdb_static has no built-in extensions. Link the generated loader and
    # every built-in extension library, as DuckDB's own static programs do
    # (link_extension_libraries), so the sidecar has what duckdb.dll had:
    # core_functions (scalar repeat(), string and date functions, ...) and
    # parquet.
    if(NOT TARGET duckdb_generated_extension_loader)
        message(FATAL_ERROR "DuckDB did not define duckdb_generated_extension_loader.")
    endif()
    get_directory_property(_eta_duckdb_extension_names
        DIRECTORY "${ETA_DUCKDB_SOURCE_DIR}" DEFINITION DUCKDB_EXTENSION_NAMES)
    set(ETA_DUCKDB_STATIC_LOADER_TARGET duckdb_generated_extension_loader)
    foreach(_eta_duckdb_extension IN LISTS _eta_duckdb_extension_names)
        if(TARGET "${_eta_duckdb_extension}_extension")
            list(APPEND ETA_DUCKDB_STATIC_LOADER_TARGET "${_eta_duckdb_extension}_extension")
        endif()
    endforeach()
    if(NOT "core_functions_extension" IN_LIST ETA_DUCKDB_STATIC_LOADER_TARGET)
        message(FATAL_ERROR
            "DuckDB built no core_functions extension (extensions: ${_eta_duckdb_extension_names}).")
    endif()
    message(STATUS "eta_duckdb: static DuckDB with ${ETA_DUCKDB_STATIC_LOADER_TARGET}")
    # The extensions and duckdb_static refer to each other: GNU ld and lld
    # need them in one group, rescanned. MSVC's linker resolves in any order.
    if(NOT MSVC)
        list(JOIN ETA_DUCKDB_STATIC_LOADER_TARGET "," _eta_duckdb_group)
        set(ETA_DUCKDB_LIBRARY_TARGET
            "$<LINK_GROUP:RESCAN,${ETA_DUCKDB_LIBRARY_TARGET},${_eta_duckdb_group}>")
        set(ETA_DUCKDB_STATIC_LOADER_TARGET "")
    endif()
endif()

add_library(eta_duckdb MODULE
    src/eta/duckdb/duckdb_extension.cpp
    src/eta/duckdb/duckdb_primitives.cpp
)

# Route the sidecar MODULE directly into the source-tree libs/ location that
# eta.toml declares, so cmake --install and cp -a pick it up without a
# separate staging copy step.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(_ETA_DUCKDB_ARCH_DIR "arm64")
else()
    set(_ETA_DUCKDB_ARCH_DIR "amd64")
endif()
set_target_properties(eta_duckdb PROPERTIES
    OUTPUT_NAME eta_duckdb
    CXX_SCAN_FOR_MODULES OFF
    LIBRARY_OUTPUT_DIRECTORY          "${CMAKE_CURRENT_SOURCE_DIR}/libs/${_ETA_DUCKDB_ARCH_DIR}"
    RUNTIME_OUTPUT_DIRECTORY          "${CMAKE_CURRENT_SOURCE_DIR}/libs/${_ETA_DUCKDB_ARCH_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE  "${CMAKE_CURRENT_SOURCE_DIR}/libs/${_ETA_DUCKDB_ARCH_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE  "${CMAKE_CURRENT_SOURCE_DIR}/libs/${_ETA_DUCKDB_ARCH_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG    "${CMAKE_CURRENT_SOURCE_DIR}/libs/${_ETA_DUCKDB_ARCH_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG    "${CMAKE_CURRENT_SOURCE_DIR}/libs/${_ETA_DUCKDB_ARCH_DIR}"
)
target_compile_definitions(eta_duckdb PRIVATE
    ETA_NATIVE_EXPORT_SYMBOLS=1
)
if(ETA_DUCKDB_NEEDS_STATIC_DEFINE)
    target_compile_definitions(eta_duckdb PRIVATE
        DUCKDB_STATIC_BUILD=1
    )
endif()
target_include_directories(eta_duckdb PRIVATE
    ${ETA_DUCKDB_INCLUDE_DIR}
    ${Boost_INCLUDE_DIRS}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(eta_duckdb PRIVATE
    ${ETA_DUCKDB_LIBRARY_TARGET}
    ${ETA_DUCKDB_STATIC_LOADER_TARGET}
    ${ETA_DUCKDB_CORE_TARGET}
)
# The host's target triple, as eta.toml's [[native.targets]] name it.
if(WIN32)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^[Aa][Rr][Mm]64|aarch64")
        set(ETA_DUCKDB_HOST_TRIPLE "aarch64-pc-windows-msvc")
    else()
        set(ETA_DUCKDB_HOST_TRIPLE "x86_64-pc-windows-msvc")
    endif()
elseif(APPLE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        set(ETA_DUCKDB_HOST_TRIPLE "aarch64-apple-darwin")
    else()
        set(ETA_DUCKDB_HOST_TRIPLE "x86_64-apple-darwin")
    endif()
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(ETA_DUCKDB_HOST_TRIPLE "aarch64-unknown-linux-gnu")
else()
    set(ETA_DUCKDB_HOST_TRIPLE "x86_64-unknown-linux-gnu")
endif()

# Record the new library's SHA-256 in eta.toml after every link. The library
# is built straight into libs/<arch>/, and Eta checks this hash before it
# loads the sidecar, so a stale hash makes the first DuckDB call fail.
add_custom_command(TARGET eta_duckdb POST_BUILD
    COMMAND ${CMAKE_COMMAND}
        -DPACKAGE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -DSIDECAR_BINARY=$<TARGET_FILE:eta_duckdb>
        -DHOST_TARGET_TRIPLE=${ETA_DUCKDB_HOST_TRIPLE}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageDuckDBSidecar.cmake
    VERBATIM
)

if(ETA_DUCKDB_NEEDS_RUNTIME_DLL_COPY)
    add_custom_command(TARGET eta_duckdb POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:${ETA_DUCKDB_LIBRARY_TARGET}>
            $<TARGET_FILE_DIR:eta_duckdb>
        VERBATIM
    )
endif()

# Tests: always built and registered. The Eta smoke test loads the sidecar
# through the host and calls its primitives, as a program does.
enable_testing()

add_executable(eta_duckdb_unit_tests
    tests/unit/duckdb_metadata_tests.cpp
    src/eta/duckdb/duckdb_extension.cpp
    src/eta/duckdb/duckdb_primitives.cpp
)
set_target_properties(eta_duckdb_unit_tests PROPERTIES
    CXX_SCAN_FOR_MODULES OFF
)
target_compile_definitions(eta_duckdb_unit_tests PRIVATE
    ETA_NATIVE_EXPORT_SYMBOLS=1
)
if(ETA_DUCKDB_NEEDS_STATIC_DEFINE)
    target_compile_definitions(eta_duckdb_unit_tests PRIVATE
        DUCKDB_STATIC_BUILD=1
    )
endif()
target_include_directories(eta_duckdb_unit_tests PRIVATE
    ${ETA_DUCKDB_INCLUDE_DIR}
    ${Boost_INCLUDE_DIRS}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(eta_duckdb_unit_tests PRIVATE
    ${ETA_DUCKDB_LIBRARY_TARGET}
    ${ETA_DUCKDB_STATIC_LOADER_TARGET}
    ${ETA_DUCKDB_CORE_TARGET}
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # eta_core uses nng, a shared library in the Eta install. eta has it loaded
    # when it loads the sidecar; this program has to link it.
    target_link_libraries(eta_duckdb_unit_tests PRIVATE "${ETA_STDLIB_DIR}/../lib/libnng.so.1")
endif()
if(ETA_DUCKDB_NEEDS_RUNTIME_DLL_COPY)
    add_custom_command(TARGET eta_duckdb_unit_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:${ETA_DUCKDB_LIBRARY_TARGET}>
            $<TARGET_FILE_DIR:eta_duckdb_unit_tests>
        VERBATIM
    )
endif()
add_test(NAME eta_duckdb_unit_tests COMMAND eta_duckdb_unit_tests)

# eta, etai and the stdlib come from the Eta SDK (EtaConfig.cmake).
set(_eta_duckdb_eta "${ETA_EXECUTABLE}")
set(_eta_duckdb_etai "${ETAI_EXECUTABLE}")
add_test(
    NAME eta_duckdb_eta_smoke
    COMMAND ${CMAKE_COMMAND}
        -DPACKAGE_SOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -DFIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/eta_fixture
        -DSIDECAR_BINARY=$<TARGET_FILE:eta_duckdb>
        -DETA_ETA_EXECUTABLE=${_eta_duckdb_eta}
        -DETA_ETAI_EXECUTABLE=${_eta_duckdb_etai}
        -DETA_STDLIB_DIR=${ETA_STDLIB_DIR}
        -DHOST_TARGET_TRIPLE=${ETA_DUCKDB_HOST_TRIPLE}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/eta/run_duckdb_eta_smoke.cmake
)
