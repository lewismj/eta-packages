# release-package.cmake: prepare one package release on this machine.
#
#   cmake -DPACKAGE=duckdb -DVERSION=0.2.0 [-DETA_PREFIX=C:/eta]
#         [-DBUILD_DIR=build-release-<triple>] [-DTOOLCHAIN_FILE=...] [-DSKIP_TESTS=ON]
#         -P scripts/release-package.cmake
#
# (scripts/release-package.ps1 and .sh wrap this.) It:
#   1. sets [package] version, and the version in every target url, in the
#      package's eta.toml;
#   2. builds the package in Release against the Eta SDK (configuring
#      BUILD_DIR first if needed, with ETA_PREFIX as CMAKE_PREFIX_PATH). The
#      build records the host sidecar's sha256 in eta.toml;
#   3. runs the package's tests;
#   4. copies the host sidecar to dist/<name>-<triple><ext>, the release asset
#      its url names. For mongodb and highs it also copies the licence notices
#      of the library that the sidecar contains.
#
# Run it on each platform the release covers (Windows, then Linux/WSL), so
# eta.toml holds every platform's sha256. Then, by hand: commit eta.toml, tag
# <package>-v<version>, and upload dist/ to that tag's release.

cmake_minimum_required(VERSION 3.28)

foreach(_var PACKAGE VERSION)
    if(NOT DEFINED ${_var} OR "${${_var}}" STREQUAL "")
        message(FATAL_ERROR "Usage: cmake -DPACKAGE=<duckdb|lightgbm|http|mongodb|highs> -DVERSION=<x.y.z> -P ${CMAKE_SCRIPT_MODE_FILE}")
    endif()
endforeach()
if(NOT VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "VERSION must be x.y.z, got '${VERSION}'")
endif()

get_filename_component(repo_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

if(PACKAGE STREQUAL "duckdb")
    set(package_dir "db/duckdb")
elseif(PACKAGE STREQUAL "lightgbm")
    set(package_dir "ml/lightgbm")
elseif(PACKAGE STREQUAL "http")
    set(package_dir "net/http")
elseif(PACKAGE STREQUAL "mongodb")
    set(package_dir "db/mongodb")
elseif(PACKAGE STREQUAL "highs")
    set(package_dir "numerics/highs")
else()
    message(FATAL_ERROR "Unknown package '${PACKAGE}': expected duckdb, lightgbm, http, mongodb or highs")
endif()
set(target "eta_${PACKAGE}")
set(tag "${PACKAGE}-v${VERSION}")
set(manifest_path "${repo_root}/${package_dir}/eta.toml")

# The host's target triple, as eta.toml's [[native.targets]] name it.
if(CMAKE_HOST_WIN32)
    set(host_triple "x86_64-pc-windows-msvc")
elseif(CMAKE_HOST_APPLE)
    if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        set(host_triple "aarch64-apple-darwin")
    else()
        set(host_triple "x86_64-apple-darwin")
    endif()
elseif(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(host_triple "aarch64-unknown-linux-gnu")
else()
    set(host_triple "x86_64-unknown-linux-gnu")
endif()

# One build folder per platform, so Windows and WSL can share a checkout.
if(NOT DEFINED BUILD_DIR OR "${BUILD_DIR}" STREQUAL "")
    set(BUILD_DIR "${repo_root}/build-release-${host_triple}")
endif()
get_filename_component(BUILD_DIR "${BUILD_DIR}" ABSOLUTE BASE_DIR "${repo_root}")

# Make runs one job at a time unless told otherwise. nproc counts only the
# CPUs this process may use, so it honours taskset. (NMake has no jobs.)
set(build_parallel "")
if(NOT CMAKE_HOST_WIN32)
    execute_process(COMMAND nproc OUTPUT_VARIABLE jobs
                    OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE rc)
    if(rc EQUAL 0 AND jobs MATCHES "^[0-9]+$")
        set(build_parallel --parallel ${jobs})
    endif()
endif()

# -- 1. Version, in [package] and in every url -------------------------------
file(READ "${manifest_path}" manifest)
string(REPLACE "\r\n" "\n" manifest "${manifest}")
string(FIND "${manifest}" "\nversion = \"" version_at)
if(version_at EQUAL -1)
    message(FATAL_ERROR "No [package] version in ${manifest_path}")
endif()
math(EXPR value_at "${version_at} + 12")
string(SUBSTRING "${manifest}" 0 ${value_at} before)
string(SUBSTRING "${manifest}" ${value_at} -1 after)
string(FIND "${after}" "\"" quote_at)
string(SUBSTRING "${after}" ${quote_at} -1 after)
set(manifest "${before}${VERSION}${after}")
string(REGEX REPLACE "/releases/download/${PACKAGE}-v[0-9.]+/" "/releases/download/${tag}/"
       manifest "${manifest}")
file(WRITE "${manifest_path}" "${manifest}")
message(STATUS "${package_dir}/eta.toml: version ${VERSION}, urls point at ${tag}")

# -- 2. Build ----------------------------------------------------------------
if(NOT EXISTS "${BUILD_DIR}/CMakeCache.txt")
    set(configure_args -S "${repo_root}" -B "${BUILD_DIR}" -DCMAKE_BUILD_TYPE=Release)
    if(DEFINED ETA_PREFIX AND NOT "${ETA_PREFIX}" STREQUAL "")
        list(APPEND configure_args "-DCMAKE_PREFIX_PATH=${ETA_PREFIX}")
    endif()
    if(DEFINED TOOLCHAIN_FILE AND NOT "${TOOLCHAIN_FILE}" STREQUAL "")
        list(APPEND configure_args "-DCMAKE_TOOLCHAIN_FILE=${TOOLCHAIN_FILE}")
    endif()
    execute_process(COMMAND "${CMAKE_COMMAND}" ${configure_args} RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "Configure failed")
    endif()
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${BUILD_DIR}" --config Release ${build_parallel} --target ${target}
                RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "Build of ${target} failed")
endif()

# -- 3. Tests ----------------------------------------------------------------
if(NOT SKIP_TESTS)
    # The tests build their own executables (unit tests) first.
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${BUILD_DIR}" --config Release ${build_parallel}
                    RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "Build failed")
    endif()
    execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${BUILD_DIR}" -C Release
                            -R "^${target}_" --output-on-failure
                    RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "Tests of ${target} failed: not releasing")
    endif()
endif()

# -- 4. The release asset ----------------------------------------------------
# The host target's artifact and url, read back from eta.toml (the build
# has just rewritten its sha256).
# Split into lines by hand, as the staging scripts do: in a CMake list an
# unbalanced "[" (a multi-line `primitives = [`) joins the lines after it.
file(READ "${manifest_path}" text)
string(REPLACE "\r" "" text "${text}")
string(REPLACE "[" "<lb>" text "${text}")
string(REPLACE "]" "<rb>" text "${text}")
string(REPLACE ";" "<sc>" text "${text}")
string(REPLACE "\n" ";" lines "${text}")
set(in_target FALSE)
set(triple "")
set(artifact "")
set(url "")
foreach(line IN LISTS lines)
    string(REPLACE "<lb>" "[" line "${line}")
    string(REPLACE "<rb>" "]" line "${line}")
    string(REPLACE "<sc>" ";" line "${line}")
    if(line STREQUAL "[[native.targets]]")
        set(in_target TRUE)
        set(triple "")
    elseif(in_target AND line MATCHES "^triple = \"([^\"]+)\"")
        set(triple "${CMAKE_MATCH_1}")
    elseif(in_target AND triple STREQUAL host_triple AND line MATCHES "^artifact = \"([^\"]+)\"")
        set(artifact "${CMAKE_MATCH_1}")
    elseif(in_target AND triple STREQUAL host_triple AND line MATCHES "^url = \"([^\"]+)\"")
        set(url "${CMAKE_MATCH_1}")
    endif()
endforeach()
if(artifact STREQUAL "" OR url STREQUAL "")
    message(FATAL_ERROR "${package_dir}/eta.toml has no artifact and url for ${host_triple}")
endif()
string(REGEX REPLACE ".*/" "" asset_name "${url}")
file(MAKE_DIRECTORY "${repo_root}/dist")
file(COPY_FILE "${repo_root}/${package_dir}/${artifact}" "${repo_root}/dist/${asset_name}")

if(PACKAGE STREQUAL "mongodb")
    foreach(notice COPYING THIRD_PARTY_NOTICES)
        file(COPY_FILE "${BUILD_DIR}/_deps/mongo_c_driver-src/${notice}"
                       "${repo_root}/dist/mongo-c-driver-${notice}.txt")
    endforeach()
elseif(PACKAGE STREQUAL "highs")
    file(COPY_FILE "${BUILD_DIR}/_deps/highs_upstream-src/LICENSE.txt"
                   "${repo_root}/dist/highs-LICENSE.txt")
    file(COPY_FILE "${BUILD_DIR}/_deps/highs_upstream-src/THIRD_PARTY_NOTICES.md"
                   "${repo_root}/dist/highs-THIRD_PARTY_NOTICES.md")
endif()

message("")
message("Release asset: dist/${asset_name}")
message("Next (by hand), once every platform is built:")
message("  commit ${package_dir}/eta.toml")
message("  git tag -a ${tag} -m \"${tag}\" && git push origin ${tag}")
message("  gh release create ${tag} --repo lewismj/eta-packages dist/<the ${PACKAGE} assets>")
