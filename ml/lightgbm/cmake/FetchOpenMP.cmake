include(FetchContent)

# LLVM's OpenMP runtime as a static library, for Linux builds with Clang, so
# the sidecar is one file and needs no OpenMP installed where it runs.
#
# It is built while configuring, because find_package(OpenMP) (called here and
# by LightGBM) links a test program with it.
set(ETA_LLVM_OPENMP_VERSION "19.1.7")

function(eta_lightgbm_fetch_openmp)
    set(_base "https://github.com/llvm/llvm-project/releases/download/llvmorg-${ETA_LLVM_OPENMP_VERSION}")
    set(_root "${CMAKE_BINARY_DIR}/_deps/llvm-openmp")

    # openmp/ looks for LLVM's shared CMake modules beside it, in cmake/.
    FetchContent_Populate(llvm_cmake QUIET
        URL "${_base}/cmake-${ETA_LLVM_OPENMP_VERSION}.src.tar.xz"
        URL_HASH SHA256=11c5a28f90053b0c43d0dec3d0ad579347fc277199c005206b963c19aae514e3
        SOURCE_DIR "${_root}/cmake"
        SUBBUILD_DIR "${_root}/cmake-subbuild")
    FetchContent_Populate(llvm_openmp QUIET
        URL "${_base}/openmp-${ETA_LLVM_OPENMP_VERSION}.src.tar.xz"
        URL_HASH SHA256=bd7e6901ab086fd268750363017935fd4a717c153dad3c2aab86cb0140d9e3fe
        SOURCE_DIR "${_root}/openmp"
        SUBBUILD_DIR "${_root}/openmp-subbuild")

    set(_build "${_root}/build")
    set(_library "${_build}/runtime/src/libomp.a")
    if(NOT EXISTS "${_library}")
        message(STATUS "Building LLVM OpenMP ${ETA_LLVM_OPENMP_VERSION} (static)")
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -S "${_root}/openmp" -B "${_build}" -G "${CMAKE_GENERATOR}"
                "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
                "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
                "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
                -DCMAKE_BUILD_TYPE=Release
                -DCMAKE_POSITION_INDEPENDENT_CODE=ON
                -DLIBOMP_ENABLE_SHARED=OFF
                -DLIBOMP_INSTALL_ALIASES=OFF
                -DLIBOMP_OMPT_SUPPORT=OFF
                -DOPENMP_ENABLE_OMPT_TOOLS=OFF
                -DOPENMP_ENABLE_LIBOMPTARGET=OFF
            OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
        execute_process(
            COMMAND "${CMAKE_COMMAND}" --build "${_build}" --target omp --parallel
            OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
    endif()

    # What find_package(OpenMP) would otherwise look for on the system.
    foreach(_lang IN ITEMS C CXX)
        set(OpenMP_${_lang}_FLAGS "-fopenmp=libomp -I${_build}/runtime/src" CACHE STRING "" FORCE)
        set(OpenMP_${_lang}_LIB_NAMES "omp" CACHE STRING "" FORCE)
    endforeach()
    set(OpenMP_omp_LIBRARY "${_library}" CACHE FILEPATH "" FORCE)
endfunction()
