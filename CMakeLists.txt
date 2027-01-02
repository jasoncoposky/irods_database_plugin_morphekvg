cmake_minimum_required(VERSION 3.24)
project(irods_database_plugin_morphekvg VERSION 1.0.0 LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Configurable sibling repository paths
set(IRODS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../irods" CACHE PATH "Path to iRODS source tree")
set(IRODS_BUILD_DIR "${IRODS_DIR}/build" CACHE PATH "Path to iRODS build directory")
set(MORPHEKVG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../project_morphekvg" CACHE PATH "Path to project_morphekvg repository")
set(MORPHEKV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../project_morphekv" CACHE PATH "Path to project_morphekv repository")
set(MORPHE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../project_morphe" CACHE PATH "Path to project_morphe repository")
set(DENDRON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../project_dendron" CACHE PATH "Path to project_dendron repository")
set(IRODS_DB_USE_TELOS "AUTO" CACHE STRING "Enable Z3-verified irods_db_telos core (AUTO, ON, OFF)")

# Ensure tests and tools resolve local iRODS shared libraries under ctest without manual LD_LIBRARY_PATH
list(APPEND CMAKE_BUILD_RPATH "${IRODS_BUILD_DIR}/lib" "${IRODS_BUILD_DIR}/server")

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(fmt REQUIRED)
include(FetchContent)

# Optional Z3 unsatisfiability short-circuit support
pkg_check_modules(Z3 QUIET z3)
set(_default_enable_z3 OFF)
if(Z3_FOUND)
    set(_default_enable_z3 ON)
endif()
option(MORPHEKVG_PLUGIN_ENABLE_Z3
    "Enable Z3 unsatisfiability short-circuit in query compiler"
    ${_default_enable_z3}
)

# Reuse cached xxHash source from sibling build if available (avoids redundant network clone)
if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_XXHASH
   AND EXISTS "${MORPHEKVG_DIR}/build/_deps/xxhash-src/cmake_unofficial/CMakeLists.txt")
    set(FETCHCONTENT_SOURCE_DIR_XXHASH
        "${MORPHEKVG_DIR}/build/_deps/xxhash-src"
        CACHE PATH "Reuse cached xxHash source" FORCE)
endif()

# ============================================================================
# Critical Subproject Ordering (enables dendron_smt_z3 without modifying project_morphekvg)
#   1. project_morphekv  -> defines morphe::morphe & morphekv::engine
#   2. project_dendron   -> defines dendron_core, dendron_dialects, dendron_codec_lite3,
#                           dendron_lens_lite3, and (when enabled) dendron_smt_z3
#   3. project_morphekvg -> defines morphekvg::engine (sees dendron_lens_lite3 already exists)
# ============================================================================

# 1. Project MorpheKV
if(NOT TARGET morphekv_engine)
    if(NOT EXISTS "${MORPHEKV_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "project_morphekv not found at '${MORPHEKV_DIR}'. Set -DMORPHEKV_DIR=<path>.")
    endif()
    set(MORPHEKV_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(MORPHE_DIR "${MORPHE_DIR}" CACHE PATH "" FORCE)
    add_subdirectory("${MORPHEKV_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/project_morphekv" EXCLUDE_FROM_ALL)
endif()

# 2. Project Dendron
if(NOT TARGET dendron_lens_lite3)
    if(NOT EXISTS "${DENDRON_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "project_dendron not found at '${DENDRON_DIR}'. Set -DDENDRON_DIR=<path>.")
    endif()
    set(DENDRON_BUILD_CLI OFF CACHE BOOL "" FORCE)
    set(DENDRON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(DENDRON_ENABLE_Z3 ${MORPHEKVG_PLUGIN_ENABLE_Z3} CACHE BOOL "" FORCE)
    set(LITE3CPP_DIR "${MORPHE_DIR}" CACHE PATH "" FORCE)
    if(Z3_FOUND)
        if(Z3_INCLUDE_DIRS)
            list(GET Z3_INCLUDE_DIRS 0 _z3_inc_dir)
            set(Z3_INCLUDE_DIR "${_z3_inc_dir}" CACHE PATH "" FORCE)
        endif()
        if(Z3_LIBRARY_DIRS)
            set(Z3_LIB "${Z3_LIBRARY_DIRS}" CACHE PATH "" FORCE)
        endif()
    endif()
    add_subdirectory("${DENDRON_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/project_dendron")
endif()

# 3. Project MorpheKVG
if(NOT TARGET morphekvg_engine)
    if(NOT EXISTS "${MORPHEKVG_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "project_morphekvg not found at '${MORPHEKVG_DIR}'. Set -DMORPHEKVG_DIR=<path>.")
    endif()
    set(MORPHEKVG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(MORPHEKVG_ENABLE_DENDRON_QUERY ON CACHE BOOL "" FORCE)
    add_subdirectory("${MORPHEKVG_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/project_morphekvg")
endif()

# 4. Self-contained morphekvg_server executable (for tests and CPack packaging)
if(NOT TARGET morphekvg_server)
    if(NOT EXISTS "${MORPHEKVG_DIR}/src/server/morphekvg_server_main.cpp")
        message(FATAL_ERROR "morphekvg_server_main.cpp not found under '${MORPHEKVG_DIR}/src/server'.")
    endif()
    add_executable(morphekvg_server
        "${MORPHEKVG_DIR}/src/server/morphekvg_server_main.cpp"
    )
    target_link_libraries(morphekvg_server PRIVATE
        morphekvg::engine
        Threads::Threads
    )
    if(NOT MSVC)
        target_compile_options(morphekvg_server PRIVATE
            $<$<CONFIG:Release,RelWithDebInfo>:-O3>
            -Wall
            -Wextra
        )
    endif()
endif()

# ============================================================================
# Core Static Library (irods_morphekvg_core)
# ============================================================================
add_library(irods_morphekvg_core STATIC
    src/core/binary_key.cpp
    src/compiler/schema_tables.cpp
    src/compiler/dendron_query_compiler.cpp
    src/catalog/catalog_store.cpp
    src/catalog/catalog_entities.cpp
    src/catalog/catalog_metadata_acl.cpp
    src/catalog/catalog_query.cpp
    src/catalog/catalog_dml.cpp
)

target_include_directories(irods_morphekvg_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_include_directories(irods_morphekvg_core SYSTEM PUBLIC
    "${IRODS_DIR}/lib/core/include"
    "${IRODS_BUILD_DIR}/lib/core/include"
    "${IRODS_DIR}/lib/api/include"
    "${IRODS_DIR}/lib/filesystem/include"
    "${IRODS_DIR}/server/core/include"
    "${IRODS_DIR}/server/icat/include"
    "${IRODS_DIR}/server/genquery2/include"
    "${IRODS_BUILD_DIR}/server/genquery2/dsl"
)

target_link_directories(irods_morphekvg_core PUBLIC
    "${IRODS_BUILD_DIR}/lib"
    "${IRODS_BUILD_DIR}/server"
)

target_link_libraries(irods_morphekvg_core PUBLIC
    morphekvg::engine
    irods_common
    fmt::fmt
)

if(TARGET dendron_modelcheck)
    target_link_libraries(irods_morphekvg_core PUBLIC dendron_modelcheck)
endif()

# Optional Z3-verified Telos AST workspace (`telos/modules/irods_db_core.telos`)
set(_irods_db_telos_root "${CMAKE_CURRENT_SOURCE_DIR}/../project_telos")
if(DEFINED TELOS_ROOT AND NOT "${TELOS_ROOT}" STREQUAL "")
    set(_irods_db_telos_root "${TELOS_ROOT}")
elseif(DEFINED ENV{TELOS_ROOT} AND NOT "$ENV{TELOS_ROOT}" STREQUAL "")
    set(_irods_db_telos_root "$ENV{TELOS_ROOT}")
endif()

set(_irods_db_telos_bin "")
if(DEFINED TELOS_BIN AND NOT "${TELOS_BIN}" STREQUAL "" AND EXISTS "${TELOS_BIN}" AND NOT IS_DIRECTORY "${TELOS_BIN}")
    get_filename_component(_irods_db_telos_bin "${TELOS_BIN}" ABSOLUTE)
elseif(EXISTS "${_irods_db_telos_root}/build/telos" AND NOT IS_DIRECTORY "${_irods_db_telos_root}/build/telos")
    get_filename_component(_irods_db_telos_bin "${_irods_db_telos_root}/build/telos" ABSOLUTE)
else()
    find_program(_irods_db_telos_prog NAMES telos)
    if(_irods_db_telos_prog)
        set(_irods_db_telos_bin "${_irods_db_telos_prog}")
    endif()
    unset(_irods_db_telos_prog CACHE)
endif()

string(TOUPPER "${IRODS_DB_USE_TELOS}" _irods_db_use_telos_upper)
set(_irods_db_enable_telos OFF)
if(_irods_db_use_telos_upper STREQUAL "ON" OR
   _irods_db_use_telos_upper STREQUAL "TRUE" OR
   _irods_db_use_telos_upper STREQUAL "1")
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/telos/telos.workspace.json" OR
       NOT EXISTS "${_irods_db_telos_root}/cmake/TelosMacros.cmake" OR
       "${_irods_db_telos_bin}" STREQUAL "")
        message(FATAL_ERROR
            "IRODS_DB_USE_TELOS=${IRODS_DB_USE_TELOS} requested, but Telos workspace/macros/binary not found "
            "(TELOS_ROOT='${_irods_db_telos_root}', TELOS_BIN='${_irods_db_telos_bin}')")
    endif()
    set(_irods_db_enable_telos ON)
elseif(_irods_db_use_telos_upper STREQUAL "AUTO")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/telos/telos.workspace.json" AND
       EXISTS "${_irods_db_telos_root}/cmake/TelosMacros.cmake" AND
       NOT "${_irods_db_telos_bin}" STREQUAL "")
        set(_irods_db_enable_telos ON)
    endif()
elseif(_irods_db_use_telos_upper STREQUAL "OFF" OR
       _irods_db_use_telos_upper STREQUAL "FALSE" OR
       _irods_db_use_telos_upper STREQUAL "0")
    set(_irods_db_enable_telos OFF)
else()
    message(FATAL_ERROR
        "Invalid IRODS_DB_USE_TELOS='${IRODS_DB_USE_TELOS}'. Expected AUTO, ON, TRUE, 1, OFF, FALSE, or 0.")
endif()

if(_irods_db_enable_telos)
    include("${_irods_db_telos_root}/cmake/TelosMacros.cmake")
    telos_add_library(irods_db_telos
        WORKSPACE "${CMAKE_CURRENT_SOURCE_DIR}/telos"
        OPT O3
        LTO
    )
    target_link_libraries(irods_morphekvg_core PUBLIC irods_db_telos)
    target_compile_definitions(irods_morphekvg_core PUBLIC IRODS_DB_USE_TELOS=1)
    message(STATUS "irods_database_plugin_morphekvg: Z3-verified irods_db_telos ENABLED (${_irods_db_telos_root})")
else()
    if(EXISTS "${_irods_db_telos_root}/cmake/TelosModelcheck.cmake")
        include("${_irods_db_telos_root}/cmake/TelosModelcheck.cmake")
    endif()
    message(STATUS "irods_database_plugin_morphekvg: irods_db_telos DISABLED (using C++ reference fallback)")
endif()

if(MORPHEKVG_PLUGIN_ENABLE_Z3)
    if(TARGET dendron_smt_z3)
        target_link_libraries(irods_morphekvg_core PUBLIC dendron_smt_z3)
        target_compile_definitions(irods_morphekvg_core PUBLIC MORPHEKVG_PLUGIN_ENABLE_Z3=1)
        message(STATUS "irods_database_plugin_morphekvg: Z3 unsatisfiability short-circuit ENABLED")
    else()
        message(FATAL_ERROR
            "MORPHEKVG_PLUGIN_ENABLE_Z3=ON requested, but dendron_smt_z3 target was not built (check libz3 / z3++.h).")
    endif()
else()
    message(STATUS "irods_database_plugin_morphekvg: Z3 unsatisfiability short-circuit DISABLED")
endif()

if(NOT MSVC)
    target_compile_options(irods_morphekvg_core PRIVATE -Wall -Wextra)
    # Upstream iRODS genquery2_ast_types.hpp uses same-name fields/types (built under Clang 16);
    # GCC 13+ enforces -Wchanges-meaning as an error on those third-party headers.
    target_compile_options(irods_morphekvg_core PUBLIC
        $<$<CXX_COMPILER_ID:GNU>:-Wno-changes-meaning>
    )
endif()

# ============================================================================
# Shared Database Plugin Target (libmorphekvg.so + libl3kvg.so compat symlink)
# ============================================================================
add_library(irods_database_plugin_morphekvg SHARED
    src/plugin/db_plugin.cpp
    src/plugin/db_ops_lifecycle.cpp
    src/plugin/db_ops_query.cpp
    src/plugin/db_ops_dml.cpp
)
set_target_properties(irods_database_plugin_morphekvg PROPERTIES
    PREFIX "lib"
    OUTPUT_NAME "morphekvg"
)
target_compile_definitions(irods_database_plugin_morphekvg PRIVATE IRODS_SERVER)
target_link_libraries(irods_database_plugin_morphekvg PRIVATE
    irods_morphekvg_core
    morphekvg::engine
    irods_common
    irods_server
    fmt::fmt
    ${CMAKE_DL_LIBS}
)
if(MORPHEKVG_PLUGIN_ENABLE_Z3 AND TARGET dendron_smt_z3)
    target_link_libraries(irods_database_plugin_morphekvg PRIVATE dendron_smt_z3)
endif()
if(NOT MSVC)
    target_compile_options(irods_database_plugin_morphekvg PRIVATE -Wall -Wextra)
endif()

add_custom_command(TARGET irods_database_plugin_morphekvg POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E create_symlink
        "$<TARGET_FILE_NAME:irods_database_plugin_morphekvg>"
        "$<TARGET_FILE_DIR:irods_database_plugin_morphekvg>/libl3kvg.so"
    COMMENT "Creating compatibility symlink libl3kvg.so -> $<TARGET_FILE_NAME:irods_database_plugin_morphekvg>"
)

install(TARGETS irods_database_plugin_morphekvg
    LIBRARY DESTINATION lib/irods/plugins/database
)
install(CODE "
    file(MAKE_DIRECTORY \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/lib/irods/plugins/database\")
    execute_process(
        COMMAND \"${CMAKE_COMMAND}\" -E create_symlink
            libmorphekvg.so
            \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/lib/irods/plugins/database/libl3kvg.so\"
        RESULT_VARIABLE _symlink_rc
    )
    if(NOT _symlink_rc EQUAL 0)
        message(FATAL_ERROR \"Failed to create compatibility symlink libl3kvg.so (rc=\${_symlink_rc})\")
    endif()
")

install(TARGETS morphekvg_server
    RUNTIME DESTINATION bin
)

# ============================================================================
# Standalone Offline Verification CLI (`irods-morphekvg-verify`)
# ============================================================================
add_executable(irods-morphekvg-verify
    src/cli/verify_main.cpp
)
target_link_libraries(irods-morphekvg-verify PRIVATE
    irods_morphekvg_core
    morphekvg::engine
    irods_common
    irods_server
    Threads::Threads
)
if(NOT MSVC)
    target_compile_options(irods-morphekvg-verify PRIVATE -Wall -Wextra)
endif()
install(TARGETS irods-morphekvg-verify
    RUNTIME DESTINATION bin
)

# ============================================================================
# GoogleTest Discovery & Test Macro
# ============================================================================
enable_testing()

set(_morphekvg_gtest_main "")
find_package(GTest QUIET)
if(TARGET GTest::gtest_main)
    set(_morphekvg_gtest_main GTest::gtest_main)
elseif(TARGET gtest_main)
    set(_morphekvg_gtest_main gtest_main)
else()
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    if(EXISTS "${MORPHEKVG_DIR}/build/_deps/googletest-src/CMakeLists.txt")
        add_subdirectory(
            "${MORPHEKVG_DIR}/build/_deps/googletest-src"
            "${CMAKE_CURRENT_BINARY_DIR}/googletest-build"
            EXCLUDE_FROM_ALL
        )
    elseif(EXISTS "${MORPHEKVG_DIR}/build/_deps/gtest-src/CMakeLists.txt")
        add_subdirectory(
            "${MORPHEKVG_DIR}/build/_deps/gtest-src"
            "${CMAKE_CURRENT_BINARY_DIR}/googletest-build"
            EXCLUDE_FROM_ALL
        )
    else()
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG        v1.17.0
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(googletest)
    endif()
    if(TARGET GTest::gtest_main)
        set(_morphekvg_gtest_main GTest::gtest_main)
    else()
        set(_morphekvg_gtest_main gtest_main)
    endif()
endif()

macro(add_morphekvg_test name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE
        irods_morphekvg_core
        ${_morphekvg_gtest_main}
    )
    target_compile_definitions(${name} PRIVATE
        MORPHEKVG_SERVER_BIN="$<TARGET_FILE:morphekvg_server>"
    )
    add_dependencies(${name} morphekvg_server)
    if(NOT MSVC)
        target_compile_options(${name} PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME ${name} COMMAND ${name} WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endmacro()

macro(add_morphekvg_plugin_test name)
    add_morphekvg_test(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE
        irods_common
        irods_server
        ${CMAKE_DL_LIBS}
    )
    target_compile_definitions(${name} PRIVATE
        MORPHEKVG_ENABLE_PLUGIN_FIXTURE=1
    )
    if(TARGET irods_database_plugin_morphekvg)
        target_compile_definitions(${name} PRIVATE
            MORPHEKVG_PLUGIN_SO="$<TARGET_FILE:irods_database_plugin_morphekvg>"
            MORPHEKVG_COMPAT_PLUGIN_SO="$<TARGET_FILE_DIR:irods_database_plugin_morphekvg>/libl3kvg.so"
        )
        add_dependencies(${name} irods_database_plugin_morphekvg)
    endif()
endmacro()

# Registered Core/Compiler/Catalog Test Targets (8 suites)
add_morphekvg_test(test_core_models_and_fixture tests/test_core_models_and_fixture.cpp)
add_morphekvg_test(test_dendron_compiler tests/test_dendron_compiler.cpp)
add_morphekvg_test(test_z3_contradiction_short_circuit tests/test_z3_contradiction_short_circuit.cpp)
add_morphekvg_test(test_catalog_entities_and_dml tests/test_catalog_entities_and_dml.cpp)
add_morphekvg_test(test_property_index_avu_ranges tests/test_property_index_avu_ranges.cpp)
add_morphekvg_test(test_dendron_pushdown_and_lens tests/test_dendron_pushdown_and_lens.cpp)
add_morphekvg_test(test_subtree_walk_and_batch_delete tests/test_subtree_walk_and_batch_delete.cpp)
add_morphekvg_test(test_zero_alloc_hot_path tests/test_zero_alloc_hot_path.cpp)

# Registered Plugin GTest Suites (15 suites, ALL against real ephemeral morphekvg_server)
add_morphekvg_plugin_test(test_plugin_dendron_ast tests/test_plugin_dendron_ast.cpp)
add_morphekvg_plugin_test(test_plugin_identity tests/test_plugin_identity.cpp)
add_morphekvg_plugin_test(test_plugin_data tests/test_plugin_data.cpp)
add_morphekvg_plugin_test(test_plugin_acls tests/test_plugin_acls.cpp)
add_morphekvg_plugin_test(test_plugin_metadata tests/test_plugin_metadata.cpp)
add_morphekvg_plugin_test(test_plugin_collections tests/test_plugin_collections.cpp)
add_morphekvg_plugin_test(test_plugin_resources tests/test_plugin_resources.cpp)
add_morphekvg_plugin_test(test_plugin_federation tests/test_plugin_federation.cpp)
add_morphekvg_plugin_test(test_plugin_misc tests/test_plugin_misc.cpp)
add_morphekvg_plugin_test(test_plugin_environment tests/test_plugin_environment.cpp)
add_morphekvg_plugin_test(test_plugin_genquery2 tests/test_plugin_genquery2.cpp)
add_morphekvg_plugin_test(test_repro_imkdir tests/test_repro_imkdir.cpp)
add_morphekvg_plugin_test(test_repro_icp tests/test_repro_icp.cpp)
add_morphekvg_plugin_test(test_e2e_lite3_zero_copy_benchmark tests/test_e2e_lite3_zero_copy_benchmark.cpp)
add_morphekvg_plugin_test(test_real_morphekvg_integration tests/test_real_morphekvg_integration.cpp)

# ============================================================================
# Formal Verification, Specular Model Checking, CLI & Operational Parity CTests
# ============================================================================

# 1. Compiled Telos AST workspace verification (exit-77 honest Not-Run if telos missing)
if(NOT "${_irods_db_telos_bin}" STREQUAL "" AND EXISTS "${_irods_db_telos_bin}")
    add_test(NAME test_db_telos_verify
        COMMAND "${CMAKE_COMMAND}"
                "-DTELOS=${_irods_db_telos_bin}"
                "-DSRC=${CMAKE_CURRENT_SOURCE_DIR}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckDbTelos.cmake"
    )
else()
    set(_irods_db_telos_skip "SKIP: telos binary not found (set TELOS_ROOT or TELOS_BIN)")
    add_test(NAME test_db_telos_verify
        COMMAND sh -c "\"$0\" -E echo \"$1\"; exit 77"
                "${CMAKE_COMMAND}" "${_irods_db_telos_skip}"
    )
endif()
set_tests_properties(test_db_telos_verify PROPERTIES SKIP_RETURN_CODE 77 LABELS "telos;verification")

# 2. Differential parity test for all 5 compiled Telos C-ABI kernels vs C++ reference
add_morphekvg_test(test_db_telos_differential tests/test_db_telos_differential.cpp)

# 3. Specular Dual-Loop Model Checking (Loop B + Buggy Replay + Loop A + Live 4-Thread Linearizability)
if(TARGET dendron_modelcheck)
    add_morphekvg_test(test_catalog_specular tests/test_catalog_specular.cpp)
    get_filename_component(_morphekvg_dendron_abs "${DENDRON_DIR}" ABSOLUTE)
    set(_morphekvg_tla2tools_jar "${_morphekvg_dendron_abs}/tools/specular/cache/tla2tools.jar")
    if(DEFINED TLA2TOOLS_JAR AND NOT "${TLA2TOOLS_JAR}" STREQUAL "")
        set(_morphekvg_tla2tools_jar "${TLA2TOOLS_JAR}")
    elseif(DEFINED ENV{TLA2TOOLS_JAR} AND NOT "$ENV{TLA2TOOLS_JAR}" STREQUAL "")
        set(_morphekvg_tla2tools_jar "$ENV{TLA2TOOLS_JAR}")
    endif()
    target_compile_definitions(test_catalog_specular PRIVATE
        MORPHEKVG_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        MORPHEKVG_SPECULAR_RUNNER="${_morphekvg_dendron_abs}/tools/specular/specular_run.py"
        MORPHEKVG_TLA2TOOLS_JAR="${_morphekvg_tla2tools_jar}"
        MORPHEKVG_TELOS_BIN="${_irods_db_telos_bin}"
    )
endif()

if(COMMAND telos_add_modelcheck_test AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/specs/tla/CatalogConcurrency.tla" AND
   EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/specs/tla/CatalogConcurrency.cfg")
    telos_add_modelcheck_test(
        NAME modelcheck_catalog_concurrency
        SPEC "${CMAKE_CURRENT_SOURCE_DIR}/specs/tla/CatalogConcurrency.tla"
        CFG "${CMAKE_CURRENT_SOURCE_DIR}/specs/tla/CatalogConcurrency.cfg"
        DENDRON_ROOT "${DENDRON_DIR}"
        TIMEOUT 120
    )
endif()

# 4. Standalone CLI verification suite
add_morphekvg_test(test_cli_verify tests/test_cli_verify.cpp)
target_compile_definitions(test_cli_verify PRIVATE
    MORPHEKVG_VERIFY_CLI_BIN="$<TARGET_FILE:irods-morphekvg-verify>"
)
add_dependencies(test_cli_verify irods-morphekvg-verify)

# 5. Exported plugin_factory symbol parity check
add_test(NAME test_plugin_symbol
    COMMAND bash -c "nm -D \"$1\" | grep -E ' [TW] plugin_factory$'" --
            "$<TARGET_FILE:irods_database_plugin_morphekvg>"
)

# 6. Automated zero-legacy identifier audit
add_test(NAME test_zero_legacy_audit
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/scripts/zero_legacy_audit.sh"
                 "${CMAKE_CURRENT_SOURCE_DIR}"
)

# 7. Joint Dual-Plugin Co-Existence Test (libmorphekvg.so + libirods_rule_engine_plugin-dendron.so)
set(_default_rep_plugin_so "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../irods_rule_engine_plugin_dendron/build_irods6/libirods_rule_engine_plugin-dendron.so")
    set(_default_rep_plugin_so
        "${CMAKE_CURRENT_SOURCE_DIR}/../irods_rule_engine_plugin_dendron/build_irods6/libirods_rule_engine_plugin-dendron.so")
endif()
set(IRODS_REP_PLUGIN_SO "${_default_rep_plugin_so}" CACHE FILEPATH
    "Optional path to local iRODS 6 libirods_rule_engine_plugin-dendron.so for joint co-existence test")

set(_default_rep_verify_cli "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../irods_rule_engine_plugin_dendron/build_irods6/irods-dendron-verify")
    set(_default_rep_verify_cli
        "${CMAKE_CURRENT_SOURCE_DIR}/../irods_rule_engine_plugin_dendron/build_irods6/irods-dendron-verify")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../irods_rule_engine_plugin_dendron/build/irods-dendron-verify")
    set(_default_rep_verify_cli
        "${CMAKE_CURRENT_SOURCE_DIR}/../irods_rule_engine_plugin_dendron/build/irods-dendron-verify")
endif()
set(IRODS_REP_VERIFY_CLI_BIN "${_default_rep_verify_cli}" CACHE FILEPATH
    "Optional path to irods-dendron-verify CLI for side-by-side CLI verification test")

set(_default_rep_hipaa_policy "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../irods_rule_engine_plugin_dendron/policies/hipaa_irods.json")
    set(_default_rep_hipaa_policy
        "${CMAKE_CURRENT_SOURCE_DIR}/../irods_rule_engine_plugin_dendron/policies/hipaa_irods.json")
endif()
set(IRODS_REP_HIPAA_POLICY "${_default_rep_hipaa_policy}" CACHE FILEPATH
    "Optional path to policies/hipaa_irods.json for side-by-side CLI verification test")

add_morphekvg_plugin_test(test_dual_plugin_coexistence tests/test_dual_plugin_coexistence.cpp)
target_include_directories(test_dual_plugin_coexistence SYSTEM PRIVATE
    "${IRODS_DIR}/server/re/include"
)
target_compile_definitions(test_dual_plugin_coexistence PRIVATE
    MORPHEKVG_VERIFY_CLI_BIN="$<TARGET_FILE:irods-morphekvg-verify>"
    IRODS_REP_PLUGIN_SO_DEFAULT="${IRODS_REP_PLUGIN_SO}"
    IRODS_REP_VERIFY_CLI_DEFAULT="${IRODS_REP_VERIFY_CLI_BIN}"
    IRODS_REP_HIPAA_POLICY_DEFAULT="${IRODS_REP_HIPAA_POLICY}"
)
add_dependencies(test_dual_plugin_coexistence irods-morphekvg-verify)

# ============================================================================
# Standalone Real-Server Microbenchmark Executable
# ============================================================================
add_executable(bench_morphekvg_micro
    benchmarks/bench_morphekvg_micro.cpp
)
target_include_directories(bench_morphekvg_micro PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
)
target_link_libraries(bench_morphekvg_micro PRIVATE
    irods_morphekvg_core
    irods_common
    irods_server
    ${CMAKE_DL_LIBS}
)
target_compile_definitions(bench_morphekvg_micro PRIVATE
    MORPHEKVG_SERVER_PROCESS_ONLY=1
    MORPHEKVG_SERVER_BIN="$<TARGET_FILE:morphekvg_server>"
    MORPHEKVG_PLUGIN_SO="$<TARGET_FILE:irods_database_plugin_morphekvg>"
)
add_dependencies(bench_morphekvg_micro
    morphekvg_server
    irods_database_plugin_morphekvg
)
if(NOT MSVC)
    target_compile_options(bench_morphekvg_micro PRIVATE
        $<$<CONFIG:Release,RelWithDebInfo>:-O3>
        -Wall
        -Wextra
    )
endif()

# ============================================================================
# CPack (.deb) Packaging Configuration
# ============================================================================
set(CPACK_GENERATOR "DEB")
set(CPACK_PACKAGE_NAME "irods-database-plugin-morphekvg")
set(CPACK_PACKAGE_VENDOR "iRODS Consortium")
set(CPACK_PACKAGE_CONTACT "iRODS Consortium <support@irods.org>")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "iRODS MorpheKVG + Dendron Graph Database Plugin")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_SET_DESTDIR ON)
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "iRODS Consortium <support@irods.org>")
set(CPACK_DEBIAN_PACKAGE_SECTION "contrib/science")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "amd64")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "irods-server (>= 5.1.0), irods-runtime (>= 5.1.0), libzmq5, libzstd1")
set(CPACK_DEBIAN_PACKAGE_PROVIDES "irods-database-plugin-l3kvg")
set(CPACK_DEBIAN_PACKAGE_REPLACES "irods-database-plugin-l3kvg")
include(CPack)
