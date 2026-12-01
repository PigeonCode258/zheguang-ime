// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Pure DPI-scaled layout, placement, contrast, and hit-test logic for the
// Direct2D/DirectWrite candidate popup (M3 Horizontal/Vertical + Image-Skinned H1/H2/V1/V2).

#ifndef ZG_WINDOWS_SERVER_D2D_POPUP_LAYOUT_H_
#define ZG_WINDOWS_SERVER_D2D_POPUP_LAYOUT_H_

#include "win32_compat.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "popup_presenter.h"
#include "skin_package.h"
#include "skin_settings.h"
#include "skin_tokens.h"

namespace zg::server {

struct RectF {
  float left = 0.0f;
  float top = 0.0f;
  float right = 0.0f;
  float bottom = 0.0f;

  float width() const { return right - left; }
  float height() const { return bottom - top; }
  float centerX() const { return (left + right) * 0.5f; }
  float centerY() const { return (top + bottom) * 0.5f; }
  bool empty() const { return right <= left || bottom <= top; }
  bool contains(float x, float y) const {
    return x >= left && x < right && y >= top && y < bottom;
  }
};

enum class PopupHitKind {
  None,
  Slot,
  Prev,
  Next,
  Language,
};

struct PopupHitTarget {
  PopupHitKind kind = PopupHitKind::None;
  int slotIndex = -1;

  bool operator==(const PopupHitTarget&) const = default;
};

enum class PopupFontRole {
  Preedit,
  CandidateNormal,
  CandidateBold,
  Number,
  Comment,
  Control,
};

class ITextMeasurer {
 public:
  virtual ~ITextMeasurer() = default;
  virtual float measureWidth(std::string_view utf8, PopupFontRole role) const = 0;
  // Optional actual rendered line height (in device px) for the given font role.
  // Returning <= 0 falls back to layout font-size heuristics.
  virtual float measureLineHeight(PopupFontRole /*role*/) const { return 0.0f; }
};

struct ImageSize {
  int width = 0;
  int height = 0;
  int opaqueLeft = 0;
  int opaqueTop = 0;
  int opaqueRight = 0;
  int opaqueBottom = 0;
  int frameInnerTop = 0;
  int frameInnerBottom = 0;
  std::vector<int16_t> colOpaqueTop;
  std::vector<int16_t> colOpaqueBottom;

  bool valid() const { return width > 0 && height > 0; }
  int effOpaqueLeft() const { return (opaqueRight > opaqueLeft) ? opaqueLeft : 0; }
  int effOpaqueTop() const { return (opaqueBottom > opaqueTop) ? opaqueTop : 0; }
  int effOpaqueRight() const { return (opaqueRight > opaqueLeft) ? opaqueRight : width; }
  int effOpaqueBottom() const { return (opaqueBottom > opaqueTop) ? opaqueBottom : height; }
  bool hasFrameInner() const { return frameInnerBottom > frameInnerTop; }
  int effFrameInnerTop() const { return hasFrameInner() ? frameInnerTop : 0; }
  int effFrameInnerBottom() const { return hasFrameInner() ? frameInnerBottom : height; }
  bool hasColOpaqueProfile() const {
    return valid() && static_cast<int>(colOpaqueTop.size()) == width &&
           static_cast<int>(colOpaqueBottom.size()) == width;
  }
};

struct PopupStyleContext {
  zg::SkinTokens skin;
  SkinConfig config;
  const SkinPackage* package = nullptr;  // non-null when a custom/imported skin is active
  // Natural pixel sizes of images referenced in `package`, keyed by relative filename.
  const std::unordered_map<std::string, ImageSize>* imageSizes = nullptr;
};

struct ImagePanelDraw {
  std::string image;
  RectF rect{};
  SliceAxis hSlice;
  SliceAxis vSlice;
  int srcWidth = 0;
  int srcHeight = 0;
  float artScale = 0.0f;  // Effective scale for 9-slice corners/edges (0 -> layout.contentScale)
  ImageFitMode fitMode = ImageFitMode::NineSlice;
  float imageScale = 1.0f;
  float imageOffsetX = 0.0f;
  float imageOffsetY = 0.0f;
  float imageOpacity = 1.0f;
  float clipRadiusPx = 0.0f;
  uint32_t fillBackdropArgb = 0;
  uint32_t borderArgb = 0;
  float borderWidthPx = 0.0f;
};

struct SeparatorDraw {
  bool enabled = false;
  std::string image;
  RectF rect{};
  uint32_t colorArgb = 0;
};

struct OverlayDraw {
  std::string image;
  RectF rect{};
  bool aboveText = false;
};

struct SlotLayout {
  int index = 0;
  RectF bounds{};
  RectF pillRect{};
  RectF numberRect{};
  RectF textRect{};
  RectF commentRect{};
  std::string numberLabel;
  std::string text;
  std::string comment;
  bool isBold = false;
  bool strong = false;
  float pillRadiusPx = 0.0f;
  uint32_t pillFillArgb = 0;
  uint32_t numArgb = 0;
  uint32_t textArgb = 0;
  uint32_t commentArgb = 0;
  std::string highlightImage;
  MarginBox highlightSlice;
};

struct PopupLayout {
  UINT dpi = 96;
  float scale = 1.0f;
  float contentScale = 1.0f;
  uint8_t windowAlpha = 255;
  bool vertical = false;
  bool imageSkinned = false;

  RECT windowRect{};
  int widthPx = 0;
  int heightPx = 0;
  float boardRadiusPx = 0.0f;
  float borderWidthPx = 0.0f;
  uint32_t backdropArgb = 0;
  uint32_t borderArgb = 0;
  uint32_t textShadowArgb = 0;

  std::vector<ImagePanelDraw> imagePanels;
  SeparatorDraw separator;
  std::vector<OverlayDraw> overlays;

  RectF preeditRect{};
  std::string fittedPreedit;
  uint32_t preeditArgb = 0;

  RectF candidatesClipRect{};
  std::vector<SlotLayout> slots;

  bool showPageArrows = true;
  bool showLangControl = true;
  RectF prevRect{};
  RectF nextRect{};
  RectF langRect{};
  std::string prevImage;
  std::string nextImage;
  float controlRadiusPx = 0.0f;
  std::string langLabel;
  uint32_t prevArgb = 0;
  uint32_t nextArgb = 0;
  uint32_t langArgb = 0;
  uint32_t prevPillArgb = 0;
  uint32_t nextPillArgb = 0;
  uint32_t langPillArgb = 0;
  bool hasPrevPage = false;
  bool hasNextPage = false;
};

RECT computePopupWindowRect(const ipc::WireRect& caret,
                            int widthPx,
                            int heightPx,
                            const RECT& workArea,
                            const zg::CandidateLookMetrics& metrics,
                            float scale);

LONG computePopupWindowLeft(const ipc::WireRect& caret,
                            int widthPx,
                            int anchorLeftPx,
                            const RECT& workArea,
                            const zg::CandidateLookMetrics& metrics,
                            float scale);

RECT computePopupWindowRectAnchored(const ipc::WireRect& caret,
                                    int widthPx,
                                    int heightPx,
                                    int anchorLeftPx,
                                    int anchorTopPx,
                                    int anchorBottomPadPx,
                                    const RECT& workArea,
                                    const zg::CandidateLookMetrics& metrics,
                                    float scale);

RECT computePopupWindowRectAnchoredLocal(const ipc::WireRect& caret,
                                         int widthPx,
                                         int heightPx,
                                         int anchorLeftPx,
                                         int globalTopPx,
                                         int globalBottomPadPx,
                                         int avoidTopPx,
                                         int avoidBottomPadPx,
                                         const RECT& workArea,
                                         const zg::CandidateLookMetrics& metrics,
                                         float scale);

std::string tailFitPreedit(std::string_view preeditUtf8,
                           float maxWidthPx,
                           const ITextMeasurer& measurer);

std::string formatCandidateNumber(int oneBasedIndex, std::string_view format);

// Computes destination draw rect for a Cover-mode background image inside `panelRect`.
RectF computeCoverImageDrawRect(const RectF& panelRect,
                                float srcWidth,
                                float srcHeight,
                                float imageScale,
                                float imageOffsetX,
                                float imageOffsetY);

// Original M3 layout entry point (retained for backwards compatibility & unit tests).
PopupLayout computePopupLayout(const PopupState& state,
                               const zg::SkinTokens& skin,
                               UINT dpi,
                               const RECT& workArea,
                               const ITextMeasurer& measurer,
                               PopupHitTarget hovered = {},
                               PopupHitTarget pressed = {});

// Full v2 layout entry point supporting M3 Horizontal/Vertical + Image-Skinned H1/H2/V1/V2.
PopupLayout computePopupLayoutStyled(const PopupState& state,
                                     const PopupStyleContext& style,
                                     UINT dpi,
                                     const RECT& workArea,
                                     const ITextMeasurer& measurer,
                                     PopupHitTarget hovered = {},
                                     PopupHitTarget pressed = {});

// Resolves whether the popup actually renders vertically after accounting for
// image-skin fallback when a skin package only provides one orientation.
bool resolvePopupIsVertical(const SkinConfig& cfg, const SkinPackage* pkg);

PopupHitTarget hitTestPopup(const PopupLayout& layout, float xPx, float yPx);

}  // namespace zg::server

#endif  // ZG_WINDOWS_SERVER_D2D_POPUP_LAYOUT_H_
