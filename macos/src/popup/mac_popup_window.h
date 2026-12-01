// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Native macOS CoreGraphics + CoreText candidate popup window (IPopupPresenter),
// reusing d2d_popup_layout.cpp for DPI/scale-aware M3 & image-skinned layouts.

#ifndef ZG_MACOS_POPUP_MAC_POPUP_WINDOW_H_
#define ZG_MACOS_POPUP_MAC_POPUP_WINDOW_H_

#import <Cocoa/Cocoa.h>
#import <CoreText/CoreText.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

#include "d2d_popup_layout.h"
#include "popup/mac_image_cache.h"
#include "popup_presenter.h"
#include "skin_package.h"
#include "skin_settings.h"

@class ZheGuangPopupContentView;

namespace zg::macos {

// Queries macOS Light/Dark mode and system accent color into WindowsThemeState.
zg::server::WindowsThemeState queryMacThemeState();

// Converts between Cocoa global bottom-left coordinates (points) and Windows-style
// top-left screen pixels expected by d2d_popup_layout.
zg::ipc::WireRect cocoaRectToTopLeftPx(NSRect cocoaRect, NSScreen* screen = nil);
NSRect topLeftPxToCocoaRect(const RECT& pxRect, CGFloat scaleFactor);

class MacPopupPresenter final : public zg::server::IPopupPresenter,
                                public zg::server::ITextMeasurer {
 public:
  explicit MacPopupPresenter(zg::server::IPopupActions& actions);
  ~MacPopupPresenter() override;

  MacPopupPresenter(const MacPopupPresenter&) = delete;
  MacPopupPresenter& operator=(const MacPopupPresenter&) = delete;

  // IPopupPresenter
  void update(const zg::server::PopupState& state) override;
  void hide() override;
  void onSkinSettingsChanged() override;
  bool effectiveVerticalLayout(bool configuredVertical) const override {
    if (skinDirty_) {
      return configuredVertical;
    }
    return zg::server::resolvePopupIsVertical(
        skinConfig_, skinPackage_.has_value() ? &(*skinPackage_) : nullptr);
  }
  void warmupForCaret(const zg::ipc::WireRect& caret) override;

  // ITextMeasurer (in device pixels relative to current dpi_)
  float measureWidth(std::string_view utf8, zg::server::PopupFontRole role) const override;
  float measureLineHeight(zg::server::PopupFontRole role) const override;

  // Internal view/interaction callbacks (main thread)
  void drawInView(CGContextRef ctx, NSRect bounds);
  void handleMouseMovedPx(float xPx, float yPx);
  void handleMouseExited();
  void handleMouseDownPx(float xPx, float yPx);
  void handleMouseUpPx(float xPx, float yPx);
  void handleScrollDeltaY(CGFloat deltaY);
  void onAnimTimerTick();

  const zg::server::SkinConfig& skinConfig() const { return skinConfig_; }
  const zg::SkinTokens& skinTokens() const { return skin_; }
  const std::optional<zg::server::SkinPackage>& skinPackage() const { return skinPackage_; }
  float backingScale() const { return static_cast<float>(dpi_ > 0 ? dpi_ : 96u) / 96.0f; }

 private:
  void ensurePanel();
  void refreshSkinIfNeeded(bool preferSplit);
  void rebuildTextFonts();
  void releaseTextFonts();
  CTFontRef fontForRole(zg::server::PopupFontRole role) const;
  void relayoutAndRepaint();
  void scheduleAnimTimer();
  void stopAnimTimer();
  void queryMonitorForCaret(const zg::ipc::WireRect& caret, UINT& outDpi, RECT& outWorkArea) const;

  zg::server::IPopupActions& actions_;
  NSPanel* panel_ = nil;
  ZheGuangPopupContentView* contentView_ = nil;
  NSTimer* animTimer_ = nil;

  zg::server::PopupState lastState_;
  zg::server::PopupLayout layout_;
  zg::server::PopupHitTarget hoveredTarget_;
  zg::server::PopupHitTarget pressedTarget_;
  bool visible_ = false;

  UINT dpi_ = 192;
  uint64_t animStartMs_ = 0;
  uint64_t currentDrawElapsedMs_ = 0;

  zg::server::SkinConfig skinConfig_;
  zg::SkinTokens skin_;
  std::optional<zg::server::SkinPackage> skinPackage_;
  std::string loadedPackageId_;
  bool skinDirty_ = true;
  MacImageCache imageCache_;

  std::array<CTFontRef, 6> fonts_{};
  mutable std::array<std::unordered_map<std::string, float>, 6> widthCache_;
  mutable std::array<float, 6> lineHeightCache_{};
};

}  // namespace zg::macos

#endif  // ZG_MACOS_POPUP_MAC_POPUP_WINDOW_H_
