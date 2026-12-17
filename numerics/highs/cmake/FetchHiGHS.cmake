include(FetchContent)

set(ETA_HIGHS_UPSTREAM_VERSION "1.16.1" CACHE STRING
    "Pinned HiGHS version used by the eta-highs sidecar package.")

# Fetch and configure HiGHS as a static library. Defines the target `highs`.
#
# The settings below are plain variables, not cache entries: they hold in this
# function only, so the other packages in the same build never see them.
function(eta_highs_fetch)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)   # option() keeps these variables

    set(BUILD_SHARED_LIBS OFF)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON) # linked into a shared library
    set(BUILD_CXX_EXE OFF)
    set(BUILD_TESTING OFF)
    set(BUILD_EXAMPLES OFF)
    set(BUILD_SHARED_EXTRAS_LIB OFF)
    set(CI OFF)
    # Off, so a library on the build machine never becomes a dependency.
    # Compressed model files (.mps.gz) are therefore not read.
    set(ZLIB OFF)
    # HiPO needs BLAS, METIS and other code under licences of their own.
    # Without it HiGHS is MIT throughout.
    set(HIPO OFF)

    FetchContent_Declare(
        highs_upstream
        GIT_REPOSITORY https://github.com/ERGO-Code/HiGHS.git
        GIT_TAG        "v${ETA_HIGHS_UPSTREAM_VERSION}"
        GIT_SHALLOW    ON
        EXCLUDE_FROM_ALL
        SYSTEM
    )
    FetchContent_MakeAvailable(highs_upstream)

    if(NOT TARGET highs)
        message(FATAL_ERROR "Fetched HiGHS did not define the expected highs target.")
    endif()
    get_target_property(_type highs TYPE)
    if(NOT _type STREQUAL "STATIC_LIBRARY")
        message(FATAL_ERROR "HiGHS should be a static library, but is ${_type}.")
    endif()
    set(ETA_HIGHS_SOURCE_DIR "${highs_upstream_SOURCE_DIR}" PARENT_SCOPE)
endfunction()
