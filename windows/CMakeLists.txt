# SPDX-FileCopyrightText: 2026 7yunluo
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.20)
cmake_policy(SET CMP0091 NEW)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

project(zheguang_windows VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(ZG_TSF_ONLY "Only build thin TSF DLL target (for x86 WOW64)" OFF)
option(ZG_BUILD_TESTS "Build Windows unit tests" ON)

set(ZG_DEPS_DIR "C:/deps" CACHE PATH "Static /MT dependency install prefix")
list(PREPEND CMAKE_PREFIX_PATH "${ZG_DEPS_DIR}")

set(ZG_LINUX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../linux")

function(zg_apply_msvc_flags target_name)
  if(MSVC)
    target_compile_options(${target_name} PRIVATE /std:c++20 /utf-8 /W4 /EHsc)
    target_compile_definitions(${target_name} PRIVATE
      NOMINMAX
      WIN32_LEAN_AND_MEAN
      _CRT_SECURE_NO_WARNINGS
      UNICODE
      _UNICODE
    )
  endif()
endfunction()

# Skin tokens library (OS-independent, used by server & tests; avoid /fp:fast)
add_library(zg_skin_tokens STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/common/skin_tokens.cpp
)
target_include_directories(zg_skin_tokens PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/common
)
zg_apply_msvc_flags(zg_skin_tokens)
if(MSVC)
  set_source_files_properties(
    ${CMAKE_CURRENT_SOURCE_DIR}/common/skin_tokens.cpp
    PROPERTIES COMPILE_OPTIONS "/fp:precise"
  )
endif()

# Common IPC protocol & Win32 Named Pipe / SDDL helpers (dual-arch: x64 & x86 TSF DLLs)
add_library(zg_common STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/common/ipc_protocol.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/common/ipc_win32.cpp
)
target_include_directories(zg_common PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/common
)
target_link_libraries(zg_common PUBLIC advapi32 user32 shell32 ole32)
zg_apply_msvc_flags(zg_common)

# Dual-arch COM TSF DLL (x64 ZheGuangTSF64.dll and x86 ZheGuangTSF32.dll)
add_subdirectory(tsf)

if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT ZG_TSF_ONLY)
  set(ZLIB_USE_STATIC_LIBS ON)
  find_package(ZLIB REQUIRED)

  find_path(RIME_INCLUDE_DIR NAMES rime_api.h PATHS "${ZG_DEPS_DIR}/include" NO_DEFAULT_PATH REQUIRED)
  find_library(RIME_LIBRARY NAMES librime rime PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(GLOG_LIBRARY NAMES glog PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(LEVELDB_LIBRARY NAMES leveldb PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(SNAPPY_LIBRARY NAMES snappy PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(MARISA_LIBRARY NAMES marisa PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(OPENCC_LIBRARY NAMES opencc PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(YAML_CPP_LIBRARY NAMES yaml-cpp PATHS "${ZG_DEPS_DIR}/lib" NO_DEFAULT_PATH REQUIRED)

  # Pure desktop core (no librime dependency -> all 14 shared tests run standalone)
  file(GLOB ZG_CORE_SOURCES CONFIGURE_DEPENDS
    "${ZG_LINUX_DIR}/src/core/*.cpp"
  )
  list(FILTER ZG_CORE_SOURCES EXCLUDE REGEX "(^|/)\\._")
  add_library(zg_core STATIC ${ZG_CORE_SOURCES})
  target_include_directories(zg_core PUBLIC "${ZG_LINUX_DIR}/src")
  target_link_libraries(zg_core PUBLIC ZLIB::ZLIB shell32 ole32)
  zg_apply_msvc_flags(zg_core)

  # Rime engine wrapper (links static /MT librime + librime-octagram + deps)
  add_library(zg_engine STATIC
    "${ZG_LINUX_DIR}/src/engine/rime_engine.cpp"
  )
  target_include_directories(zg_engine PUBLIC
    "${ZG_LINUX_DIR}/src"
    "${RIME_INCLUDE_DIR}"
  )
  target_compile_definitions(zg_engine PUBLIC
    ZG_RIME_STATIC_OCTAGRAM
    GLOG_STATIC_DEFINE
    GLOG_EXPORT=
    GLOG_NO_EXPORT=
    YAML_CPP_STATIC_DEFINE
    Opencc_BUILT_AS_STATIC
    BOOST_ALL_NO_LIB
  )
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
    dbghelp
  )
  zg_apply_msvc_flags(zg_engine)

  # CLI driver
  add_executable(zheguang-cli
    "${ZG_LINUX_DIR}/src/app/cli_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/cli/zheguang_cli.manifest"
  )
  target_link_libraries(zheguang-cli PRIVATE zg_engine shell32)
  zg_apply_msvc_flags(zheguang-cli)

  # Server core library (reused by ZheGuangServer.exe and server session unit tests)
  add_library(zg_server_core STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/server/config_watcher.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/key_translator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/session_manager.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/server_engine.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/pipe_server.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/tray_icon.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/autostart.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/animated_bitmap.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/skin_package.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/skin_settings.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/d2d_popup_layout.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/d2d_popup_window.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/d2d_status_bar.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/win32_sync_bridge.cpp"
  )
  target_include_directories(zg_server_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/server"
    "${CMAKE_CURRENT_SOURCE_DIR}/common"
    "${ZG_LINUX_DIR}/src"
  )
  target_link_libraries(zg_server_core PUBLIC
    zg_engine
    zg_common
    zg_skin_tokens
    user32
    shell32
    advapi32
    ole32
    shlwapi
    d2d1
    dwrite
    windowscodecs
    dwmapi
    uxtheme
    shcore
    gdi32
    imm32
  )
  zg_apply_msvc_flags(zg_server_core)

  # Out-of-proc IME daemon (WIN32 GUI subsystem, /MT static CRT)
  add_executable(ZheGuangServer WIN32
    "${CMAKE_CURRENT_SOURCE_DIR}/server/main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/ZheGuangServer.manifest"
    "${CMAKE_CURRENT_SOURCE_DIR}/server/ZheGuangServer.rc"
  )
  target_link_libraries(ZheGuangServer PRIVATE zg_server_core)
  zg_apply_msvc_flags(ZheGuangServer)

  find_program(ZG_CARGO_EXE NAMES cargo
    PATHS "$ENV{USERPROFILE}/.cargo/bin" "$ENV{CARGO_HOME}/bin" "$ENV{HOME}/.cargo/bin"
    REQUIRED
  )

  # Cross-platform Rust + Slint Settings GUI (ZheGuangSettings.exe, /MT static CRT)
  set(ZG_SETTINGS_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../desktop-settings-rs")
  set(ZG_SETTINGS_CARGO_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/settings/cargo-target")
  set(ZG_SETTINGS_CARGO_BIN "${ZG_SETTINGS_CARGO_TARGET_DIR}/release/zheguang-settings${CMAKE_EXECUTABLE_SUFFIX}")
  set(ZG_SETTINGS_OUT_BIN "${CMAKE_BINARY_DIR}/ZheGuangSettings${CMAKE_EXECUTABLE_SUFFIX}")
  add_custom_target(ZheGuangSettings ALL
    COMMAND "${ZG_CARGO_EXE}" build --release
      --manifest-path "${ZG_SETTINGS_SRC_DIR}/Cargo.toml"
      --target-dir "${ZG_SETTINGS_CARGO_TARGET_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${ZG_SETTINGS_CARGO_BIN}" "${ZG_SETTINGS_OUT_BIN}"
    WORKING_DIRECTORY "${ZG_SETTINGS_SRC_DIR}"
    COMMENT "Building Rust + Slint ZheGuangSettings"
    VERBATIM
  )

  # Standalone Rust Sync CLI (zheguang-sync.exe, /MT static CRT, zero JRE)
  set(ZG_SYNC_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../desktop-sync-rs")
  set(ZG_SYNC_CARGO_TARGET_DIR "${CMAKE_CURRENT_BINARY_DIR}/desktop-sync/cargo-target")
  set(ZG_SYNC_BIN_NAME "zheguang-sync${CMAKE_EXECUTABLE_SUFFIX}")
  set(ZG_SYNC_BUILT_BIN "${ZG_SYNC_CARGO_TARGET_DIR}/release/${ZG_SYNC_BIN_NAME}")
  set(ZG_SYNC_OUT_BIN "${CMAKE_BINARY_DIR}/${ZG_SYNC_BIN_NAME}")
  add_custom_target(zheguang-sync ALL
    COMMAND "${ZG_CARGO_EXE}" build --release
      --manifest-path "${ZG_SYNC_SRC_DIR}/Cargo.toml"
      --target-dir "${ZG_SYNC_CARGO_TARGET_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${ZG_SYNC_BUILT_BIN}" "${ZG_SYNC_OUT_BIN}"
    WORKING_DIRECTORY "${ZG_SYNC_SRC_DIR}"
    COMMENT "Building Rust zheguang-sync"
    VERBATIM
  )

  # Native Windows Installer & Uninstaller (ZheGuangSetupStub.exe, Uninstall.exe, /MT static CRT)
  add_subdirectory(installer)

  if(ZG_BUILD_TESTS)
    enable_testing()
    file(GLOB ZG_TEST_SOURCES CONFIGURE_DEPENDS
      "${ZG_LINUX_DIR}/tests/test_*.cpp"
    )
    list(FILTER ZG_TEST_SOURCES EXCLUDE REGEX "(^|/)\\._")
    list(FILTER ZG_TEST_SOURCES EXCLUDE REGEX "test_config\\.cpp$")
    set(ZG_DATA_TESTS test_tables)
    foreach(test_source ${ZG_TEST_SOURCES})
      get_filename_component(test_name ${test_source} NAME_WE)
      add_executable(${test_name} ${test_source})
      target_link_libraries(${test_name} PRIVATE zg_core shell32)
      target_include_directories(${test_name} PRIVATE
        "${ZG_LINUX_DIR}/src"
        "${ZG_LINUX_DIR}/src/core"
      )
      target_compile_definitions(${test_name} PRIVATE
        ZG_TEST_DIR="${ZG_LINUX_DIR}/tests"
        ZG_SYMBOL_NAMES="${CMAKE_CURRENT_SOURCE_DIR}/../core/src/main/resources/symbol_names.tsv"
        ZG_ASSETS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../engine-rime/src/main/assets/rime"
      )
      zg_apply_msvc_flags(${test_name})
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
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_skin_tokens.cpp"
    )
    target_link_libraries(test_skin_tokens PRIVATE zg_skin_tokens)
    zg_apply_msvc_flags(test_skin_tokens)
    add_test(NAME test_skin_tokens COMMAND test_skin_tokens)

    # M2 Test #16: IPC protocol & UTF-8 sanitizer
    add_executable(test_ipc_protocol
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ipc_protocol.cpp"
    )
    target_link_libraries(test_ipc_protocol PRIVATE zg_common)
    zg_apply_msvc_flags(test_ipc_protocol)
    add_test(NAME test_ipc_protocol COMMAND test_ipc_protocol)

    # M2 Test #17: Named Pipe + AppContainer + Fuzz
    add_executable(test_ipc_pipe
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ipc_pipe.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/server/pipe_server.cpp"
    )
    target_include_directories(test_ipc_pipe PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/server"
    )
    target_link_libraries(test_ipc_pipe PRIVATE zg_common userenv advapi32 user32)
    zg_apply_msvc_flags(test_ipc_pipe)
    add_test(NAME test_ipc_pipe COMMAND test_ipc_pipe)

    # M2 Test #18: ServerEngine session/hot-reload/fuzzy/literals/punct/stats
    find_program(ZG_PYTHON_EXE NAMES python python3
      PATHS "C:/Program Files/Python312" "C:/Program Files/Python311"
    )
    set(ZG_TEST_SHARED_DIR "${CMAKE_CURRENT_BINARY_DIR}/test_rime_shared")
    if(ZG_PYTHON_EXE)
      add_custom_command(
        OUTPUT "${ZG_TEST_SHARED_DIR}/default.yaml"
        COMMAND "${ZG_PYTHON_EXE}" "${ZG_LINUX_DIR}/tools/build_assets.py"
          --target-os windows --out "${ZG_TEST_SHARED_DIR}"
        DEPENDS "${ZG_LINUX_DIR}/tools/build_assets.py"
        COMMENT "Building desktop Rime assets for test_server_session"
      )
      add_custom_target(zg_test_assets DEPENDS "${ZG_TEST_SHARED_DIR}/default.yaml")
    endif()

    add_executable(test_server_session
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_server_session.cpp"
    )
    if(TARGET zg_test_assets)
      add_dependencies(test_server_session zg_test_assets)
    endif()
    target_link_libraries(test_server_session PRIVATE zg_server_core)
    target_compile_definitions(test_server_session PRIVATE
      ZG_TEST_SHARED_DIR="${ZG_TEST_SHARED_DIR}"
      ZG_TEST_CORE_DATA_DIR="${ZG_DATA_DIR}"
      ZG_TEST_ENGINE_DATA_DIR="${ZG_ENGINE_DATA_DIR}"
    )
    zg_apply_msvc_flags(test_server_session)
    add_test(NAME test_server_session COMMAND test_server_session)

    # M3 Test #19: D2D popup layout, skin settings, DPI, contrast & hit-test
    add_executable(test_m3_popup_ui
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_m3_popup_ui.cpp"
    )
    target_link_libraries(test_m3_popup_ui PRIVATE zg_server_core)
    zg_apply_msvc_flags(test_m3_popup_ui)
    add_test(NAME test_m3_popup_ui COMMAND test_m3_popup_ui)

    # M5 Test #20: Win32SyncBridge auto_sync, sync.conf reload, CF_DIB ignore & pipe PUSH/EOF
    add_executable(test_m5_sync_bridge
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_m5_sync_bridge.cpp"
    )
    target_link_libraries(test_m5_sync_bridge PRIVATE zg_server_core)
    zg_apply_msvc_flags(test_m5_sync_bridge)
    add_test(NAME test_m5_sync_bridge COMMAND test_m5_sync_bridge)

    # M4 Test #21: TSF COM surface, exports & /MT static CRT check
    add_executable(test_tsf_com
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_tsf_com.cpp"
    )
    add_dependencies(test_tsf_com ZheGuangTSF)
    target_link_libraries(test_tsf_com PRIVATE ole32 oleaut32 uuid)
    zg_apply_msvc_flags(test_tsf_com)
    add_test(NAME test_tsf_com COMMAND test_tsf_com "$<TARGET_FILE:ZheGuangTSF>")

    # M6 Test #22: Settings model clamping, dedup, skin preservation, sync, phrases & stats (Rust unit tests)
    add_test(NAME test_m6_settings_model
      COMMAND "${ZG_CARGO_EXE}" test
        --manifest-path "${ZG_SETTINGS_SRC_DIR}/Cargo.toml"
        --target-dir "${ZG_SETTINGS_CARGO_TARGET_DIR}"
    )

    # Desktop Sync Rust unit tests (crypto, shards, 3-way merge, typing stats, clipboard, rime codes)
    add_test(NAME test_desktop_sync
      COMMAND "${ZG_CARGO_EXE}" test
        --manifest-path "${ZG_SYNC_SRC_DIR}/Cargo.toml"
        --target-dir "${ZG_SYNC_CARGO_TARGET_DIR}"
    )

    # M6 Test #23: Installer CLI parsing, protected paths, zlib trailer pack/unpack & locked-DLL ops
    add_executable(test_m6_installer_ops
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_m6_installer_ops.cpp"
    )
    target_link_libraries(test_m6_installer_ops PRIVATE zg_installer_core)
    zg_apply_msvc_flags(test_m6_installer_ops)
    add_test(NAME test_m6_installer_ops COMMAND test_m6_installer_ops)
  endif()
endif()
