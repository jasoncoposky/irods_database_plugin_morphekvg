# Usage: cmake -DSRC=<repo> -DTELOS=<telos-bin> -P cmake/CheckDbTelos.cmake
#   (also accepts -DWS_DIR=<repo>/telos for backwards compatibility)
# Verifies the compiled Telos AST workspace (telos/modules/irods_db_core.telos)
# with --strict-overflow, executes its embedded unit test suite, and asserts
# every exported public kernel achieves strength == "strong" with 0 uncontracted
# TCB calls and that all 5 expected irods_db_* kernels are present.
cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED TELOS OR "${TELOS}" STREQUAL "" OR NOT EXISTS "${TELOS}")
    message(FATAL_ERROR "CheckDbTelos.cmake: TELOS binary not found: '${TELOS}'")
endif()

if(DEFINED SRC AND NOT "${SRC}" STREQUAL "")
    set(_ws_dir "${SRC}/telos")
elseif(DEFINED WS_DIR AND NOT "${WS_DIR}" STREQUAL "")
    set(_ws_dir "${WS_DIR}")
else()
    message(FATAL_ERROR "CheckDbTelos.cmake: neither SRC nor WS_DIR was provided")
endif()

if(NOT EXISTS "${_ws_dir}/telos.workspace.json")
    message(FATAL_ERROR "CheckDbTelos.cmake: Telos workspace not found at '${_ws_dir}/telos.workspace.json'")
endif()

function(extract_json out_var text)
    if("${text}" STREQUAL "")
        set(${out_var} "" PARENT_SCOPE)
        return()
    endif()
    string(SUBSTRING "${text}" 0 1 first)
    if(first STREQUAL "{")
        set(${out_var} "${text}" PARENT_SCOPE)
        return()
    endif()
    string(FIND "${text}" "\n{" pos)
    if(pos EQUAL -1)
        set(${out_var} "" PARENT_SCOPE)
        return()
    endif()
    math(EXPR pos "${pos} + 1")
    string(SUBSTRING "${text}" ${pos} -1 json)
    set(${out_var} "${json}" PARENT_SCOPE)
endfunction()

function(json_is_true out_var json)
    string(JSON t ERROR_VARIABLE jerr TYPE "${json}" ${ARGN})
    if(jerr OR NOT t STREQUAL "BOOLEAN")
        set(${out_var} FALSE PARENT_SCOPE)
        return()
    endif()
    string(JSON v ERROR_VARIABLE jerr2 GET "${json}" ${ARGN})
    if(jerr2)
        set(${out_var} FALSE PARENT_SCOPE)
        return()
    endif()
    if(v)
        set(${out_var} TRUE PARENT_SCOPE)
    else()
        set(${out_var} FALSE PARENT_SCOPE)
    endif()
endfunction()

function(json_get_uint out_val out_ok json)
    set(${out_ok} FALSE PARENT_SCOPE)
    set(${out_val} "" PARENT_SCOPE)
    string(JSON t ERROR_VARIABLE jerr TYPE "${json}" ${ARGN})
    if(jerr OR NOT t STREQUAL "NUMBER")
        return()
    endif()
    string(JSON v ERROR_VARIABLE jerr2 GET "${json}" ${ARGN})
    if(jerr2 OR NOT v MATCHES "^[0-9]+$")
        return()
    endif()
    set(${out_val} "${v}" PARENT_SCOPE)
    set(${out_ok} TRUE PARENT_SCOPE)
endfunction()

function(json_get_string out_val out_ok json)
    set(${out_ok} FALSE PARENT_SCOPE)
    set(${out_val} "" PARENT_SCOPE)
    string(JSON t ERROR_VARIABLE jerr TYPE "${json}" ${ARGN})
    if(jerr OR NOT t STREQUAL "STRING")
        return()
    endif()
    string(JSON v ERROR_VARIABLE jerr2 GET "${json}" ${ARGN})
    if(jerr2)
        return()
    endif()
    set(${out_val} "${v}" PARENT_SCOPE)
    set(${out_ok} TRUE PARENT_SCOPE)
endfunction()

# 1. telos ws verify --dir "<ws>" --strict-overflow --json
execute_process(
    COMMAND "${TELOS}" ws verify --dir "${_ws_dir}" --strict-overflow --json
    OUTPUT_VARIABLE vout
    ERROR_VARIABLE verr
    RESULT_VARIABLE vrc
)
extract_json(vjson "${vout}")
if(NOT vrc EQUAL 0 OR vjson STREQUAL "")
    message(FATAL_ERROR "telos ws verify failed (exit ${vrc}):\nstdout:\n${vout}\nstderr:\n${verr}")
endif()
json_is_true(vok "${vjson}" ok)
json_get_uint(vfailed vfailed_ok "${vjson}" report vc_checks_failed)
json_get_uint(vpassed vpassed_ok "${vjson}" report vc_checks_passed)
if(NOT vok OR NOT vfailed_ok OR NOT vpassed_ok OR NOT vfailed EQUAL 0 OR NOT vpassed GREATER_EQUAL 1)
    message(FATAL_ERROR
        "telos ws verify strict JSON check failed (ok=${vok}, passed=${vpassed} [ok=${vpassed_ok}], failed=${vfailed} [ok=${vfailed_ok}]):\n${vout}")
endif()

# 2. telos ws test --dir "<ws>"
execute_process(
    COMMAND "${TELOS}" ws test --dir "${_ws_dir}"
    OUTPUT_VARIABLE tout
    ERROR_VARIABLE terr
    RESULT_VARIABLE trc
)
if(NOT trc EQUAL 0)
    message(FATAL_ERROR "telos ws test failed (exit ${trc}):\nstdout:\n${tout}\nstderr:\n${terr}")
endif()

# 3. telos ws explain --dir "<ws>" --json
execute_process(
    COMMAND "${TELOS}" ws explain --dir "${_ws_dir}" --json
    OUTPUT_VARIABLE eout
    ERROR_VARIABLE eerr
    RESULT_VARIABLE erc
)
extract_json(ejson "${eout}")
if(NOT erc EQUAL 0 OR ejson STREQUAL "")
    message(FATAL_ERROR "telos ws explain failed (exit ${erc}):\nstdout:\n${eout}\nstderr:\n${eerr}")
endif()
json_is_true(eok "${ejson}" ok)
string(JSON fns_type ERROR_VARIABLE jerr_type TYPE "${ejson}" functions)
if(NOT eok OR jerr_type OR NOT fns_type STREQUAL "ARRAY")
    message(FATAL_ERROR
        "telos ws explain check failed (ok=${eok}, functions_type=${fns_type}):\n${eout}")
endif()
string(JSON fn_count ERROR_VARIABLE jerr_len LENGTH "${ejson}" functions)
if(jerr_len OR NOT fn_count MATCHES "^[0-9]+$" OR fn_count LESS 5)
    message(FATAL_ERROR
        "telos ws explain check failed (expected >= 5 functions, got '${fn_count}'):\n${eout}")
endif()

set(_seen_kernels "")
math(EXPR last_fn "${fn_count} - 1")
foreach(i RANGE ${last_fn})
    json_get_string(fn_name fn_name_ok "${ejson}" functions ${i} fn_name)
    json_get_uint(tcb tcb_ok "${ejson}" functions ${i} tcb_uncontracted_count)
    json_get_string(strength strength_ok "${ejson}" functions ${i} strength)
    if(NOT fn_name_ok OR "${fn_name}" STREQUAL "")
        message(FATAL_ERROR "telos ws explain function[${i}] missing STRING fn_name:\n${eout}")
    endif()
    if(NOT tcb_ok OR NOT tcb EQUAL 0)
        message(FATAL_ERROR "${fn_name}: invalid or non-zero tcb_uncontracted_count='${tcb}' (ok=${tcb_ok})")
    endif()
    if(NOT strength_ok OR NOT strength STREQUAL "strong")
        message(FATAL_ERROR "${fn_name}: strength='${strength}' (ok=${strength_ok}), expected 'strong'")
    endif()
    list(APPEND _seen_kernels "${fn_name}")
endforeach()

set(_expected_kernels
    irods_db_ticket_check_uses
    irods_db_ticket_check_write_files
    irods_db_ticket_check_write_bytes
    irods_db_validate_limit_offset
    irods_db_normalize_access_rank
)
foreach(_k IN LISTS _expected_kernels)
    list(FIND _seen_kernels "${_k}" _k_idx)
    if(_k_idx EQUAL -1)
        message(FATAL_ERROR "telos ws explain missing required kernel '${_k}' (seen: ${_seen_kernels})")
    endif()
endforeach()

message("PASS: irods_db_telos verified (${vpassed} VCs passed, 0 failed, ${fn_count} strong exported kernels) and ws tests passed")
