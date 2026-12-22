# SDL's independent libc probes use the ORIGINAL CMake check modules in bounded
# parallel configure workers. Never guess feature values or replace probe source.
include_guard(GLOBAL)
include(CheckIncludeFile)
include(CheckSymbolExists)
get_filename_component(_X360N_PROBE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

# Every shared SDK generation starts from an empty CMake cache, so SDL repeated
# about 170 compile checks that can only change with the inputs hashed below.
# X360N_PROBE_CACHE (a directory; unset disables this) keeps their results.
# CMake cannot tell "missing" from a check that failed for a passing reason, so a
# negative result is reused only after two separate runs agreed on it.
function(x360n_probe_cache_open)
    set(_inputs "schema 1\n")
    foreach(_variable CMAKE_VERSION CMAKE_GENERATOR CMAKE_SYSTEM_NAME CMAKE_SYSTEM_VERSION CMAKE_SYSTEM_PROCESSOR
            CMAKE_SIZEOF_VOID_P CMAKE_C_COMPILER CMAKE_C_COMPILER_ARG1 CMAKE_C_COMPILER_ID CMAKE_C_COMPILER_VERSION
            CMAKE_C_COMPILER_TARGET CMAKE_C_COMPILER_EXTERNAL_TOOLCHAIN CMAKE_LINKER CMAKE_BUILD_TYPE
            CMAKE_C_FLAGS CMAKE_C_FLAGS_DEBUG CMAKE_C_FLAGS_RELEASE CMAKE_C_FLAGS_RELWITHDEBINFO CMAKE_C_FLAGS_MINSIZEREL
            CMAKE_EXE_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS_DEBUG CMAKE_EXE_LINKER_FLAGS_RELEASE
            CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO CMAKE_EXE_LINKER_FLAGS_MINSIZEREL CMAKE_C_STANDARD_LIBRARIES
            CMAKE_C_STANDARD CMAKE_C_STANDARD_REQUIRED CMAKE_C_EXTENSIONS CMAKE_MSVC_RUNTIME_LIBRARY
            CMAKE_POSITION_INDEPENDENT_CODE CMAKE_TRY_COMPILE_CONFIGURATION CMAKE_TRY_COMPILE_TARGET_TYPE
            CMAKE_REQUIRED_FLAGS CMAKE_REQUIRED_DEFINITIONS CMAKE_REQUIRED_INCLUDES CMAKE_REQUIRED_LIBRARIES
            CMAKE_REQUIRED_LINK_OPTIONS CMAKE_REQUIRED_LINK_DIRECTORIES)
        string(APPEND _inputs "${_variable}=${${_variable}}\n")
    endforeach()
    # The Windows SDK and CRT are the versioned directories named here.
    foreach(_variable INCLUDE LIB LIBPATH CL _CL_ LINK _LINK_ CPATH C_INCLUDE_PATH CCC_OVERRIDE_OPTIONS)
        string(APPEND _inputs "env ${_variable}=$ENV{${_variable}}\n")
    endforeach()
    get_cmake_property(_before CACHE_VARIABLES)
    list(SORT _before)
    foreach(_variable IN LISTS _before)
        if(_variable MATCHES "^(SDL|BUILD_SHARED_LIBS|LIBC_|HAVE_)")
            string(APPEND _inputs "cache ${_variable}=$CACHE{${_variable}}\n")
        endif()
    endforeach()
    file(GLOB_RECURSE _files "${CMAKE_CURRENT_SOURCE_DIR}/cmake/*" "${CMAKE_CURRENT_SOURCE_DIR}/include/*")
    list(APPEND _files "${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt" "${CMAKE_C_COMPILER}" "${CMAKE_LINKER}"
        "${CMAKE_CURRENT_FUNCTION_LIST_FILE}" "${_X360N_PROBE_ROOT}/scripts/build/parallel-probes.ps1"
        "${_X360N_PROBE_ROOT}/cmake/build/probes/CMakeLists.txt")
    list(SORT _files)
    foreach(_file IN LISTS _files)
        if(EXISTS "${_file}" AND NOT IS_DIRECTORY "${_file}")
            file(SHA256 "${_file}" _hash)
            string(APPEND _inputs "file ${_file}=${_hash}\n")
        endif()
    endforeach()
    # Each generation has its own directory, which project() also caches as SDL3_BINARY_DIR.
    string(REPLACE "${CMAKE_BINARY_DIR}" "<build>" _inputs "${_inputs}")
    string(SHA256 _key "${_inputs}")
    set(_store "${X360N_PROBE_CACHE}/${_key}.txt")
    set(_negative "")
    set(_reused 0)
    if(EXISTS "${_store}")
        # Read as data: include() would make the file an input of the generated build.
        file(READ "${_store}" _text)
        string(LENGTH "${_text}" _length)
        if(_length GREATER 72) # "sha256 ", 64 digits, newline, then the results
            string(SUBSTRING "${_text}" 7 64 _expected)
            string(SUBSTRING "${_text}" 72 -1 _body)
            string(SHA256 _actual "${_body}")
            if(_actual STREQUAL _expected)
                string(REGEX REPLACE "\n$" "" _body "${_body}")
                string(REPLACE "\n" ";" _body "${_body}")
                foreach(_line IN LISTS _body)
                    string(REGEX MATCH "^([A-Za-z0-9_]+) (.+)$" _line "${_line}")
                    set(_name "${CMAKE_MATCH_1}")
                    set(_state "${CMAKE_MATCH_2}")
                    if(_state STREQUAL "no 1")
                        list(APPEND _negative "${_name}")
                    elseif(NOT DEFINED ${_name})
                        if(_state STREQUAL "yes")
                            set(${_name} 1 CACHE INTERNAL "Kept SDL check")
                        else()
                            set(${_name} "" CACHE INTERNAL "Kept SDL check")
                        endif()
                        math(EXPR _reused "${_reused}+1")
                    endif()
                endforeach()
            endif()
        endif()
    endif()
    message(STATUS "x360n: reused ${_reused} SDL check results")
    set_property(GLOBAL PROPERTY X360N_PROBE_STORE "${_store}")
    set_property(GLOBAL PROPERTY X360N_PROBE_BEFORE "${_before}")
    set_property(GLOBAL PROPERTY X360N_PROBE_NEGATIVE "${_negative}")
endfunction()

function(x360n_probe_cache_close)
    get_property(_store GLOBAL PROPERTY X360N_PROBE_STORE)
    get_property(_before GLOBAL PROPERTY X360N_PROBE_BEFORE)
    get_property(_negative GLOBAL PROPERTY X360N_PROBE_NEGATIVE)
    get_cmake_property(_variables CACHE_VARIABLES)
    list(REMOVE_ITEM _variables ${_before})
    list(SORT _variables)
    set(_body "")
    foreach(_name IN LISTS _variables)
        get_property(_help CACHE "${_name}" PROPERTY HELPSTRING)
        # Only results that the CMake check modules publish; nothing else SDL caches.
        if(NOT _help MATCHES "^(Kept SDL check$|Original CMake libc probe$|Test |Have (symbol|include|includes|function|library) )")
            continue()
        endif()
        if("$CACHE{${_name}}" STREQUAL "1")
            string(APPEND _body "${_name} yes\n")
        elseif("$CACHE{${_name}}" STREQUAL "")
            if(_help STREQUAL "Kept SDL check" OR _name IN_LIST _negative)
                string(APPEND _body "${_name} no 2\n")
            else()
                string(APPEND _body "${_name} no 1\n")
            endif()
        endif()
    endforeach()
    if(_body)
        string(SHA256 _hash "${_body}")
        string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef _id)
        file(WRITE "${_store}.${_id}" "sha256 ${_hash}\n${_body}")
        file(RENAME "${_store}.${_id}" "${_store}")
    endif()
endfunction()

if(X360N_PROBE_CACHE)
    x360n_probe_cache_open()
    cmake_language(DEFER CALL x360n_probe_cache_close)
endif()

function(x360n_probe_batch kind names headers)
    set(_wanted "")
    foreach(_name IN LISTS names)
        string(TOUPPER "${_name}" _variable)
        string(REGEX REPLACE "[./]" "_" _variable "${_variable}")
        set(_variable "LIBC_HAS_${_variable}")
        if(NOT DEFINED ${_variable})
            list(APPEND _wanted "${_name}")
        endif()
    endforeach()
    if(NOT _wanted)
        return()
    endif()
    string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef _id)
    set(_directory "${CMAKE_BINARY_DIR}/CMakeFiles/x360n-probes-${kind}-${_id}")
    file(MAKE_DIRECTORY "${_directory}")
    set(_context "")
    foreach(_variable CMAKE_C_COMPILER CMAKE_C_COMPILER_ARG1 CMAKE_C_COMPILER_TARGET
            CMAKE_C_COMPILER_EXTERNAL_TOOLCHAIN CMAKE_MAKE_PROGRAM CMAKE_BUILD_TYPE
            CMAKE_C_FLAGS CMAKE_C_FLAGS_DEBUG CMAKE_C_FLAGS_RELEASE
            CMAKE_C_FLAGS_RELWITHDEBINFO CMAKE_C_FLAGS_MINSIZEREL
            CMAKE_EXE_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS_DEBUG CMAKE_EXE_LINKER_FLAGS_RELEASE
            CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO CMAKE_EXE_LINKER_FLAGS_MINSIZEREL
            CMAKE_C_STANDARD CMAKE_C_STANDARD_REQUIRED CMAKE_C_EXTENSIONS
            CMAKE_MSVC_RUNTIME_LIBRARY CMAKE_POSITION_INDEPENDENT_CODE
            CMAKE_TRY_COMPILE_CONFIGURATION CMAKE_TRY_COMPILE_TARGET_TYPE
            CMAKE_REQUIRED_FLAGS CMAKE_REQUIRED_DEFINITIONS CMAKE_REQUIRED_INCLUDES
            CMAKE_REQUIRED_LIBRARIES CMAKE_REQUIRED_LINK_OPTIONS CMAKE_REQUIRED_LINK_DIRECTORIES)
        if(DEFINED ${_variable})
            if("${${_variable}}" MATCHES "\\]==\\]")
                message(FATAL_ERROR "Unsupported bracket delimiter in probe context ${_variable}")
            endif()
            string(APPEND _context "set(${_variable} [==[${${_variable}}]==] CACHE STRING \"Inherited native probe context\" FORCE)\n")
        endif()
    endforeach()
    file(WRITE "${_directory}/context.cmake" "${_context}set(PROBE_KIND ${kind})\nset(PROBE_NAMES [==[${_wanted}]==])\nset(PROBE_HEADERS [==[${headers}]==])\n")
    message(STATUS "x360n: checking independent libc ${kind} in parallel (original CMake probes)")
    execute_process(COMMAND powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass
        -File "${_X360N_PROBE_ROOT}/scripts/build/parallel-probes.ps1"
        -CMake "${CMAKE_COMMAND}" -Source "${_X360N_PROBE_ROOT}/cmake/build/probes"
        -Directory "${_directory}" RESULT_VARIABLE _result TIMEOUT 660)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "Parallel libc probe failed (${_result}); evidence preserved in ${_directory}")
    endif()
    include("${_directory}/results.cmake")
endfunction()

macro(check_include_file header variable)
    if(CMAKE_CURRENT_SOURCE_DIR STREQUAL "${REXSDK_DIR}/thirdparty/sdl3" AND
       DEFINED headers_to_check AND "${header}" IN_LIST headers_to_check AND NOT _X360N_HEADER_BATCH_DONE)
        set(_X360N_HEADER_BATCH_DONE TRUE)
        x360n_probe_batch(headers "${headers_to_check}" "")
    endif()
    _check_include_file("${header}" "${variable}" ${ARGN})
endmacro()

macro(check_symbol_exists symbol headers variable)
    if(CMAKE_CURRENT_SOURCE_DIR STREQUAL "${REXSDK_DIR}/thirdparty/sdl3" AND
       DEFINED symbols_to_check AND "${symbol}" IN_LIST symbols_to_check AND NOT _X360N_SYMBOL_BATCH_DONE)
        set(_X360N_SYMBOL_BATCH_DONE TRUE)
        x360n_probe_batch(symbols "${symbols_to_check}" "${headers}")
    endif()
    _check_symbol_exists("${symbol}" "${headers}" "${variable}")
endmacro()
