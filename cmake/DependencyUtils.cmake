# Helpers for cache-friendly FetchContent dependency management.

include_guard(GLOBAL)

# If source_dir already contains a git checkout at the pinned commit, tell
# FetchContent to use it directly (FETCHCONTENT_SOURCE_DIR_<NAME>), skipping
# download/clone even when configuring a brand-new build directory.
function(neodesk_try_use_cached_git_source fetch_name source_dir commit)
  if(EXISTS "${source_dir}/.git")
    find_package(Git QUIET)
    if(GIT_FOUND)
      execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${source_dir}" rev-parse HEAD
        OUTPUT_VARIABLE _head
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _rc
        ERROR_QUIET
      )
      if(_rc EQUAL 0 AND _head STREQUAL commit)
        string(TOUPPER "${fetch_name}" _upper)
        set(FETCHCONTENT_SOURCE_DIR_${_upper} "${source_dir}" CACHE PATH "" FORCE)
        message(STATUS "Using cached ${fetch_name} source: ${source_dir}")
      endif()
    endif()
  endif()
endfunction()
