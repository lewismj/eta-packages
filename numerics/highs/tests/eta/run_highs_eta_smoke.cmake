# Run the package's Eta tests as a program uses the package: an app with a
# path dependency on a copy of it (its real eta.toml, sources and sidecar).
cmake_minimum_required(VERSION 3.28)

foreach(required_var
        PACKAGE_SOURCE_ROOT
        FIXTURE_ROOT
        SIDECAR_BINARY
        SIDECAR_ARCH_DIR
        ETA_ETA_EXECUTABLE
        ETA_ETAI_EXECUTABLE
        ETA_STDLIB_DIR)
    if(NOT DEFINED ${required_var} OR "${${required_var}}" STREQUAL "")
        message(FATAL_ERROR "Missing required variable: ${required_var}")
    endif()
endforeach()

set(package_root "${FIXTURE_ROOT}/highs")
set(app_root "${FIXTURE_ROOT}/app")
get_filename_component(sidecar_name "${SIDECAR_BINARY}" NAME)

file(REMOVE_RECURSE "${FIXTURE_ROOT}")
file(COPY "${PACKAGE_SOURCE_ROOT}/eta.toml" "${PACKAGE_SOURCE_ROOT}/src"
     DESTINATION "${package_root}")
file(COPY "${SIDECAR_BINARY}" DESTINATION "${package_root}/libs/${SIDECAR_ARCH_DIR}")

file(WRITE "${app_root}/eta.toml"
"[package]
name = \"highs_app\"
version = \"0.1.0\"
license = \"MIT\"

[compatibility]
eta = \">=0.4.4, <0.5\"

[dependencies]
eta-highs = { path = \"../highs\" }
")
file(WRITE "${app_root}/src/highs_app.eta"
"(module highs_app
  (import std.io)
  (import optim.highs)
  (begin (println \"imported\")))
")
file(WRITE "${app_root}/src/call.eta"
"(module call
  (import std.io)
  (import optim.highs)
  (begin
    (println \"imported\")
    (println (highs:version))))
")
file(COPY "${PACKAGE_SOURCE_ROOT}/tests/eta/highs_smoke.test.eta" DESTINATION "${app_root}/tests")
file(GLOB examples "${PACKAGE_SOURCE_ROOT}/examples/*.eta")
file(COPY ${examples} DESTINATION "${app_root}/src")

# Run a command in the app; its exit status and output in <prefix>_status
# and <prefix>_output.
function(run_in_app prefix)
    execute_process(
        COMMAND ${ARGN}
        WORKING_DIRECTORY "${app_root}"
        RESULT_VARIABLE status
        OUTPUT_VARIABLE output
        ERROR_VARIABLE output
    )
    set(${prefix}_status "${status}" PARENT_SCOPE)
    set(${prefix}_output "${output}" PARENT_SCOPE)
endfunction()

# The standard library of the Eta SDK the package was built against. The
# package itself is found in the app's .eta/modules, where eta build puts it.
set(ENV{ETA_MODULE_PATH} "${ETA_STDLIB_DIR}")

# 1. eta resolves the package and accepts its manifest.
run_in_app(build "${ETA_ETA_EXECUTABLE}" build)
if(NOT build_status EQUAL 0)
    message(FATAL_ERROR "eta build failed:\n${build_output}")
endif()

# 2. The tests pass, all of them.
run_in_app(smoke "${ETA_ETAI_EXECUTABLE}" tests/highs_smoke.test.eta)
message("${smoke_output}")
if(NOT smoke_status EQUAL 0 OR smoke_output MATCHES "not ok" OR NOT smoke_output MATCHES "\nok 13 ")
    message(FATAL_ERROR "HiGHS Eta tests failed (exit status ${smoke_status})")
endif()

# 3. The examples run to the end.
foreach(example IN LISTS examples)
    get_filename_component(name "${example}" NAME)
    run_in_app(example "${ETA_ETAI_EXECUTABLE}" "src/${name}")
    message("${name}:\n${example_output}")
    if(NOT example_status EQUAL 0 OR NOT example_output MATCHES "done")
        message(FATAL_ERROR "The example ${name} failed (exit status ${example_status})")
    endif()
endforeach()

# 4. The sidecar loads on first call, not on import: without its file, a
#    program that only imports the module runs, and one that calls it fails.
file(GLOB_RECURSE installed_sidecars "${app_root}/.eta/*/${sidecar_name}")
if(NOT installed_sidecars)
    message(FATAL_ERROR "eta build put no ${sidecar_name} in ${app_root}/.eta")
endif()
file(REMOVE ${installed_sidecars} "${package_root}/libs/${SIDECAR_ARCH_DIR}/${sidecar_name}")
run_in_app(import "${ETA_ETAI_EXECUTABLE}" src/highs_app.eta)
if(NOT import_status EQUAL 0 OR NOT import_output MATCHES "imported")
    message(FATAL_ERROR "Importing optim.highs should not load the sidecar:\n${import_output}")
endif()
run_in_app(call "${ETA_ETAI_EXECUTABLE}" src/call.eta)
if(call_status EQUAL 0 OR NOT call_output MATCHES "imported")
    message(FATAL_ERROR
        "Calling optim.highs without its sidecar should fail at the call:\n${call_output}")
endif()
