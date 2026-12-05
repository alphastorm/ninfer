# Include after Dependencies.cmake has resolved the CUDA toolkit and build type.
include_guard(GLOBAL)

set(ninfer_upstream_base "7475be956c7e6e59875a955f49117318944a9d96")
set(NINFER_BUILD_PROFILE "${NINFER_TARGET}" CACHE STRING "Deployment build profile identity")
set(NINFER_UPSTREAM_BASE_SHA "${ninfer_upstream_base}" CACHE STRING "Exact upstream base commit")
set(NINFER_PATCH_STACK_SHA "auto" CACHE STRING "Exact patch-stack commit or auto")
set(NINFER_SOURCE_DIRTY "auto" CACHE STRING "Source-dirty identity: auto or ON")
set_property(CACHE NINFER_SOURCE_DIRTY PROPERTY STRINGS auto ON)

if(NOT NINFER_UPSTREAM_BASE_SHA STREQUAL ninfer_upstream_base)
  message(FATAL_ERROR "NINFER_UPSTREAM_BASE_SHA must match this engine line: ${ninfer_upstream_base}")
endif()
if(NOT NINFER_BUILD_PROFILE MATCHES "^[A-Za-z0-9._-]+$")
  message(FATAL_ERROR "NINFER_BUILD_PROFILE must contain only release-safe characters")
endif()
string(LENGTH "${NINFER_BUILD_PROFILE}" profile_length)
if(profile_length GREATER 64)
  message(FATAL_ERROR "NINFER_BUILD_PROFILE must contain at most 64 characters")
endif()
if(NOT NINFER_SOURCE_DIRTY STREQUAL "auto" AND NOT NINFER_SOURCE_DIRTY STREQUAL "ON")
  message(FATAL_ERROR "NINFER_SOURCE_DIRTY must be auto or ON; clean state is verified")
endif()

set(NINFER_PATCH_STACK_SHA_RESOLVED "${NINFER_PATCH_STACK_SHA}")
# Missing Git metadata is not evidence of a clean source archive. The lifecycle
# builder materializes a detached Git tree so it uses the same verification path.
set(NINFER_SOURCE_DIRTY_BOOL 1)
find_package(Git QUIET)
if(Git_FOUND AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
  if(NINFER_PATCH_STACK_SHA STREQUAL "auto")
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${PROJECT_SOURCE_DIR}" rev-parse HEAD
      OUTPUT_VARIABLE NINFER_PATCH_STACK_SHA_RESOLVED
      OUTPUT_STRIP_TRAILING_WHITESPACE
      COMMAND_ERROR_IS_FATAL ANY)
  endif()
  if(NINFER_SOURCE_DIRTY STREQUAL "auto")
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${PROJECT_SOURCE_DIR}"
              status --porcelain --untracked-files=all
      OUTPUT_VARIABLE git_status
      OUTPUT_STRIP_TRAILING_WHITESPACE
      COMMAND_ERROR_IS_FATAL ANY)
    if(git_status STREQUAL "")
      set(NINFER_SOURCE_DIRTY_BOOL 0)
    endif()
  endif()
elseif(NINFER_PATCH_STACK_SHA STREQUAL "auto")
  set(NINFER_PATCH_STACK_SHA_RESOLVED "unknown")
endif()

if(NOT NINFER_PATCH_STACK_SHA_RESOLVED STREQUAL "unknown")
  string(LENGTH "${NINFER_PATCH_STACK_SHA_RESOLVED}" sha_length)
  if(NOT NINFER_PATCH_STACK_SHA_RESOLVED MATCHES "^[0-9a-f]+$" OR NOT sha_length EQUAL 40)
    message(FATAL_ERROR "NINFER_PATCH_STACK_SHA must be a full lowercase Git SHA, unknown, or auto")
  endif()
endif()

configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/ninfer_build_info_config.h.in"
  "${PROJECT_BINARY_DIR}/generated/ninfer_build_info_config.h"
  @ONLY)

add_custom_target(ninfer_verify_build_source ALL
  COMMAND "${CMAKE_COMMAND}"
    "-DNINFER_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DNINFER_CONFIGURED_PATCH_STACK_SHA=${NINFER_PATCH_STACK_SHA_RESOLVED}"
    "-DNINFER_CONFIGURED_SOURCE_DIRTY=${NINFER_SOURCE_DIRTY_BOOL}"
    "-DNINFER_SOURCE_DIRTY_MODE=${NINFER_SOURCE_DIRTY}"
    "-DNINFER_GIT_EXECUTABLE=${GIT_EXECUTABLE}"
    -P "${PROJECT_SOURCE_DIR}/cmake/verify_build_source.cmake"
  COMMENT "Verifying NInfer build source identity"
  VERBATIM)
