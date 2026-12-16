include(FetchContent)

set(ETA_MONGOC_VERSION "2.6.1" CACHE STRING
    "Pinned mongo-c-driver version used by the eta-mongodb sidecar package.")
set(ETA_MONGOC_GIT_TAG "2.6.1" CACHE STRING
    "Pinned mongo-c-driver git tag used by the eta-mongodb sidecar package.")

# Fetch and configure the MongoDB C driver as static libraries. Defines
# mongoc::static, which carries libbson and the system libraries it needs.
function(eta_mongodb_fetch_mongoc)
    # Only the static libraries: a release ships the sidecar as one file.
    set(ENABLE_STATIC ON CACHE STRING "" FORCE)
    set(ENABLE_SHARED OFF CACHE BOOL "" FORCE)
    if(NOT WIN32)
        # They are linked into a shared library.
        set(ENABLE_PIC ON CACHE BOOL "" FORCE)
    endif()

    # ENABLE_TESTS covers the driver's test programs, BUILD_TESTING the rest
    # of its CTest entries. The latter is set for this function only: other
    # packages in the same build use it too.
    set(ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF)
    set(ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ENABLE_MAN_PAGES OFF CACHE BOOL "" FORCE)
    set(ENABLE_HTML_DOCS OFF CACHE BOOL "" FORCE)
    set(ENABLE_UNINSTALL OFF CACHE BOOL "" FORCE)

    # Off, or set outright rather than left to AUTO, so a library that
    # happens to be on the build machine never becomes a dependency.
    set(ENABLE_SASL OFF CACHE STRING "" FORCE)
    set(ENABLE_CLIENT_SIDE_ENCRYPTION OFF CACHE STRING "" FORCE)
    set(ENABLE_MONGODB_AWS_AUTH OFF CACHE STRING "" FORCE)
    set(ENABLE_SNAPPY OFF CACHE STRING "" FORCE)
    set(ENABLE_ZSTD OFF CACHE STRING "" FORCE)
    set(ENABLE_ZLIB OFF CACHE STRING "" FORCE)

    set(ENABLE_SRV ON CACHE BOOL "" FORCE)              # mongodb+srv:// (Atlas)
    set(USE_BUNDLED_UTF8PROC ON CACHE BOOL "" FORCE)    # SCRAM-SHA-256, non-ASCII passwords
    if(WIN32)
        set(ENABLE_SSL WINDOWS CACHE STRING "" FORCE)   # Secure Channel
    elseif(APPLE)
        set(ENABLE_SSL DARWIN CACHE STRING "" FORCE)
    else()
        set(ENABLE_SSL OPENSSL CACHE STRING "" FORCE)
    endif()

    FetchContent_Declare(
        mongo_c_driver
        GIT_REPOSITORY https://github.com/mongodb/mongo-c-driver.git
        GIT_TAG        ${ETA_MONGOC_GIT_TAG}
        GIT_SHALLOW    ON
        EXCLUDE_FROM_ALL
        SYSTEM
    )
    FetchContent_MakeAvailable(mongo_c_driver)

    if(NOT TARGET mongoc::static)
        message(FATAL_ERROR
            "Fetched mongo-c-driver did not define the expected mongoc::static target.")
    endif()
endfunction()
