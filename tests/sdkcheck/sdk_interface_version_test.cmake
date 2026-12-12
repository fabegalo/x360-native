execute_process(COMMAND "${CMAKE_COMMAND}" -E env X360N_TEST_LEGACY_MODULE_ABI=1
  "${TEST_EXE}" "[module-abi]"
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 30)
if("${result}" STREQUAL "0" OR NOT "${output}${error}" MATCHES
    "asked for .*IObjectTable version 6, which is served only at version 7")
  message(FATAL_ERROR "Expected an explicit fatal ABI rejection; got ${result}: ${output}${error}")
endif()
