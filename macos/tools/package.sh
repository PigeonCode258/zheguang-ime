#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 7yunluo
# SPDX-License-Identifier: GPL-3.0-or-later

# 组装 ZheGuang.app（含 zheguang-cli、zheguang-sync、Rime 资产）与独立的 ZheGuangSettings.app，
# 并生成 .pkg 安装包与 .dmg 分发镜像。
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MAC_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$MAC_ROOT/.." && pwd)"

ARCH="${1:-$(uname -m)}"
case "$ARCH" in
  aarch64) ARCH="arm64" ;;
  arm64|x86_64|universal) ;;
  *)
    echo "不支持的架构: $ARCH" >&2
    exit 1
    ;;
esac

VER_NAME="$(grep '^versionName=' "$MAC_ROOT/version.properties" | cut -d= -f2- | tr -d '[:space:]')"
VER_CODE="$(grep '^versionCode=' "$MAC_ROOT/version.properties" | cut -d= -f2- | tr -d '[:space:]')"
VER_NAME="${VER_NAME:-0.5.3}"
VER_CODE="${VER_CODE:-1}"

SIGN_ID="${ZG_SIGN_IDENTITY:--}"
BUILD_DIR="$MAC_ROOT/build/pkg-cmake-$ARCH"
DIST_DIR="$MAC_ROOT/dist"
STAGE_DIR="$MAC_ROOT/build/pkg-stage-$ARCH"

mkdir -p "$DIST_DIR"
rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR"

echo "== 1. 构建 macOS C++ / ObjC++ 主程序 =="
DEPS_DIR="$MAC_ROOT/deps/$ARCH"
if [ ! -d "$DEPS_DIR" ]; then
  echo "找不到依赖目录 $DEPS_DIR，先运行 macos/tools/build_deps.sh $ARCH" >&2
  exit 1
fi

CMAKE_ARCH_ARG="-DCMAKE_OSX_ARCHITECTURES=$ARCH"
if [ "$ARCH" = "universal" ]; then
  CMAKE_ARCH_ARG="-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
fi

CMAKE_GEN_ARGS=()
if command -v ninja >/dev/null 2>&1; then
  CMAKE_GEN_ARGS=(-G Ninja)
fi

cmake -S "$MAC_ROOT" -B "$BUILD_DIR" "${CMAKE_GEN_ARGS[@]}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DZG_DEPS_DIR="$DEPS_DIR" \
  "$CMAKE_ARCH_ARG"
cmake --build "$BUILD_DIR" --parallel

echo "== 2. 构建 Rust zheguang-sync 与 zheguang-settings =="
cargo build --release --manifest-path "$REPO_ROOT/desktop-sync-rs/Cargo.toml"
cargo build --release --manifest-path "$REPO_ROOT/desktop-settings-rs/Cargo.toml"

APP_DIR="$STAGE_DIR/ZheGuang.app"
rm -rf "$APP_DIR"
cp -R "$BUILD_DIR/ZheGuang.app" "$APP_DIR"

CONTENTS="$APP_DIR/Contents"
MACOS_BIN="$CONTENTS/MacOS"
RES_DIR="$CONTENTS/Resources"
mkdir -p "$MACOS_BIN" "$RES_DIR/data"

echo "== 3. 放入命令行工具、图标与随包资产 =="
cp "$BUILD_DIR/zheguang-cli" "$MACOS_BIN/zheguang-cli"
cp "$REPO_ROOT/desktop-sync-rs/target/release/zheguang-sync" "$MACOS_BIN/zheguang-sync"
chmod +x "$MACOS_BIN/ZheGuang" "$MACOS_BIN/zheguang-cli" "$MACOS_BIN/zheguang-sync"

python3 "$MAC_ROOT/tools/gen_icons.py" "$RES_DIR"
python3 "$REPO_ROOT/linux/tools/build_assets.py" --target-os macos --out "$RES_DIR/shared" >/dev/null
cp -R "$MAC_ROOT/Resources/en.lproj" "$RES_DIR/"
cp -R "$MAC_ROOT/Resources/zh-Hans.lproj" "$RES_DIR/"

cp "$REPO_ROOT/core/src/main/resources/han_s2t.tsv.gz" "$RES_DIR/data/"
cp "$REPO_ROOT/core/src/main/resources/han_t2s.tsv.gz" "$RES_DIR/data/"
cp "$REPO_ROOT/core/src/main/resources/symbol_names.tsv" "$RES_DIR/data/"
cp "$REPO_ROOT/engine/src/main/resources/rare_chars.tsv.gz" "$RES_DIR/data/"
cp "$REPO_ROOT/engine/src/main/resources/common_chars.txt" "$RES_DIR/data/"

echo "== 4. 组装 ZheGuangSettings.app =="
SETTINGS_APP="$STAGE_DIR/ZheGuangSettings.app"
rm -rf "$SETTINGS_APP"
mkdir -p "$SETTINGS_APP/Contents/MacOS" "$SETTINGS_APP/Contents/Resources"
cp "$REPO_ROOT/desktop-settings-rs/target/release/zheguang-settings" "$SETTINGS_APP/Contents/MacOS/zheguang-settings"
chmod +x "$SETTINGS_APP/Contents/MacOS/zheguang-settings"
cp "$RES_DIR/ZheGuang.icns" "$SETTINGS_APP/Contents/Resources/ZheGuang.icns"
cp -R "$MAC_ROOT/Resources/Settings/en.lproj" "$SETTINGS_APP/Contents/Resources/"
cp -R "$MAC_ROOT/Resources/Settings/zh-Hans.lproj" "$SETTINGS_APP/Contents/Resources/"
cp -R "$MAC_ROOT/Resources/Settings/zh-Hant.lproj" "$SETTINGS_APP/Contents/Resources/"
sed -e "s/@ZG_VERSION_NAME@/$VER_NAME/g" \
    -e "s/@ZG_VERSION_CODE@/$VER_CODE/g" \
    "$MAC_ROOT/Resources/SettingsInfo.plist.in" > "$SETTINGS_APP/Contents/Info.plist"

# 工作区文件可能来自 0700 挂载（如 VirtioFS），安装成 root:wheel 后普通用户将无法读取 Info.plist / lproj / 词库，
# 必须在签名与打包前统一规范为 755/644 并清理扩展属性。
find "$APP_DIR" "$SETTINGS_APP" -type d -exec chmod 755 {} +
find "$APP_DIR" "$SETTINGS_APP" -type f -exec chmod 644 {} +
chmod 755 "$MACOS_BIN/ZheGuang" "$MACOS_BIN/zheguang-cli" "$MACOS_BIN/zheguang-sync" \
          "$SETTINGS_APP/Contents/MacOS/zheguang-settings"
xattr -cr "$APP_DIR" "$SETTINGS_APP" 2>/dev/null || true

echo "== 5. 代码签名 ($SIGN_ID) =="
codesign --force --deep --sign "$SIGN_ID" "$SETTINGS_APP"
codesign --force --deep --sign "$SIGN_ID" "$APP_DIR"

echo "== 6. 生成 .pkg 安装包 =="
PKG_ROOT="$STAGE_DIR/pkg-root"
PKG_SCRIPTS="$STAGE_DIR/pkg-scripts"
mkdir -p "$PKG_ROOT/Library/Input Methods" "$PKG_ROOT/Applications" "$PKG_SCRIPTS"
cp -R "$APP_DIR" "$PKG_ROOT/Library/Input Methods/ZheGuang.app"
cp -R "$SETTINGS_APP" "$PKG_ROOT/Applications/ZheGuangSettings.app"

cat > "$PKG_SCRIPTS/preinstall" <<'PREINSTALL'
#!/bin/bash
killall ZheGuang 2>/dev/null || true
exit 0
PREINSTALL
chmod +x "$PKG_SCRIPTS/preinstall"

cat > "$PKG_SCRIPTS/postinstall" <<'POSTINSTALL'
#!/bin/bash
set -e
APP="/Library/Input Methods/ZheGuang.app"
SETTINGS_APP="/Applications/ZheGuangSettings.app"
killall ZheGuang 2>/dev/null || true

CONSOLE_USER="$(stat -f '%Su' /dev/console 2>/dev/null || true)"
CONSOLE_UID=""
CONSOLE_HOME=""
if [ -n "$CONSOLE_USER" ] && [ "$CONSOLE_USER" != "root" ] && [ "$CONSOLE_USER" != "loginwindow" ]; then
  CONSOLE_UID="$(id -u "$CONSOLE_USER" 2>/dev/null || true)"
  CONSOLE_HOME="$(dscl . -read "/Users/$CONSOLE_USER" NFSHomeDirectory 2>/dev/null | awk '{print $2}' || true)"
  if [ -z "$CONSOLE_HOME" ] && [ -d "/Users/$CONSOLE_USER" ]; then
    CONSOLE_HOME="/Users/$CONSOLE_USER"
  fi
fi

run_as_console_user() {
  if [ -n "$CONSOLE_UID" ] && [ -n "$CONSOLE_HOME" ]; then
    launchctl asuser "$CONSOLE_UID" sudo -H -u "$CONSOLE_USER" env HOME="$CONSOLE_HOME" "$@"
  else
    "$@"
  fi
}

LSREG="/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister"
if [ -x "$LSREG" ]; then
  "$LSREG" -f "$APP" || true
  "$LSREG" -f "$SETTINGS_APP" || true
  if [ -n "$CONSOLE_UID" ] && [ -n "$CONSOLE_HOME" ]; then
    run_as_console_user "$LSREG" -f "$APP" || true
    run_as_console_user "$LSREG" -f "$SETTINGS_APP" || true
  fi
fi
if command -v mdimport >/dev/null 2>&1; then
  mdimport "$SETTINGS_APP" 2>/dev/null || true
fi
if [ -x "$APP/Contents/MacOS/ZheGuang" ]; then
  run_as_console_user "$APP/Contents/MacOS/ZheGuang" --register || true
fi
if [ -n "$CONSOLE_UID" ] && [ -n "$CONSOLE_HOME" ] && [ -x "$APP/Contents/MacOS/zheguang-cli" ]; then
  run_as_console_user "$APP/Contents/MacOS/zheguang-cli" deploy >/dev/null 2>&1 || true
fi
# 仅刷新菜单栏代理，绝不 killall imklaunchagent / TextInputSwitcher，避免切断已打开应用的 IMK 连接
killall TextInputMenuAgent 2>/dev/null || true
exit 0
POSTINSTALL
chmod +x "$PKG_SCRIPTS/postinstall"

COMPONENTS_PLIST="$STAGE_DIR/components.plist"
pkgbuild --analyze --root "$PKG_ROOT" "$COMPONENTS_PLIST"
python3 - "$COMPONENTS_PLIST" <<'PY'
import plistlib, sys
p = sys.argv[1]
with open(p, "rb") as f:
    items = plistlib.load(f)
for item in items:
    if isinstance(item, dict):
        item["BundleIsRelocatable"] = False
with open(p, "wb") as f:
    plistlib.dump(items, f)
PY

PKG_PATH="$DIST_DIR/ZheGuang-$VER_NAME-$ARCH.pkg"
pkgbuild \
  --root "$PKG_ROOT" \
  --component-plist "$COMPONENTS_PLIST" \
  --scripts "$PKG_SCRIPTS" \
  --identifier "dev.yunluo.zheguang.pkg" \
  --version "$VER_NAME" \
  --install-location "/" \
  "$PKG_PATH"

echo "== 7. 生成 .dmg 分发镜像 =="
DMG_STAGE="$STAGE_DIR/dmg-stage"
mkdir -p "$DMG_STAGE"
cp "$PKG_PATH" "$DMG_STAGE/"
cat > "$DMG_STAGE/Uninstall.command" <<'UNINSTALL'
#!/bin/bash
set -e
echo "正在卸载 晢珖输入法..."
sudo rm -rf "/Library/Input Methods/ZheGuang.app"
sudo rm -rf "/Applications/ZheGuangSettings.app"
rm -rf "$HOME/Library/Input Methods/ZheGuang.app"
killall ZheGuang zheguang-settings 2>/dev/null || true
echo "已卸载。如需同时清理个人配置与词库，请删除 ~/Library/Application Support/ZheGuang"
UNINSTALL
chmod +x "$DMG_STAGE/Uninstall.command"

DMG_PATH="$DIST_DIR/ZheGuang-$VER_NAME-$ARCH.dmg"
rm -f "$DMG_PATH"
hdiutil create -volname "ZheGuang $VER_NAME" \
  -srcfolder "$DMG_STAGE" \
  -ov -format UDZO \
  "$DMG_PATH"

echo "打包完成:"
echo "  App: $APP_DIR"
echo "  PKG: $PKG_PATH"
echo "  DMG: $DMG_PATH"
