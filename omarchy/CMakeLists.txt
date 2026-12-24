# Qi: Arc-inspired Chromium browser for Omarchy / Hyprland.
# Unified CEF 158 Chrome Runtime + WebUI Chrome.
# Run ./fetch-cef.sh first; it links third_party/cef to the pinned CEF build.
cmake_minimum_required(VERSION 3.21)
set(CMAKE_CONFIGURATION_TYPES Release CACHE STRING "" FORCE)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
project(qi CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT DEFINED PROJECT_ARCH)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    set(PROJECT_ARCH "arm64")
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "armv7l|armv7")
    set(PROJECT_ARCH "arm")
  endif()
endif()

set(CEF_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/cef")
if(NOT EXISTS "${CEF_ROOT}/cmake/FindCEF.cmake")
  message(FATAL_ERROR "CEF not found. Run ./fetch-cef.sh first.")
endif()
set(CMAKE_MODULE_PATH ${CMAKE_MODULE_PATH} "${CEF_ROOT}/cmake")
find_package(CEF REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(DBUS1 REQUIRED IMPORTED_TARGET dbus-1)

add_subdirectory(${CEF_LIBCEF_DLL_WRAPPER_PATH} libcef_dll_wrapper)

set(QI_CORE_SRCS
  core/main.cc
  core/app.cc
  core/paths.cc
  core/mini_json.cc
  core/acp.cc
  core/theme_parse.cc
  core/theme.cc
  core/config.cc
  core/profile_compat.cc
  core/profiles.cc
  core/safety.cc
  core/qi_features.cc
  core/permissions.cc
  core/shortcuts.cc
  core/workspace.cc
  core/chrome_data.cc
  core/blocker.cc
  core/net_preview_parse.cc
  core/net_preview.cc
  core/scheme.cc
  core/client.cc
  core/shell.cc
)

set(CEF_TARGET qi)
SET_CEF_TARGET_OUT_DIR()
ADD_LOGICAL_TARGET("libcef_lib" "${CEF_LIB_DEBUG}" "${CEF_LIB_RELEASE}")

# Process-local D-Bus keyring identity mapper for foreign Chrome/Brave roots.
# Linked directly ahead of libcef_lib (no LD_PRELOAD), versioned at LIBDBUS_1_3.
add_library(qi_keyring SHARED
  core/keyring_dbus.cc
)
target_compile_features(qi_keyring PRIVATE cxx_std_20)
target_compile_definitions(qi_keyring PRIVATE QI_KEYRING_INTERPOSER=1)
target_compile_options(qi_keyring PRIVATE -fno-exceptions -fno-rtti -fno-threadsafe-statics -fvisibility=hidden -Wall -Wextra)
target_include_directories(qi_keyring PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_link_libraries(qi_keyring PRIVATE PkgConfig::DBUS1 ${CMAKE_DL_LIBS})
set_target_properties(qi_keyring PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${CEF_TARGET_OUT_DIR}"
  BUILD_WITH_INSTALL_RPATH TRUE
  INSTALL_RPATH "$ORIGIN"
  LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/core/libqi_keyring.map"
)
target_link_options(qi_keyring PRIVATE
  "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/core/libqi_keyring.map"
  "-Wl,--as-needed,-z,relro,-z,now,-z,noexecstack"
)

add_executable(${CEF_TARGET} ${QI_CORE_SRCS})
SET_EXECUTABLE_TARGET_PROPERTIES(${CEF_TARGET})
target_compile_features(${CEF_TARGET} PRIVATE cxx_std_20)
target_include_directories(${CEF_TARGET} PRIVATE "${CEF_ROOT}" "${CMAKE_CURRENT_SOURCE_DIR}/core")
add_dependencies(${CEF_TARGET} libcef_dll_wrapper qi_keyring)
target_link_libraries(${CEF_TARGET}
  "-Wl,--push-state,--no-as-needed"
  qi_keyring
  "-Wl,--pop-state"
  libcef_lib
  libcef_dll_wrapper
  ${CEF_STANDARD_LIBS}
  SQLite3::SQLite3
  PkgConfig::DBUS1
)
set_target_properties(${CEF_TARGET} PROPERTIES
  INSTALL_RPATH "$ORIGIN"
  BUILD_WITH_INSTALL_RPATH TRUE
)

COPY_FILES("${CEF_TARGET}" "${CEF_BINARY_FILES}" "${CEF_BINARY_DIR}" "${CEF_TARGET_OUT_DIR}")
COPY_FILES("${CEF_TARGET}" "${CEF_RESOURCE_FILES}" "${CEF_RESOURCE_DIR}" "${CEF_TARGET_OUT_DIR}")

# Copy bundled WebUI assets beside the binary
add_custom_command(TARGET ${CEF_TARGET} POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E remove_directory "${CEF_TARGET_OUT_DIR}/ui"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/ui/dist" "${CEF_TARGET_OUT_DIR}/ui"
  COMMENT "Copying Qi WebUI assets to ${CEF_TARGET_OUT_DIR}/ui"
)

# Standalone unit test runner (does not require a display or CEF runtime)
add_executable(qi-tests
  core/tests/unit_tests.cc
  core/paths.cc
  core/mini_json.cc
  core/acp.cc
  core/qi_features.cc
  core/permissions.cc
  core/shortcuts.cc
  core/blocker.cc
  core/net_preview_parse.cc
  core/theme_parse.cc
  core/config.cc
  core/profile_compat.cc
  core/keyring_dbus.cc
  core/safety.cc
  core/workspace.cc
)
target_compile_features(qi-tests PRIVATE cxx_std_20)
target_compile_definitions(qi-tests PRIVATE QI_UNIT_TESTS=1)
target_include_directories(qi-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_link_libraries(qi-tests PRIVATE SQLite3::SQLite3 PkgConfig::DBUS1)
set_target_properties(qi-tests PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CEF_TARGET_OUT_DIR}"
)
