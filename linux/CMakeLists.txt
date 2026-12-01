# SPDX-FileCopyrightText: 2026 7yunluo
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.20)
project(zheguang VERSION 0.5.3 LANGUAGES CXX)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

add_compile_options(-Wall -Wextra)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(ZG_BUILD_ADDON "构建 fcitx5 输入法插件" ON)
option(ZG_BUILD_TESTS "构建单元测试" ON)

find_package(PkgConfig REQUIRED)
find_package(ZLIB REQUIRED)
pkg_check_modules(RIME REQUIRED IMPORTED_TARGET rime)

# 引擎与智能输入逻辑：不依赖 fcitx5，命令行与插件共用
file(GLOB ZG_CORE_SOURCES CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/engine/*.cpp)
list(FILTER ZG_CORE_SOURCES EXCLUDE REGEX "(^|/)\\._")
add_library(zg_core STATIC ${ZG_CORE_SOURCES})
target_include_directories(zg_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(zg_core PUBLIC PkgConfig::RIME ZLIB::ZLIB)

add_executable(zheguang-cli src/app/cli_main.cpp)
target_link_libraries(zheguang-cli PRIVATE zg_core PkgConfig::RIME)

if(ZG_BUILD_TESTS)
  enable_testing()
  file(GLOB ZG_TEST_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_*.cpp)
  list(FILTER ZG_TEST_SOURCES EXCLUDE REGEX "(^|/)\\._")
  # test_tables 需要真数据文件，单独加参数跑
  set(ZG_DATA_TESTS test_tables)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(FCITX5CONFIG QUIET IMPORTED_TARGET Fcitx5Config)
  foreach(test_source ${ZG_TEST_SOURCES})
    get_filename_component(test_name ${test_source} NAME_WE)
    add_executable(${test_name} ${test_source})
    target_link_libraries(${test_name} PRIVATE zg_core)
    target_include_directories(${test_name} PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src/core)
    # 测试里的辅助函数不一定每个用例都用得上
    target_compile_options(${test_name} PRIVATE -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable)
    # 用例读的夹具与随包词库都在仓库里，用编译期宏把绝对路径带进去
    target_compile_definitions(${test_name} PRIVATE
      ZG_TEST_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests"
      ZG_SYMBOL_NAMES="${CMAKE_CURRENT_SOURCE_DIR}/../core/src/main/resources/symbol_names.tsv"
      ZG_ASSETS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../engine-rime/src/main/assets/rime")
    if(test_name STREQUAL "test_config")
      target_include_directories(${test_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
      if(FCITX5CONFIG_FOUND)
        target_link_libraries(${test_name} PRIVATE PkgConfig::FCITX5CONFIG)
      endif()
    endif()
    if(NOT test_name IN_LIST ZG_DATA_TESTS)
      add_test(NAME ${test_name} COMMAND ${test_name})
    endif()
  endforeach()
  # 需要真实数据文件的用例，数据来自仓库里的 Android 资源
  set(ZG_DATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../core/src/main/resources)
  set(ZG_ENGINE_DATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../engine/src/main/resources)
  add_test(NAME test_tables_data COMMAND test_tables
    ${ZG_DATA_DIR}/han_t2s.tsv.gz ${ZG_DATA_DIR}/han_s2t.tsv.gz
    ${ZG_ENGINE_DATA_DIR}/rare_chars.tsv.gz ${ZG_ENGINE_DATA_DIR}/common_chars.txt)
endif()

if(ZG_BUILD_ADDON)
  pkg_check_modules(FCITX5CORE REQUIRED IMPORTED_TARGET Fcitx5Core)
  pkg_check_modules(FCITX5MODULE REQUIRED IMPORTED_TARGET Fcitx5Module)
  add_library(zheguang MODULE src/app/addon.cpp)
  target_link_libraries(zheguang PRIVATE zg_core PkgConfig::FCITX5CORE PkgConfig::FCITX5MODULE)
  set_target_properties(zheguang PROPERTIES PREFIX "lib" OUTPUT_NAME "zheguang")
  configure_file(config/zheguang-addon.conf.in
                 ${CMAKE_CURRENT_BINARY_DIR}/zheguang.conf @ONLY)
  install(TARGETS zheguang DESTINATION ${CMAKE_INSTALL_LIBDIR}/fcitx5)
  install(FILES ${CMAKE_CURRENT_BINARY_DIR}/zheguang.conf
          DESTINATION ${CMAKE_INSTALL_DATADIR}/fcitx5/addon)
  install(FILES config/zheguang-im.conf
          DESTINATION ${CMAKE_INSTALL_DATADIR}/fcitx5/inputmethod)
  foreach(_zg_sz 16 22 24 32 48 64 128 256)
    set(_zg_icon_dir "${CMAKE_INSTALL_DATADIR}/icons/hicolor/${_zg_sz}x${_zg_sz}/apps")
    install(FILES "gui/icons/${_zg_sz}.png"
            DESTINATION "${_zg_icon_dir}"
            RENAME "org.fcitx.Fcitx5.fcitx-zheguang.png")
    install(CODE "file(CREATE_LINK \"org.fcitx.Fcitx5.fcitx-zheguang.png\" \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${_zg_icon_dir}/fcitx-zheguang.png\" SYMBOLIC)")
  endforeach()
endif()

install(TARGETS zheguang-cli DESTINATION ${CMAKE_INSTALL_BINDIR})
