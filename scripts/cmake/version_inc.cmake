# Generates version.inc.h (identity for lib/corelibs' version.c), IMAGE_OUTPUT (the
# picobin version item, the picotool program version and build date, force-included into
# the SDK's crt0 and binary info) and IDENTITY, the same values as JSON for the artifact manifest.
# Runs from the version_inc target on every build, so it describes the tree that was
# compiled; the headers are rewritten only on a change. -D inputs: SOURCE_DIR, OUTPUT,
# IMAGE_OUTPUT, IDENTITY, CONFIG, FIRMWARE_TARGET, FIRMWARE_ORIGIN. CI overrides
# COMMIT_SHA, BRANCH_NAME and DIST_SUFFIX from the environment (scripts/get_env.py).
#
# Version: a clean tree with a tag X.Y.Z or X.Y.Z-rcN on HEAD is that tag; anything
# else is <branch>-<commit count>-g<commit>[-dirty]. DIST_SUFFIX replaces the string.
# A tag that only looks like a version (N.N.N...) fails the build, and so does a
# version-like DIST_SUFFIX that is not the version of the tag on HEAD.
# The version item packs MAJOR<<8|MINOR and PATCH<<8|STAGE, STAGE being N for -rcN and
# 0xFF for a release, so the bootrom orders them as semver does; untagged builds are 0/0.

foreach(_var SOURCE_DIR OUTPUT IMAGE_OUTPUT IDENTITY CONFIG FIRMWARE_TARGET FIRMWARE_ORIGIN)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "version_inc.cmake: -D${_var} is required")
    endif()
endforeach()

# Git in SOURCE_DIR; ${_out} stays empty on failure.
function(_git _out)
    execute_process(
        COMMAND git -C "${SOURCE_DIR}" ${ARGN}
        OUTPUT_VARIABLE _result
        RESULT_VARIABLE _status
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT _status EQUAL 0)
        set(_result "")
    endif()
    set(${_out} "${_result}" PARENT_SCOPE)
endfunction()

# Environment override, else git, else the fallback.
function(_pick _out _env _git_value _fallback)
    if(DEFINED ENV{${_env}} AND NOT "$ENV{${_env}}" STREQUAL "")
        set(${_out} "$ENV{${_env}}" PARENT_SCOPE)
    elseif(NOT "${_git_value}" STREQUAL "")
        set(${_out} "${_git_value}" PARENT_SCOPE)
    else()
        set(${_out} "${_fallback}" PARENT_SCOPE)
    endif()
endfunction()

_git(_commit rev-parse --short=8 HEAD)
_pick(GIT_COMMIT COMMIT_SHA "${_commit}" "unknown")

# The identity has to describe the tree that was compiled.
if(DEFINED ENV{COMMIT_SHA} AND NOT "$ENV{COMMIT_SHA}" STREQUAL "")
    _git(_head rev-parse HEAD)
    if(NOT "${_head}" STREQUAL "")
        string(LENGTH "$ENV{COMMIT_SHA}" _sha_length)
        string(SUBSTRING "${_head}" 0 ${_sha_length} _head_prefix)
        if(NOT "${_head_prefix}" STREQUAL "$ENV{COMMIT_SHA}")
            message(FATAL_ERROR "version_inc.cmake: HEAD ${_head} is not COMMIT_SHA $ENV{COMMIT_SHA}")
        endif()
    endif()
endif()

# Untracked scratch directories must not make a build dirty.
_git(_status status --porcelain --untracked-files=no)
if(_status)
    set(BUILD_DIRTY 1)
else()
    set(BUILD_DIRTY 0)
endif()

# The highest version tag on HEAD, should there be more than one.
set(_version_like "^[0-9]+\\.[0-9]+\\.[0-9]+")
set(_release_tag "")
set(_best -1)
_git(_tags tag --points-at HEAD)
string(REPLACE "\n" ";" _tags "${_tags}")
foreach(_candidate IN LISTS _tags)
    if(_candidate MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)(-rc([1-9][0-9]*))?$")
        set(_candidate_rc "${CMAKE_MATCH_5}")
        if("${_candidate_rc}" STREQUAL "")
            set(_candidate_stage 255)
        else()
            set(_candidate_stage ${_candidate_rc})
        endif()
        math(EXPR _rank "((${CMAKE_MATCH_1} * 65536 + ${CMAKE_MATCH_2}) * 65536 + ${CMAKE_MATCH_3}) * 65536 + ${_candidate_stage}")
        if(_rank GREATER _best)
            set(_best ${_rank})
            set(_release_tag "${_candidate}")
            set(_major ${CMAKE_MATCH_1})
            set(_minor ${CMAKE_MATCH_2})
            set(_patch ${CMAKE_MATCH_3})
            set(_rc "${_candidate_rc}")
            set(_stage ${_candidate_stage})
        endif()
    elseif(_candidate MATCHES "${_version_like}")
        message(FATAL_ERROR "version_inc.cmake: tag ${_candidate} on HEAD is not X.Y.Z or X.Y.Z-rcN")
    endif()
endforeach()

if(NOT "${_release_tag}" STREQUAL "" AND NOT BUILD_DIRTY)
    if(_major GREATER 255 OR _minor GREATER 255 OR _patch GREATER 255 OR "${_rc}" GREATER 254
            OR (_major EQUAL 0 AND _minor EQUAL 0))
        message(FATAL_ERROR "version_inc.cmake: tag ${_release_tag} does not fit the version item "
            "(major, minor, patch 0-255, rc 1-254, not 0.0.x)")
    endif()
    set(_tagged_version "${_release_tag}")
    set(_version "${_release_tag}")
    math(EXPR IMAGE_VERSION_MAJOR "(${_major} << 8) | ${_minor}" OUTPUT_FORMAT HEXADECIMAL)
    math(EXPR IMAGE_VERSION_MINOR "(${_patch} << 8) | ${_stage}" OUTPUT_FORMAT HEXADECIMAL)
    # A release build is known by its tag, not by the detached HEAD a tag build checks out.
    set(_branch "${_release_tag}")
else()
    set(_tagged_version "")
    set(_version "")
    set(IMAGE_VERSION_MAJOR 0)
    set(IMAGE_VERSION_MINOR 0)
    _git(_branch rev-parse --abbrev-ref HEAD)
    if("${_branch}" STREQUAL "HEAD")
        set(_branch "")  # detached
    endif()
endif()
_pick(GIT_BRANCH BRANCH_NAME "${_branch}" "unknown")

if("${_version}" STREQUAL "")
    _git(_count rev-list --count HEAD)
    if("${_count}" STREQUAL "" OR "${GIT_COMMIT}" STREQUAL "unknown")
        set(_version "${GIT_BRANCH}")
    else()
        set(_version "${GIT_BRANCH}-${_count}-g${GIT_COMMIT}")
    endif()
    if(BUILD_DIRTY)
        string(APPEND _version "-dirty")
    endif()
endif()
_pick(VERSION DIST_SUFFIX "${_version}" "unknown")
# A release name on an untagged image: the bootrom would rank it below that release.
if("$ENV{DIST_SUFFIX}" MATCHES "${_version_like}" AND NOT "$ENV{DIST_SUFFIX}" STREQUAL "${_tagged_version}")
    message(FATAL_ERROR "version_inc.cmake: DIST_SUFFIX $ENV{DIST_SUFFIX} names a release, but the build "
        "is not that tag (no such tag on HEAD, or a modified tree)")
endif()

_git(_origin remote get-url origin)
# The URL as cloned, with or without the .git suffix.
string(REGEX REPLACE "\\.git$" "" _origin "${_origin}")
set(GIT_ORIGIN "${_origin}")
if(NOT GIT_ORIGIN)
    set(GIT_ORIGIN "unknown")
endif()

# The commit's own date: one commit, one set of bytes. A dirty tree keeps today's.
_git(_commit_date log -1 --format=%cs)
if(BUILD_DIRTY OR "${_commit_date}" STREQUAL "")
    string(TIMESTAMP BUILD_DATE "%Y-%m-%d")
else()
    set(BUILD_DATE "${_commit_date}")
endif()

# Values end up in C string literals
foreach(_var GIT_COMMIT GIT_BRANCH VERSION GIT_ORIGIN FIRMWARE_ORIGIN)
    string(REPLACE "\\" "\\\\" ${_var} "${${_var}}")
    string(REPLACE "\"" "\\\"" ${_var} "${${_var}}")
endforeach()

set(_content "\
/* Generated by scripts/cmake/version_inc.cmake at build time — do not edit. */
#pragma once

#define GIT_COMMIT      \"${GIT_COMMIT}\"
#define GIT_BRANCH      \"${GIT_BRANCH}\"
#define VERSION         \"${VERSION}\"
#define BUILD_DIRTY     ${BUILD_DIRTY}
#define GIT_ORIGIN      \"${GIT_ORIGIN}\"
#define BUILD_DATE      \"${BUILD_DATE}\"
#define TARGET          ${FIRMWARE_TARGET}
#define FIRMWARE_ORIGIN \"${FIRMWARE_ORIGIN}\"
")

# Copy only on a change, so the users recompile only when the metadata moved.
function(_write_if_changed _path _text)
    get_filename_component(_dir "${_path}" DIRECTORY)
    file(MAKE_DIRECTORY "${_dir}")
    file(WRITE "${_path}.tmp" "${_text}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_path}.tmp" "${_path}"
        RESULT_VARIABLE _copy_status)
    file(REMOVE "${_path}.tmp")
    if(NOT _copy_status EQUAL 0)
        message(FATAL_ERROR "version_inc.cmake: failed to write ${_path}")
    endif()
endfunction()

_write_if_changed("${OUTPUT}" "${_content}")
_write_if_changed("${IMAGE_OUTPUT}" "\
/* Generated by scripts/cmake/version_inc.cmake at build time — do not edit. */
#pragma once

#define PICO_CRT0_VERSION_MAJOR     ${IMAGE_VERSION_MAJOR}
#define PICO_CRT0_VERSION_MINOR     ${IMAGE_VERSION_MINOR}
#define PICO_PROGRAM_VERSION_STRING \"${VERSION}\"
#define PICO_PROGRAM_BUILD_DATE     \"${BUILD_DATE}\"
")

# The same values for the artifact manifest; the escaping above is valid JSON too.
if(BUILD_DIRTY)
    set(_dirty true)
else()
    set(_dirty false)
endif()
set(_json "{
  \"commit\": \"${GIT_COMMIT}\",
  \"branch\": \"${GIT_BRANCH}\",
  \"version\": \"${VERSION}\",
  \"config\": \"${CONFIG}\",
  \"dirty\": ${_dirty},
  \"date\": \"${BUILD_DATE}\"
}
")
get_filename_component(_json_dir "${IDENTITY}" DIRECTORY)
file(MAKE_DIRECTORY "${_json_dir}")
file(WRITE "${IDENTITY}" "${_json}")
