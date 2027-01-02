if(NOT DEFINED TELOS OR "${TELOS}" STREQUAL "" OR NOT EXISTS "${TELOS}")
    message(FATAL_ERROR "CheckDbTelos.cmake: TELOS binary not found: '${TELOS}'")
endif()
if(NOT DEFINED WS_DIR OR "${WS_DIR}" STREQUAL "" OR NOT EXISTS "${WS_DIR}/telos.workspace.json")
    message(FATAL_ERROR "CheckDbTelos.cmake: Telos workspace not found: '${WS_DIR}'")
endif()

execute_process(
    COMMAND "${TELOS}" ws verify --strict-overflow --dir "${WS_DIR}"
    RESULT_VARIABLE _verify_rc
)
if(NOT _verify_rc EQUAL 0)
    message(FATAL_ERROR "telos ws verify failed with exit code ${_verify_rc}")
endif()

execute_process(
    COMMAND "${TELOS}" ws test --dir "${WS_DIR}"
    RESULT_VARIABLE _test_rc
)
if(NOT _test_rc EQUAL 0)
    message(FATAL_ERROR "telos ws test failed with exit code ${_test_rc}")
endif()
