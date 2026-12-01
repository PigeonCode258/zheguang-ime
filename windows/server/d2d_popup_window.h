// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Direct2D / DirectWrite Per-Monitor V2 DPI floating candidate & preedit popup.
// Supports both Material 3 (horizontal/vertical) and custom/SSF image skins (9-slice stretch/tile).

#ifndef ZG_WINDOWS_SERVER_D2D_POPUP_WINDOW_H_
#define ZG_WINDOWS_SERVER_D2D_POPUP_WINDOW_H_

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "animated_bitmap.h"
#include "d2d_popup_layout.h"
#include "popup_presenter.h"
#include "skin_package.h"
#include "skin_settings.h"
#include "skin_tokens.h"

namespace zg::server {

class D2dPopupWindow final : public IPopupPresenter, private ITextMeasurer {
 public:
  D2dPopupWindow(IPopupActions& actions, HINSTANCE hInstance);
  ~D2dPopupWindow() override;

  D2dPopupWindow(const D2dPopupWindow&) = delete;
  D2dPopupWindow& operator=(const D2dPopupWindow&) = delete;

  void update(const PopupState& state) override;
  void hide() override;
  void onSkinSettingsChanged() override;
  bool effectiveVerticalLayout(bool configuredVertical) const override {
    if (!skinPackage_.has_value()) {
      return configuredVertical;
    }
    return resolvePopupIsVertical(skinConfig_, &(*skinPackage_));
  }
  void warmupForCaret(const ipc::WireRect& caret) override;
  void warmup();
  bool snapshotFrame(uint64_t sessionId,
                     uint64_t lastRevision,
                     ipc::PopupFrameResponse& out) override;
  bool handleExternalMouse(uint64_t sessionId, const ipc::PopupMouseRequest& req) override;
  void setExternalFrameReadyCallback(std::function<void(uint64_t)> cb) override {
    externalFrameReadyCb_ = std::move(cb);
  }

  HWND hwnd() const { return hwnd_; }
  bool isVisible() const { return visible_ || externalVisible_; }

 private:
  struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
    size_t operator()(const std::string& s) const noexcept {
      return std::hash<std::string_view>{}(s);
    }
  };
  struct TransparentStringEqual {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
      return a == b;
    }
  };

  static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
  LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

  bool reloadSkinState();
  bool ensureWindow();
  bool ensureD2dResources();
  bool ensureWicFactory();
  void clearBitmapCache();
  void preloadActiveSchemeBitmaps(bool preferCandOnlySplit);
  bool isLayoutAnimated() const;
  ID2D1Bitmap* getBitmap(const std::string& rel);
  void scheduleAnimTimer();
  void stopAnimTimer();
  bool rebuildTextFormats();
  bool ensureDibSize(int widthPx, int heightPx);
  void releaseDib();

  void queryMonitorForCaret(const ipc::WireRect& caret, UINT& outDpi, RECT& outWorkArea) const;
  void runWarmup(const ipc::WireRect& caret);
  void relayoutAndPaint(bool notifyExternal = false);
  bool paintAndCommit(bool notifyExternal = false);
  bool drawScene();

  void drawCoverPanel(ID2D1Bitmap* bmp, const ImagePanelDraw& panel) const;
  void drawNineSlice(ID2D1Bitmap* bmp,
                     const RectF& dstRect,
                     const SliceAxis& hSlice,
                     const SliceAxis& vSlice,
                     float scale,
                     float opacity = 1.0f) const;
  void drawRegion(ID2D1Bitmap* bmp,
                  float sx,
                  float sy,
                  float sw,
                  float sh,
                  float dx,
                  float dy,
                  float dw,
                  float dh,
                  SliceMode hMode,
                  SliceMode vMode,
                  float scale,
                  float opacity = 1.0f) const;

  float measureWidth(std::string_view utf8, PopupFontRole role) const override;
  float measureLineHeight(PopupFontRole role) const override;
  IDWriteTextFormat* formatForRole(PopupFontRole role) const;
  void drawUtf8Text(std::string_view utf8,
                    IDWriteTextFormat* fmt,
                    const RectF& rect,
                    uint32_t argb) const;
  void drawWideText(const wchar_t* text,
                    size_t len,
                    IDWriteTextFormat* fmt,
                    const RectF& rect,
                    uint32_t argb) const;

  IPopupActions& actions_;
  HINSTANCE hInstance_ = nullptr;
  HWND hwnd_ = nullptr;

  bool visible_ = false;
  bool externalVisible_ = false;
  bool paintPending_ = false;
  bool warmupPending_ = false;
  bool trackingMouse_ = false;
  bool warmedUp_ = false;
  bool layeredSurfaceWarmed_ = false;
  ipc::WireRect warmupCaret_{0, 0, 1, 1};
  UINT dpi_ = 96;
  uint64_t stateRevision_ = 0;
  uint64_t renderedFrameRevision_ = 0;
  uint64_t renderedFrameSessionId_ = 0;
  ipc::PopupFrameResponse renderedFrame_{};
  std::function<void(uint64_t)> externalFrameReadyCb_;

  SkinConfig skinConfig_;
  zg::SkinTokens skin_;
  std::optional<SkinPackage> skinPackage_;
  std::unordered_map<std::string, ImageSize> imageSizes_;
  std::unordered_map<std::string, AnimatedBitmap> bitmaps_;
  std::unordered_set<std::string> failedAssets_;
  std::string cachedPackageId_;
  uint64_t cachedPackageRevision_ = 0;
  std::string loadedSchemeKey_;
  bool bitmapsDirty_ = true;
  bool hasAnimatedBitmaps_ = false;
  uint64_t animStartMs_ = 0;
  uint64_t currentDrawElapsedMs_ = 0;

  PopupState lastState_;
  PopupLayout layout_;
  PopupHitTarget hoveredTarget_;
  PopupHitTarget pressedTarget_;
  mutable std::array<
      std::unordered_map<std::string, float, TransparentStringHash, TransparentStringEqual>, 6>
      widthCache_;
  mutable std::array<float, 6> lineHeightCache_{};

  Microsoft::WRL::ComPtr<ID2D1Factory1> d2dFactory_;
  Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
  Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory_;
  Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> dcTarget_;
  Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
  Microsoft::WRL::ComPtr<ID2D1Layer> clipLayer_;

  Microsoft::WRL::ComPtr<IDWriteTextFormat> preeditFmt_;
  Microsoft::WRL::ComPtr<IDWriteTextFormat> candNormalFmt_;
  Microsoft::WRL::ComPtr<IDWriteTextFormat> candBoldFmt_;
  Microsoft::WRL::ComPtr<IDWriteTextFormat> numberFmt_;
  Microsoft::WRL::ComPtr<IDWriteTextFormat> commentFmt_;
  Microsoft::WRL::ComPtr<IDWriteTextFormat> controlFmt_;

  HDC memDc_ = nullptr;
  HBITMAP dibBmp_ = nullptr;
  HGDIOBJ oldBmp_ = nullptr;
  void* dibBits_ = nullptr;
  int dibWidth_ = 0;
  int dibHeight_ = 0;
};

}  // namespace zg::server

#endif  // ZG_WINDOWS_SERVER_D2D_POPUP_WINDOW_H_
