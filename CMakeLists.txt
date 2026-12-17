cmake_minimum_required(VERSION 3.28)

# eta-packages: Eta's native sidecar packages, each in its own folder, built
# against an installed Eta release and its SDK:
#
#   cmake -S . -B build -DCMAKE_PREFIX_PATH=<eta install> -DCMAKE_BUILD_TYPE=Release
#   cmake --build build --config Release
#   ctest --test-dir build -C Release --output-on-failure
#
# The SDK (eta_core, its headers, EtaConfig.cmake) is the eta-sdk archive of
# the same Eta release, unpacked into the Eta install. See README.md.
project(eta_packages LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(cmake/EtaVersion.cmake)
find_package(Eta ${ETA_REQUIRED_VERSION} REQUIRED)
message(STATUS "Eta SDK ${Eta_VERSION} (${ETA_HOST_TRIPLE}): ${ETA_EXECUTABLE}")

enable_testing()

option(ETA_PACKAGES_DUCKDB "Build eta-duckdb" ON)
option(ETA_PACKAGES_LIGHTGBM "Build eta-lightgbm" ON)
option(ETA_PACKAGES_HTTP "Build eta-http" ON)
option(ETA_PACKAGES_MONGODB "Build eta-mongodb" ON)
option(ETA_PACKAGES_HIGHS "Build eta-highs" ON)

if(ETA_PACKAGES_DUCKDB)
    add_subdirectory(db/duckdb)
endif()
if(ETA_PACKAGES_LIGHTGBM)
    add_subdirectory(ml/lightgbm)
endif()
if(ETA_PACKAGES_HTTP)
    add_subdirectory(net/http)
endif()
if(ETA_PACKAGES_MONGODB)
    add_subdirectory(db/mongodb)
endif()
if(ETA_PACKAGES_HIGHS)
    add_subdirectory(numerics/highs)
endif()
