# Portable replacement for `git apply <patch> || true`: the `|| true` is a shell
# idiom, and on Windows FetchContent runs PATCH_COMMAND through cmd.exe, where
# `true` is not a command -- so the second populate (patch already applied,
# git apply exits non-zero) failed the whole configure.
#
# Usage: ${CMAKE_COMMAND} -DPATCH_FILE=<abs path to .patch> -P apply_git_patch.cmake
#
# --ignore-whitespace: the sources may have CRLF or LF line ends (an archive or a clone), the patches have LF.
#
# If the patch reverse-applies cleanly it is already in the tree: skip. A real
# apply failure is reported as a warning, never a fatal error (matching the old
# `|| true` behaviour unless -DPATCH_REQUIRED=1 -- the sol2 android patch is irrelevant on other targets).
if(NOT DEFINED PATCH_FILE)
    message(FATAL_ERROR "apply_git_patch.cmake needs -DPATCH_FILE=")
endif()
if(NOT EXISTS "${PATCH_FILE}")
    message(FATAL_ERROR "apply_git_patch.cmake: PATCH_FILE does not exist: ${PATCH_FILE}")
endif()
find_program(GIT_EXECUTABLE NAMES git git.cmd)
if(NOT GIT_EXECUTABLE)
    message(FATAL_ERROR "apply_git_patch.cmake: git not found, cannot apply ${PATCH_FILE}")
endif()
if(NOT DEFINED SOURCE_DIR)
    set(SOURCE_DIR "${CMAKE_CURRENT_BINARY_DIR}")   # cwd of the cmake -P invocation
endif()
# Sources from an archive have no .git of their own: git would find the enclosing checkout (.cmake-deps/ is inside it)
# and skip a `diff --git` patch as outside the work tree, with exit code 0. A GIT_DIR that is no repository makes
# git apply work on plain files. (GIT_CEILING_DIRECTORIES did not: MSYS2's git does not read D:/... paths in it.)
set(ENV{GIT_DIR} "${SOURCE_DIR}/no-git-repository")
# Z-DON: -DPATCH_MARKER=<text only the patch adds> -DPATCH_MARKER_FILE=<file in SOURCE_DIR>: already applied when it is
# there. The reverse check cannot tell once a later patch has changed the same lines (git apply is all or nothing).
function(has_patch_marker result)
    set(${result} FALSE PARENT_SCOPE)
    if(PATCH_MARKER AND EXISTS "${SOURCE_DIR}/${PATCH_MARKER_FILE}")
        file(READ "${SOURCE_DIR}/${PATCH_MARKER_FILE}" _patched_source)
        string(FIND "${_patched_source}" "${PATCH_MARKER}" _marker_at)
        if(NOT _marker_at EQUAL -1)
            set(${result} TRUE PARENT_SCOPE)
        endif()
    endif()
endfunction()
has_patch_marker(_applied)
if(_applied)
    return()
endif()
execute_process(COMMAND "${GIT_EXECUTABLE}" apply --reverse --check --ignore-whitespace "${PATCH_FILE}"
                WORKING_DIRECTORY "${SOURCE_DIR}"
                RESULT_VARIABLE _reversed OUTPUT_QUIET ERROR_QUIET)
if(_reversed EQUAL 0)
    return()   # already applied
endif()
execute_process(COMMAND "${GIT_EXECUTABLE}" apply --ignore-whitespace "${PATCH_FILE}"
                WORKING_DIRECTORY "${SOURCE_DIR}"
                RESULT_VARIABLE _res OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
if(NOT _res EQUAL 0)
    # Z-DON: -DPATCH_REQUIRED=1: a build without the patch is broken even when it compiles
    if(PATCH_REQUIRED)
        message(FATAL_ERROR "git apply ${PATCH_FILE} failed (result=${_res}): ${_out}${_err}")
    endif()
    message(WARNING "git apply ${PATCH_FILE} failed (ignored, result=${_res}): ${_out}${_err}")
endif()
if(PATCH_REQUIRED AND PATCH_MARKER)
    has_patch_marker(_applied)
    if(NOT _applied)
        message(FATAL_ERROR "${PATCH_FILE}: git apply reported success but \"${PATCH_MARKER}\" is not in ${PATCH_MARKER_FILE}")
    endif()
endif()
