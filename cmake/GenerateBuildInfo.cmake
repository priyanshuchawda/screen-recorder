function(cpp_escape out value)
    string(REPLACE "\\" "\\\\" escaped "${value}")
    string(REPLACE "\"" "\\\"" escaped "${escaped}")
    string(REPLACE "\r" " " escaped "${escaped}")
    string(REPLACE "\n" " " escaped "${escaped}")
    string(REPLACE ";" "," escaped "${escaped}")
    set(${out} "${escaped}" PARENT_SCOPE)
endfunction()

execute_process(
    COMMAND git rev-parse HEAD
    WORKING_DIRECTORY "${SOURCE_DIR}"
    OUTPUT_VARIABLE commit
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE git_result
    ERROR_QUIET)
if(NOT git_result EQUAL 0 OR NOT commit)
    set(commit "unknown")
endif()

execute_process(
    COMMAND git status --porcelain --untracked-files=normal
    WORKING_DIRECTORY "${SOURCE_DIR}"
    OUTPUT_VARIABLE changes
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE status_result
    ERROR_QUIET)
if(status_result EQUAL 0)
    if(changes)
        set(tree_state "dirty")
    else()
        set(tree_state "clean")
    endif()
else()
    set(tree_state "unavailable")
endif()

cpp_escape(commit_escaped "${commit}")
cpp_escape(tree_escaped "${tree_state}")
cpp_escape(compiler_escaped "${COMPILER_ID} ${COMPILER_VERSION}")
set(compiler_token "${COMPILER_ID}_${COMPILER_VERSION}")
cpp_escape(compiler_token_escaped "${compiler_token}")
cpp_escape(sdk_escaped "${WINDOWS_SDK}")
cpp_escape(arch_escaped "${TARGET_ARCH}")
cpp_escape(config_escaped "${BUILD_CONFIG}")
set(flags_single_token "${BUILD_FLAGS}")
string(REPLACE "%" "%25" flags_single_token "${flags_single_token}")
string(REPLACE " " "%20" flags_single_token "${flags_single_token}")
string(REPLACE "|" "%7C" flags_single_token "${flags_single_token}")
cpp_escape(flags_escaped "${flags_single_token}")

set(contents "#pragma once\n#define SR_BUILD_COMMIT L\"${commit_escaped}\"\n#define SR_BUILD_TREE_STATE L\"${tree_escaped}\"\n#define SR_BUILD_COMPILER L\"${compiler_escaped}\"\n#define SR_BUILD_COMPILER_TOKEN L\"${compiler_token_escaped}\"\n#define SR_WINDOWS_SDK L\"${sdk_escaped}\"\n#define SR_BUILD_ARCH L\"${arch_escaped}\"\n#define SR_BUILD_CONFIGURATION L\"${config_escaped}\"\n#define SR_BUILD_FLAGS L\"${flags_escaped}\"\n")
get_filename_component(output_directory "${OUTPUT_FILE}" DIRECTORY)
file(MAKE_DIRECTORY "${output_directory}")
set(write_file TRUE)
if(EXISTS "${OUTPUT_FILE}")
    file(READ "${OUTPUT_FILE}" previous)
    if(previous STREQUAL contents)
        set(write_file FALSE)
    endif()
endif()
if(write_file)
    file(WRITE "${OUTPUT_FILE}" "${contents}")
endif()
