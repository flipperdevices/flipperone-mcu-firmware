# Firmware target descriptor API, for targets/<name>/target.cmake.
#
# A descriptor is pure data: fw_base() and the source and include lists. fw_target_*
# paths are relative to the target directory and resolve along the inheritance chain,
# child first, so a file dropped into the child shadows the parent's. Include
# directories keep the declared order with the base first; sources end up sorted.

include_guard(GLOBAL)

set(FW_TARGETS_DIR "${CMAKE_CURRENT_LIST_DIR}")
get_filename_component(FW_ROOT_DIR "${FW_TARGETS_DIR}" DIRECTORY)

# Inherit from another target. Must come first: the base is loaded in place.
macro(fw_base _fw_name)
    if(NOT EXISTS "${FW_TARGETS_DIR}/${_fw_name}/target.cmake")
        _fw_available_targets(_fw_available)
        message(FATAL_ERROR
            "Unknown firmware target '${_fw_name}'. Available: ${_fw_available}")
    endif()

    if("${_fw_name}" IN_LIST FW_OVERLAY_NAMES)
        message(FATAL_ERROR
            "Cyclic target inheritance: ${FW_OVERLAY_NAMES} -> ${_fw_name}")
    endif()

    list(APPEND FW_OVERLAY_NAMES "${_fw_name}")
    list(APPEND FW_OVERLAY_DIRS "${FW_TARGETS_DIR}/${_fw_name}")
    include("${FW_TARGETS_DIR}/${_fw_name}/target.cmake")
endmacro()

# Sources shared by every target, repository-root globs.
macro(fw_sources)
    foreach(_fw_pattern ${ARGV})
        list(APPEND FW_SOURCE_ENTRIES "root:${_fw_pattern}")
    endforeach()
endmacro()

# Target-directory sources, resolved along the chain so the child's copy wins.
macro(fw_target_sources)
    foreach(_fw_pattern ${ARGV})
        list(APPEND FW_SOURCE_ENTRIES "target:${_fw_pattern}")
    endforeach()
endmacro()

# Drop shared sources, repository-root globs.
macro(fw_remove)
    foreach(_fw_pattern ${ARGV})
        list(APPEND FW_REMOVALS "${_fw_pattern}")
    endforeach()
endmacro()

# Drop inherited files outright; replacing one is shadowing.
macro(fw_target_remove)
    foreach(_fw_pattern ${ARGV})
        list(APPEND FW_TARGET_REMOVALS "${_fw_pattern}")
    endforeach()
endmacro()

# Include directories shared by every target, repository root.
macro(fw_includes)
    foreach(_fw_dir ${ARGV})
        list(APPEND FW_INCLUDE_ENTRIES "root:${_fw_dir}")
    endforeach()
endmacro()

# Target-directory include directories, child first.
macro(fw_target_includes)
    foreach(_fw_dir ${ARGV})
        list(APPEND FW_INCLUDE_ENTRIES "target:${_fw_dir}")
    endforeach()
endmacro()

# Load a descriptor and everything it is based on.
macro(fw_load _fw_target)
    set(FW_OVERLAY_NAMES "")
    set(FW_OVERLAY_DIRS "")
    set(FW_SOURCE_ENTRIES "")
    set(FW_INCLUDE_ENTRIES "")
    set(FW_REMOVALS "")
    set(FW_TARGET_REMOVALS "")
    fw_base("${_fw_target}")
endmacro()

# Fill FW_SOURCES and FW_INCLUDES.
function(fw_resolve)
    set(_sources "")
    set(_taken "")

    foreach(_entry IN LISTS FW_SOURCE_ENTRIES)
        if(_entry MATCHES "^target:(.+)$")
            set(_pattern "${CMAKE_MATCH_1}")
            foreach(_dir IN LISTS FW_OVERLAY_DIRS)
                file(GLOB_RECURSE _hits
                    RELATIVE "${_dir}" CONFIGURE_DEPENDS "${_dir}/${_pattern}")
                foreach(_rel IN LISTS _hits)
                    # First directory to provide a path wins; the child goes first.
                    if(NOT "${_rel}" IN_LIST _taken)
                        list(APPEND _taken "${_rel}")
                        list(APPEND _sources "${_dir}/${_rel}")
                    endif()
                endforeach()
            endforeach()
        elseif(_entry MATCHES "^root:(.+)$")
            file(GLOB_RECURSE _hits
                CONFIGURE_DEPENDS "${FW_ROOT_DIR}/${CMAKE_MATCH_1}")
            list(APPEND _sources ${_hits})
        endif()
    endforeach()

    foreach(_pattern IN LISTS FW_TARGET_REMOVALS)
        set(_prefixed "")
        foreach(_dir IN LISTS FW_OVERLAY_DIRS)
            list(APPEND _prefixed "${_dir}/${_pattern}")
        endforeach()
        _fw_remove_matching(_sources "${_prefixed}" "fw_target_remove(${_pattern})")
    endforeach()

    foreach(_pattern IN LISTS FW_REMOVALS)
        _fw_remove_matching(_sources "${FW_ROOT_DIR}/${_pattern}"
            "fw_remove(${_pattern})")
    endforeach()

    # file(GLOB) sorts and deduplicates: do the same, so the pattern order does not matter.
    list(SORT _sources)
    list(REMOVE_DUPLICATES _sources)

    set(_includes "")
    foreach(_entry IN LISTS FW_INCLUDE_ENTRIES)
        if(_entry MATCHES "^target:(.+)$")
            set(_rel "${CMAKE_MATCH_1}")
            foreach(_dir IN LISTS FW_OVERLAY_DIRS)
                if(IS_DIRECTORY "${_dir}/${_rel}")
                    list(APPEND _includes "${_dir}/${_rel}")
                endif()
            endforeach()
        elseif(_entry MATCHES "^root:(.+)$")
            list(APPEND _includes "${FW_ROOT_DIR}/${CMAKE_MATCH_1}")
        endif()
    endforeach()

    set(FW_SOURCES "${_sources}" PARENT_SCOPE)
    set(FW_INCLUDES "${_includes}" PARENT_SCOPE)
endfunction()

# Find a file along the chain, child first: the per-target files the top-level
# CMakeLists names, such as linker_symbols.ld.
function(fw_find_file _rel _out)
    foreach(_dir IN LISTS FW_OVERLAY_DIRS)
        if(EXISTS "${_dir}/${_rel}")
            set(${_out} "${_dir}/${_rel}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    message(FATAL_ERROR
        "'${_rel}' not found in any of the target directories: ${FW_OVERLAY_DIRS}")
endfunction()


function(_fw_available_targets _out)
    file(GLOB _descriptors "${FW_TARGETS_DIR}/*/target.cmake")
    set(_names "")
    foreach(_descriptor IN LISTS _descriptors)
        get_filename_component(_dir "${_descriptor}" DIRECTORY)
        get_filename_component(_name "${_dir}" NAME)
        list(APPEND _names "${_name}")
    endforeach()
    set(${_out} "${_names}" PARENT_SCOPE)
endfunction()

# Drop the list entries matching _globs; matching nothing is an error, a stale pattern.
function(_fw_remove_matching _list_var _globs _context)
    set(_kept "")
    set(_matched FALSE)

    foreach(_path IN LISTS ${_list_var})
        set(_hit FALSE)
        foreach(_glob IN LISTS _globs)
            _fw_glob_to_regex("${_glob}" _regex)
            if(_path MATCHES "${_regex}")
                set(_hit TRUE)
                break()
            endif()
        endforeach()
        if(_hit)
            set(_matched TRUE)
        else()
            list(APPEND _kept "${_path}")
        endif()
    endforeach()

    if(NOT _matched)
        message(FATAL_ERROR "${_context} matched no sources")
    endif()

    set(${_list_var} "${_kept}" PARENT_SCOPE)
endfunction()

# '*' spans directory separators, as in the recursive glob above.
function(_fw_glob_to_regex _glob _out)
    string(REGEX REPLACE "([.+^$()])" "\\\\\\1" _regex "${_glob}")
    string(REPLACE "?" "." _regex "${_regex}")
    string(REPLACE "*" ".*" _regex "${_regex}")
    set(${_out} "^${_regex}$" PARENT_SCOPE)
endfunction()
