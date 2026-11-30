# We need different flags for linking whole libraries on different OSes.
# We need to be mindful to wrap each library with ${jank_link_whole_start} and ${jank_link_whole_end}.
# For example:
#   ${jank_link_whole_start} jank_common_lib ${jank_link_whole_end}
#   ${jank_link_whole_start} nanobench_lib ${jank_link_whole_end}
#
if(${CMAKE_SYSTEM_NAME} STREQUAL "Linux")
  set(jank_link_whole_start "-Wl,--whole-archive")
  set(jank_link_whole_end "-Wl,--no-whole-archive")
elseif(${CMAKE_SYSTEM_NAME} STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(jank_link_whole_start "-Wl,-force_load")
  set(jank_link_whole_end "")
elseif(${CMAKE_SYSTEM_NAME} STREQUAL "Windows")
  set(jank_link_whole_start "-Wl,--whole-archive")
  set(jank_link_whole_end "-Wl,--no-whole-archive")
else()
  message(FATAL_ERROR "Unsupported OS: " ${CMAKE_SYSTEM_NAME})
endif()

# iOS specific checks and deployment target
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  if(CMAKE_OSX_DEPLOYMENT_TARGET)
    set(jank_ios_min_version ${CMAKE_OSX_DEPLOYMENT_TARGET})
  else()
    execute_process(
      COMMAND xcrun --sdk "${CMAKE_OSX_SYSROOT}" --show-sdk-version
      OUTPUT_VARIABLE jank_ios_min_version
      OUTPUT_STRIP_TRAILING_WHITESPACE
      COMMAND_ERROR_IS_FATAL ANY
    )
    message(STATUS "CMAKE_OSX_DEPLOYMENT_TARGET is not set. Defaulting to the SDK's iOS version ${jank_ios_min_version}")
  endif()
  if(NOT jank_runtime_only)
    message(FATAL_ERROR
      "iOS doesn't allow jank's JIT, so only the static runtime can be built for it (pass -Djank_runtime_only=ON)")
  endif()
endif()

# set target triple
if(CMAKE_CXX_COMPILER_TARGET)
  set(jank_target_triple "${CMAKE_CXX_COMPILER_TARGET}")
elseif(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(jank_target_triple "arm64-apple-ios${jank_ios_min_version}")
  if(CMAKE_OSX_SYSROOT MATCHES "/iPhoneSimulator")
    string(APPEND jank_target_triple "-simulator")
  endif()
else()
  execute_process(
    COMMAND "${CMAKE_CXX_COMPILER}" -print-target-triple
    OUTPUT_VARIABLE jank_target_triple
    OUTPUT_STRIP_TRAILING_WHITESPACE
  )
endif()
