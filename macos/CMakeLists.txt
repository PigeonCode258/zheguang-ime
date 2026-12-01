# SPDX-FileCopyrightText: 2026 7yunluo
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.20)

set(ZG_VERSION_NAME "0.5.3")
set(ZG_VERSION_CODE "1")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/version.properties")
  file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/version.properties" _zg_ver_lines)
  foreach(_line ${_zg_ver_lines})
    if(_line MATCHES "^versionName=(.+)$")
      string(STRIP "${CMAKE_MATCH_1}" ZG_VERSION_NAME)
    elseif(_line MATCHES "^versionCode=(.+)$")
      string(STRIP "${CMAKE_MATCH_1}" ZG_VERSION_CODE)
    endif()
  endforeach()
endif()

if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET OR CMAKE_OSX_DEPLOYMENT_TARGET STREQUAL "")
  set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS deployment target")
endif()

project(zheguang_macos VERSION ${ZG_VERSION_NAME} LANGUAGES CXX OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(ZG_BUILD_APP "构建 ZheGuang.app InputMethodKit 宿主" ON)
option(ZG_BUILD_TESTS "构建单元测试" ON)

set(_zg_default_deps "${CMAKE_CURRENT_SOURCE_DIR}/deps/${CMAKE_HOST_SYSTEM_PROCESSOR}")
if(NOT EXISTS "${_zg_default_deps}" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/deps/universal")
  set(_zg_default_deps "${CMAKE_CURRENT_SOURCE_DIR}/deps/universal")
endif()
set(ZG_DEPS_DIR "${_zg_default_deps}" CACHE PATH "Static macOS dependency prefix")

set(ZG_LINUX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../linux")
set(ZG_WINDOWS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../windows")

find_package(ZLIB REQUIRED)
find_path(RIME_INCLUDE_DIR NAMES rime_api.h PATHS "${ZG_DEPS_DIR}/include" NO_DEFAULT_PATH REQUIRED)
find_library(RIME_LIBRARY NAMES librime rime PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
find_library(GLOG_LIBRARY NAMES libglog glog PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
find_library(LEVELDB_LIBRARY NAMES libleveldb leveldb PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
find_library(SNAPPY_LIBRARY NAMES libsnappy snappy PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
find_library(MARISA_LIBRARY NAMES libmarisa marisa PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
find_library(OPENCC_LIBRARY NAMES libopencc opencc PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
find_library(YAML_CPP_LIBRARY NAMES libyaml-cpp yaml-cpp PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)

# 纯核心逻辑（C++20，不依赖平台 UI）
file(GLOB ZG_CORE_SOURCES CONFIGURE_DEPENDS
  "${ZG_LINUX_DIR}/src/core/*.cpp"
)
add_library(zg_core STATIC ${ZG_CORE_SOURCES})
target_include_directories(zg_core PUBLIC "${ZG_LINUX_DIR}/src")
target_compile_options(zg_core PRIVATE -Wall -Wextra)
target_link_libraries(zg_core PUBLIC ZLIB::ZLIB)

# Rime 引擎封装（静态链接 librime + librime-octagram）
add_library(zg_engine STATIC
  "${ZG_LINUX_DIR}/src/engine/rime_engine.cpp"
)
target_include_directories(zg_engine PUBLIC
  "${ZG_LINUX_DIR}/src"
  "${RIME_INCLUDE_DIR}"
)
target_compile_definitions(zg_engine PUBLIC ZG_RIME_STATIC_OCTAGRAM)
target_compile_options(zg_engine PRIVATE -Wall -Wextra)
target_link_libraries(zg_engine PUBLIC
  zg_core
  "${RIME_LIBRARY}"
  "${GLOG_LIBRARY}"
  "${LEVELDB_LIBRARY}"
  "${SNAPPY_LIBRARY}"
  "${MARISA_LIBRARY}"
  "${OPENCC_LIBRARY}"
  "${YAML_CPP_LIBRARY}"
  ZLIB::ZLIB
  "-framework CoreFoundation"
)

# 跨平台皮肤 Token（与 Windows 共用同一份实现）
add_library(zg_skin_tokens STATIC
  "${ZG_WINDOWS_DIR}/common/skin_tokens.cpp"
)
target_include_directories(zg_skin_tokens PUBLIC "${ZG_WINDOWS_DIR}/common")
target_compile_options(zg_skin_tokens PRIVATE -Wall -Wextra)

# 可移植桌面服务核心（多会话状态机、皮肤解析、候选框布局、快捷键翻译）
add_library(zg_mac_server STATIC
  "${ZG_WINDOWS_DIR}/common/ipc_protocol.cpp"
  "${ZG_WINDOWS_DIR}/server/config_watcher.cpp"
  "${ZG_WINDOWS_DIR}/server/key_translator.cpp"
  "${ZG_WINDOWS_DIR}/server/session_manager.cpp"
  "${ZG_WINDOWS_DIR}/server/server_engine.cpp"
  "${ZG_WINDOWS_DIR}/server/skin_package.cpp"
  "${ZG_WINDOWS_DIR}/server/skin_settings.cpp"
  "${ZG_WINDOWS_DIR}/server/d2d_popup_layout.cpp"
)
target_include_directories(zg_mac_server PUBLIC
  "${ZG_WINDOWS_DIR}/server"
  "${ZG_WINDOWS_DIR}/common"
  "${ZG_LINUX_DIR}/src"
)
target_compile_options(zg_mac_server PRIVATE -Wall -Wextra)
target_link_libraries(zg_mac_server PUBLIC zg_engine zg_skin_tokens)

# 命令行调试与候选冒烟工具
add_executable(zheguang-cli
  "${ZG_LINUX_DIR}/src/app/cli_main.cpp"
)
target_link_libraries(zheguang-cli PRIVATE zg_engine)

if(ZG_BUILD_APP)
  configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/Resources/Info.plist.in"
    "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
    @ONLY
  )

  set(ZG_MAC_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/imk/main.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/imk/mac_caret_rect.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/imk/mac_key_map.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/imk/ZheGuangInputController.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/engine/mac_ime_bridge.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/popup/mac_image_cache.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/popup/mac_popup_window.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/popup/mac_status_bar.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sync/mac_sync_bridge.mm"
  )

  add_executable(ZheGuang MACOSX_BUNDLE ${ZG_MAC_SOURCES})
  set_target_properties(ZheGuang PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
    OUTPUT_NAME "ZheGuang"
  )
  target_include_directories(ZheGuang PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${ZG_WINDOWS_DIR}/server"
    "${ZG_WINDOWS_DIR}/common"
    "${ZG_LINUX_DIR}/src"
  )
  target_compile_options(ZheGuang PRIVATE -fobjc-arc -Wall -Wextra)
  target_link_libraries(ZheGuang PRIVATE
    zg_mac_server
    "-framework InputMethodKit"
    "-framework Cocoa"
    "-framework QuartzCore"
    "-framework CoreGraphics"
    "-framework CoreText"
    "-framework ImageIO"
    "-framework CoreFoundation"
    "-framework Carbon"
  )
endif()

if(ZG_BUILD_TESTS)
  enable_testing()
  file(GLOB ZG_TEST_SOURCES CONFIGURE_DEPENDS
    "${ZG_LINUX_DIR}/tests/test_*.cpp"
  )
  list(FILTER ZG_TEST_SOURCES EXCLUDE REGEX "test_config\\.cpp$")
  set(ZG_DATA_TESTS test_tables)
  foreach(test_source ${ZG_TEST_SOURCES})
    get_filename_component(test_name ${test_source} NAME_WE)
    add_executable(${test_name} ${test_source})
    target_link_libraries(${test_name} PRIVATE zg_core)
    target_include_directories(${test_name} PRIVATE "${ZG_LINUX_DIR}/src/core")
    target_compile_options(${test_name} PRIVATE -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable)
    target_compile_definitions(${test_name} PRIVATE
      ZG_TEST_DIR="${ZG_LINUX_DIR}/tests"
      ZG_SYMBOL_NAMES="${CMAKE_CURRENT_SOURCE_DIR}/../core/src/main/resources/symbol_names.tsv"
      ZG_ASSETS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../engine-rime/src/main/assets/rime"
    )
    if(NOT test_name IN_LIST ZG_DATA_TESTS)
      add_test(NAME ${test_name} COMMAND ${test_name})
    endif()
  endforeach()

  set(ZG_DATA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../core/src/main/resources")
  set(ZG_ENGINE_DATA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../engine/src/main/resources")
  add_test(NAME test_tables_data COMMAND test_tables
    "${ZG_DATA_DIR}/han_t2s.tsv.gz"
    "${ZG_DATA_DIR}/han_s2t.tsv.gz"
    "${ZG_ENGINE_DATA_DIR}/rare_chars.tsv.gz"
    "${ZG_ENGINE_DATA_DIR}/common_chars.txt"
  )

  add_executable(test_skin_tokens
    "${ZG_WINDOWS_DIR}/tests/test_skin_tokens.cpp"
  )
  target_link_libraries(test_skin_tokens PRIVATE zg_skin_tokens)
  add_test(NAME test_skin_tokens COMMAND test_skin_tokens)

  add_executable(test_ipc_protocol
    "${ZG_WINDOWS_DIR}/tests/test_ipc_protocol.cpp"
  )
  target_include_directories(test_ipc_protocol PRIVATE "${ZG_WINDOWS_DIR}/common")
  target_link_libraries(test_ipc_protocol PRIVATE zg_mac_server)
  add_test(NAME test_ipc_protocol COMMAND test_ipc_protocol)

  add_executable(test_mac_sync_bridge
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mac_sync_bridge.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sync/mac_sync_bridge.mm"
  )
  target_include_directories(test_mac_sync_bridge PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${ZG_WINDOWS_DIR}/server"
    "${ZG_LINUX_DIR}/src"
  )
  target_compile_options(test_mac_sync_bridge PRIVATE -fobjc-arc -Wall -Wextra)
  target_link_libraries(test_mac_sync_bridge PRIVATE zg_core "-framework Cocoa")
  add_test(NAME test_mac_sync_bridge COMMAND test_mac_sync_bridge)

  add_executable(test_mac_caret_rect
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mac_caret_rect.mm"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/imk/mac_caret_rect.mm"
  )
  target_include_directories(test_mac_caret_rect PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
  )
  target_compile_options(test_mac_caret_rect PRIVATE -fobjc-arc -Wall -Wextra)
  target_link_libraries(test_mac_caret_rect PRIVATE "-framework Cocoa" "-framework InputMethodKit")
  add_test(NAME test_mac_caret_rect COMMAND test_mac_caret_rect)
endif()
