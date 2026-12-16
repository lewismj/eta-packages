cmake_minimum_required(VERSION 3.28)

project(eta_mongodb LANGUAGES C CXX)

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

# The MongoDB C driver is always built from the pinned upstream sources, so
# every build has the same driver.
include(cmake/FetchMongoC.cmake)
eta_mongodb_fetch_mongoc()

# The host's target triple and libs/ folder, as eta.toml's
# [[native.targets]] name them.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^([Aa][Rr][Mm]64|aarch64)$")
    set(_eta_mongodb_cpu "aarch64")
    set(_eta_mongodb_arch_dir "arm64")
else()
    set(_eta_mongodb_cpu "x86_64")
    set(_eta_mongodb_arch_dir "amd64")
endif()
if(WIN32)
    set(ETA_MONGODB_HOST_TRIPLE "${_eta_mongodb_cpu}-pc-windows-msvc")
elseif(APPLE)
    set(ETA_MONGODB_HOST_TRIPLE "${_eta_mongodb_cpu}-apple-darwin")
else()
    set(ETA_MONGODB_HOST_TRIPLE "${_eta_mongodb_cpu}-unknown-linux-gnu")
endif()

# The sidecar and the unit tests build the same sources the same way.
set(ETA_MONGODB_SOURCES
    src/eta/mongodb/mongodb_bson.cpp
    src/eta/mongodb/mongodb_bulk.cpp
    src/eta/mongodb/mongodb_call.cpp
    src/eta/mongodb/mongodb_columns.cpp
    src/eta/mongodb/mongodb_error.cpp
    src/eta/mongodb/mongodb_extension.cpp
    src/eta/mongodb/mongodb_options.cpp
    src/eta/mongodb/mongodb_primitives.cpp
    src/eta/mongodb/mongodb_registry.cpp
    src/eta/mongodb/mongodb_transactions.cpp
)
function(eta_mongodb_configure_target target)
    set_target_properties(${target} PROPERTIES CXX_SCAN_FOR_MODULES OFF)
    target_compile_definitions(${target} PRIVATE
        ETA_NATIVE_EXPORT_SYMBOLS=1
        ETA_MONGODB_PACKAGE_VERSION="${ETA_MONGODB_PACKAGE_VERSION}"
        ETA_MONGODB_DRIVER_VERSION="${ETA_MONGOC_VERSION}"
    )
    if(WIN32)
        target_compile_definitions(${target} PRIVATE NOMINMAX=1 WIN32_LEAN_AND_MEAN=1
            _CRT_SECURE_NO_WARNINGS=1)
    else()
        # bson_t is a typedef with an alignment attribute, which templates such
        # as std::unique_ptr drop. libbson allocates it aligned all the same.
        target_compile_options(${target} PRIVATE
            $<$<COMPILE_LANG_AND_ID:CXX,Clang,AppleClang>:-Wno-align-mismatch>
            $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-Wno-ignored-attributes>)
    endif()
    target_include_directories(${target} PRIVATE
        ${Boost_INCLUDE_DIRS}
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(${target} PRIVATE mongoc::static Eta::core)
endfunction()

# The version the sidecar reports is the one in eta.toml.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS eta.toml)
file(READ eta.toml _eta_mongodb_manifest)
if(NOT _eta_mongodb_manifest MATCHES "\nversion = \"([0-9]+\\.[0-9]+\\.[0-9]+)\"")
    message(FATAL_ERROR "No [package] version in ${CMAKE_CURRENT_SOURCE_DIR}/eta.toml")
endif()
set(ETA_MONGODB_PACKAGE_VERSION "${CMAKE_MATCH_1}")

add_library(eta_mongodb MODULE ${ETA_MONGODB_SOURCES})
eta_mongodb_configure_target(eta_mongodb)

# Route the sidecar MODULE directly into the source-tree libs/ location that
# eta.toml declares, so the package works from the source tree.
set(_eta_mongodb_libs_dir "${CMAKE_CURRENT_SOURCE_DIR}/libs/${_eta_mongodb_arch_dir}")
set_target_properties(eta_mongodb PROPERTIES
    OUTPUT_NAME eta_mongodb
    LIBRARY_OUTPUT_DIRECTORY          "${_eta_mongodb_libs_dir}"
    RUNTIME_OUTPUT_DIRECTORY          "${_eta_mongodb_libs_dir}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE  "${_eta_mongodb_libs_dir}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE  "${_eta_mongodb_libs_dir}"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG    "${_eta_mongodb_libs_dir}"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG    "${_eta_mongodb_libs_dir}"
)

# No library search path: the default one names folders of the build machine
# (the Eta SDK's lib/), which a release must not carry. The host already has
# Eta's own libraries loaded; OpenSSL is the system's.
set_target_properties(eta_mongodb PROPERTIES SKIP_BUILD_RPATH ON)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Keep the driver's symbols private, so they cannot clash with another
    # copy of it in the process.
    target_link_options(eta_mongodb PRIVATE
        "LINKER:--exclude-libs,$<TARGET_FILE_NAME:mongoc::static>:$<TARGET_FILE_NAME:bson::static>")
endif()

# Record the new library's SHA-256 in eta.toml after every link. Eta checks
# this hash before it loads the sidecar, so a stale hash makes the first
# MongoDB call fail.
add_custom_command(TARGET eta_mongodb POST_BUILD
    COMMAND ${CMAKE_COMMAND}
        -DPACKAGE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -DSIDECAR_BINARY=$<TARGET_FILE:eta_mongodb>
        -DHOST_TARGET_TRIPLE=${ETA_MONGODB_HOST_TRIPLE}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/StageMongoSidecar.cmake
    VERBATIM
)

# Tests: always built and registered. The Eta smoke test loads the sidecar
# through the host and calls its primitives, as a program does.
enable_testing()

add_executable(eta_mongodb_unit_tests
    tests/unit/mongodb_bson_tests.cpp
    tests/unit/mongodb_columns_tests.cpp
    tests/unit/mongodb_extension_tests.cpp
    tests/unit/mongodb_registry_tests.cpp
    tests/unit/mongodb_tests_main.cpp
    ${ETA_MONGODB_SOURCES}
)
eta_mongodb_configure_target(eta_mongodb_unit_tests)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # eta_core uses nng, a shared library in the Eta install. eta has it loaded
    # when it loads the sidecar; this program has to link it.
    target_link_libraries(eta_mongodb_unit_tests PRIVATE "${ETA_STDLIB_DIR}/../lib/libnng.so.1")
endif()
add_test(NAME eta_mongodb_unit_tests
    COMMAND eta_mongodb_unit_tests ${CMAKE_CURRENT_SOURCE_DIR})

# eta, etai and the stdlib come from the Eta SDK (EtaConfig.cmake).
function(eta_mongodb_add_eta_test name)
    add_test(
        NAME ${name}
        COMMAND ${CMAKE_COMMAND}
            -DPACKAGE_SOURCE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
            -DFIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/${name}_fixture
            -DSIDECAR_BINARY=$<TARGET_FILE:eta_mongodb>
            -DSIDECAR_ARCH_DIR=${_eta_mongodb_arch_dir}
            -DETA_ETA_EXECUTABLE=${ETA_EXECUTABLE}
            -DETA_ETAI_EXECUTABLE=${ETAI_EXECUTABLE}
            -DETA_STDLIB_DIR=${ETA_STDLIB_DIR}
            ${ARGN}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/eta/run_mongodb_eta_smoke.cmake
    )
endfunction()
eta_mongodb_add_eta_test(eta_mongodb_eta_smoke)

# Needs a server, named in ETA_MONGODB_TEST_URI when ctest runs. Without one it
# is reported as skipped, not as passed.
eta_mongodb_add_eta_test(eta_mongodb_eta_live -DLIVE=ON)
set_tests_properties(eta_mongodb_eta_live PROPERTIES
    SKIP_REGULAR_EXPRESSION "SKIPPED: ETA_MONGODB_TEST_URI"
    TIMEOUT 300)
