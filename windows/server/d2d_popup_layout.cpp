// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

#include "d2d_popup_layout.h"

#include <algorithm>
#include <cmath>

namespace zg::server {
namespace {

constexpr float kMinFloatWidthDp = 220.0f;
constexpr float kMinVerticalWidthDp = 176.0f;
constexpr float kMaxVerticalWidthDp = 420.0f;
constexpr float kCommentGapDp = 1.0f;
constexpr const char* kEllipsisUtf8 = "\xE2\x80\xA6";  // U+2026

ImageSize lookupImageSize(const PopupStyleContext& style, const std::string& rel) {
  if (rel.empty() || style.imageSizes == nullptr) {
    return {};
  }
  const auto it = style.imageSizes->find(rel);
  if (it == style.imageSizes->end()) {
    return {};
  }
  return it->second;
}

void computeOverlayReservedMargins(const std::vector<OverlaySpec>& specs,
                                   const PopupStyleContext& style,
                                   bool isVertical,
                                   float s,
                                   float& outMaxRightW,
                                   float& outMaxBottomH) {
  outMaxRightW = 0.0f;
  outMaxBottomH = 0.0f;
  for (const auto& ov : specs) {
    const ImageSize sz = lookupImageSize(style, ov.image);
    if (!sz.valid()) continue;
    const float w = static_cast<float>(sz.width) * s;
    const float h = static_cast<float>(sz.height) * s;
    const bool isRight =
        (ov.anchor == "top_right" || ov.anchor == "middle_right" || ov.anchor == "bottom_right");
    const bool isBottom =
        (ov.anchor == "bottom_left" || ov.anchor == "bottom_center" || ov.anchor == "bottom_right");
    if (!isVertical) {
      if (isRight) {
        outMaxRightW = std::max(outMaxRightW, w);
      }
    } else {
      if (ov.anchor == "top_right" || ov.anchor == "middle_right") {
        outMaxRightW = std::max(outMaxRightW, w);
      }
      if (isBottom) {
        outMaxBottomH = std::max(outMaxBottomH, h);
      }
    }
  }
}

void appendOverlays(PopupLayout& layout,
                    const std::vector<OverlaySpec>& specs,
                    const PopupStyleContext& style,
                    float panelLeft,
                    float panelTop,
                    float panelW,
                    float panelH,
                    float s) {
  for (const auto& ov : specs) {
    const ImageSize sz = lookupImageSize(style, ov.image);
    if (!sz.valid()) continue;
    const float w = static_cast<float>(sz.width) * s;
    const float h = static_cast<float>(sz.height) * s;
    const float ox = static_cast<float>(ov.offsetX) * s;
    const float oy = static_cast<float>(ov.offsetY) * s;
    float x = panelLeft + ox;
    float y = panelTop + oy;
    if (ov.anchor == "top_right") {
      x = panelLeft + panelW - w + ox;
    } else if (ov.anchor == "top_center") {
      x = panelLeft + (panelW - w) * 0.5f + ox;
    } else if (ov.anchor == "middle_left") {
      y = panelTop + (panelH - h) * 0.5f + oy;
    } else if (ov.anchor == "middle_center") {
      x = panelLeft + (panelW - w) * 0.5f + ox;
      y = panelTop + (panelH - h) * 0.5f + oy;
    } else if (ov.anchor == "middle_right") {
      x = panelLeft + panelW - w + ox;
      y = panelTop + (panelH - h) * 0.5f + oy;
    } else if (ov.anchor == "bottom_left") {
      y = panelTop + panelH - h + oy;
    } else if (ov.anchor == "bottom_center") {
      x = panelLeft + (panelW - w) * 0.5f + ox;
      y = panelTop + panelH - h + oy;
    } else if (ov.anchor == "bottom_right") {
      x = panelLeft + panelW - w + ox;
      y = panelTop + panelH - h + oy;
    }
    layout.overlays.push_back(OverlayDraw{ov.image, RectF{x, y, x + w, y + h}, ov.aboveText});
  }
}

std::string pickPageBtnImage(const PageButtonSpec& spec, bool hovered, bool pressed) {
  if (pressed && !spec.downImage.empty()) return spec.downImage;
  if (hovered && !spec.hoverImage.empty()) return spec.hoverImage;
  return spec.image;
}

MarginBox effectiveCoverMargin(const MarginBox& m, int defTop, int defBot, int defLeft, int defRight) {
  if (m.top == 0 && m.bottom == 0 && m.left == 0 && m.right == 0) {
    return MarginBox{defTop, defBot, defLeft, defRight};
  }
  return MarginBox{std::max(0, m.top), std::max(0, m.bottom), std::max(0, m.left),
                   std::max(0, m.right)};
}

void shiftRect(RectF& r, float dx, float dy) {
  if (r.empty()) return;
  r.left += dx;
  r.right += dx;
  r.top += dy;
  r.bottom += dy;
}

void applyNineSlicePanelOffsets(PopupLayout& layout) {
  bool anyOffset = false;
  for (const auto& p : layout.imagePanels) {
    if (p.fitMode == ImageFitMode::NineSlice &&
        (std::abs(p.imageOffsetX) > 1e-4f || std::abs(p.imageOffsetY) > 1e-4f)) {
      anyOffset = true;
      break;
    }
  }
  if (!anyOffset) return;

  float minX = 0.0f;
  float minY = 0.0f;
  float maxX = static_cast<float>(layout.widthPx);
  float maxY = static_cast<float>(layout.heightPx);

  float lastDx = 0.0f;
  float lastDy = 0.0f;
  for (auto& p : layout.imagePanels) {
    if (p.fitMode != ImageFitMode::NineSlice) continue;
    const float dx = std::clamp(p.imageOffsetX, -2.0f, 2.0f) * p.rect.width();
    const float dy = std::clamp(p.imageOffsetY, -2.0f, 2.0f) * p.rect.height();
    shiftRect(p.rect, dx, dy);
    lastDx = dx;
    lastDy = dy;
    minX = std::min(minX, p.rect.left);
    minY = std::min(minY, p.rect.top);
    maxX = std::max(maxX, p.rect.right);
    maxY = std::max(maxY, p.rect.bottom);
  }
  for (auto& ov : layout.overlays) {
    shiftRect(ov.rect, lastDx, lastDy);
    minX = std::min(minX, ov.rect.left);
    minY = std::min(minY, ov.rect.top);
    maxX = std::max(maxX, ov.rect.right);
    maxY = std::max(maxY, ov.rect.bottom);
  }

  const float tx = (minX < 0.0f) ? -minX : 0.0f;
  const float ty = (minY < 0.0f) ? -minY : 0.0f;
  if (tx > 0.0f || ty > 0.0f) {
    for (auto& p : layout.imagePanels) shiftRect(p.rect, tx, ty);
    for (auto& ov : layout.overlays) shiftRect(ov.rect, tx, ty);
    if (layout.separator.enabled) shiftRect(layout.separator.rect, tx, ty);
    shiftRect(layout.preeditRect, tx, ty);
    shiftRect(layout.candidatesClipRect, tx, ty);
    for (auto& sl : layout.slots) {
      shiftRect(sl.bounds, tx, ty);
      shiftRect(sl.pillRect, tx, ty);
      shiftRect(sl.numberRect, tx, ty);
      shiftRect(sl.textRect, tx, ty);
      shiftRect(sl.commentRect, tx, ty);
    }
    shiftRect(layout.prevRect, tx, ty);
    shiftRect(layout.nextRect, tx, ty);
    shiftRect(layout.langRect, tx, ty);
  }
  layout.widthPx = std::max(1, static_cast<int>(std::ceil(maxX - minX)));
  layout.heightPx = std::max(1, static_cast<int>(std::ceil(maxY - minY)));
}

struct HorizontalFrameFit {
  float artScale = 1.0f;
  float panelH = 0.0f;
  float bodyTopY = 0.0f;
};

HorizontalFrameFit fitHorizontalFrame(const ImageSize& bgSz,
                                      float fallbackNatH,
                                      float s,
                                      float bodyH,
                                      int rawTopMargin,
                                      int rawBotMargin,
                                      bool centerInsideFrame) {
  const float natHRaw = bgSz.valid() ? static_cast<float>(bgSz.height) : fallbackNatH;
  if (!bgSz.hasFrameInner()) {
    const float natH = natHRaw * s;
    const float pmTop = static_cast<float>(rawTopMargin) * s;
    const float cmBot = static_cast<float>(rawBotMargin) * s;
    const float needH = pmTop + bodyH + cmBot;
    if (needH <= natH + 0.5f) {
      const float topY = centerInsideFrame ? std::max(0.0f, (natH - bodyH) * 0.5f) : pmTop;
      return {s, natH, topY};
    }
    const float usableNat = std::max(1.0f, natH - pmTop - cmBot);
    const float growth = std::clamp(bodyH / usableNat, 1.0f, 2.8f);
    const float artScale = s * growth;
    const float panelH = std::ceil(std::max(
        natHRaw * artScale,
        static_cast<float>(rawTopMargin) * artScale + bodyH +
            static_cast<float>(rawBotMargin) * artScale));
    const float topY = centerInsideFrame ? std::max(0.0f, (panelH - bodyH) * 0.5f)
                                         : static_cast<float>(rawTopMargin) * artScale;
    return {artScale, panelH, topY};
  }

  const float innerTopRaw = static_cast<float>(bgSz.frameInnerTop);
  const float innerBotRaw = static_cast<float>(bgSz.frameInnerBottom);
  const float innerHRaw = std::max(1.0f, innerBotRaw - innerTopRaw);
  const float topPadFromIni = static_cast<float>(rawTopMargin) - innerTopRaw;
  const float innerPadRaw =
      (topPadFromIni >= 2.0f && topPadFromIni <= 10.0f) ? std::clamp(topPadFromIni, 3.0f, 8.0f) : 4.0f;
  const float minPadPx = 2.0f * s;
  const float availInnerAtS = innerHRaw * s;

  if (bodyH + 2.0f * minPadPx <= availInnerAtS + 0.5f) {
    const float artScale = s;
    const float panelH = natHRaw * artScale;
    const float innerTopPx = innerTopRaw * artScale;
    const float innerBotPx = innerBotRaw * artScale;
    const float rawTopPx = static_cast<float>(rawTopMargin) * artScale;
    float topY = rawTopPx;
    if (centerInsideFrame) {
      topY = innerTopPx + (innerBotPx - innerTopPx - bodyH) * 0.5f;
    } else if (rawTopPx < innerTopPx + 1.0f * s || rawTopPx + bodyH > innerBotPx - 1.0f * s) {
      const float clampPad =
          std::max(minPadPx, std::min(innerPadRaw * s, (innerBotPx - innerTopPx - bodyH) * 0.5f));
      const float lo = innerTopPx + clampPad;
      const float hi = std::max(lo, innerBotPx - clampPad - bodyH);
      topY = std::clamp(rawTopPx, lo, hi);
    }
    return {artScale, panelH, topY};
  }

  // Scale the frame uniformly when text exceeds natural frame interior height so borders,
  // corners, and character illustrations stay proportional without vertical neck/art stretching.
  const float growth =
      std::clamp((bodyH + 2.0f * minPadPx) / std::max(1.0f, availInnerAtS), 1.0f, 2.8f);
  const float artScale = s * growth;
  const float panelH = std::ceil(natHRaw * artScale);
  const float innerTopPx = innerTopRaw * artScale;
  const float innerBotPx = innerBotRaw * artScale;
  const float lo = innerTopPx + minPadPx;
  const float hi = std::max(lo, innerBotPx - minPadPx - bodyH);
  const float topY = centerInsideFrame
                         ? (innerTopPx + (innerBotPx - innerTopPx - bodyH) * 0.5f)
                         : std::clamp(static_cast<float>(rawTopMargin) * artScale, lo, hi);
  return {artScale, panelH, topY};
}

float effectiveVerticalTopMargin(const ImageSize& bgSz, int rawTopMargin, float s) {
  float topRaw = static_cast<float>(rawTopMargin);
  if (bgSz.hasFrameInner()) {
    topRaw = std::max(topRaw, static_cast<float>(bgSz.frameInnerTop) + 2.0f);
  }
  return topRaw * s;
}

float effectiveVerticalBottomMargin(const ImageSize& bgSz,
                                    int rawTopMargin,
                                    int rawBotMargin,
                                    float s) {
  float botRaw = static_cast<float>(rawBotMargin);
  if (bgSz.hasFrameInner()) {
    const float botWall = static_cast<float>(std::max(0, bgSz.height - bgSz.frameInnerBottom));
    const float topPad = static_cast<float>(rawTopMargin - bgSz.frameInnerTop);
    const float innerPad =
        (topPad >= 2.0f && topPad <= 10.0f) ? std::clamp(topPad, 3.0f, 8.0f) : 5.0f;
    botRaw = std::max(botRaw, botWall + innerPad);
  }
  return botRaw * s;
}

struct MeasuredCand {
  int index = 0;
  std::string numberLabel;
  std::string text;
  std::string comment;
  float numberWidth = 0.0f;
  float textWidth = 0.0f;
  float commentWidth = 0.0f;
  float totalWidth = 0.0f;
};

PopupLayout computeM3Layout(const PopupState& state,
                            const PopupStyleContext& style,
                            UINT dpi,
                            const RECT& workArea,
                            const ITextMeasurer& measurer,
                            PopupHitTarget hovered,
                            PopupHitTarget pressed) {
  PopupLayout layout;
  const auto& skin = style.skin;
  const auto& cfg = style.config;
  const UINT safeDpi = dpi > 0 ? dpi : 96u;
  const float dpiScale = static_cast<float>(safeDpi) / 96.0f;
  const float userScale = static_cast<float>(std::clamp(cfg.scalePct, 50, 150)) / 100.0f;
  const float scale = dpiScale * userScale;
  const auto dp = [scale](float v) -> float { return v * scale; };
  const auto& m = skin.metrics;

  const bool isVertical = (cfg.orientation == "vertical");
  const std::string numFmt =
      (cfg.numberFormat == "auto") ? std::string("space") : cfg.numberFormat;
  const bool showControls = (cfg.showControls != "hide");

  layout.dpi = safeDpi;
  layout.scale = dpiScale;
  layout.contentScale = scale;
  layout.windowAlpha = static_cast<uint8_t>(
      std::clamp(std::lround(static_cast<float>(std::clamp(cfg.opacityPct, 40, 100)) * 2.55f),
                 102L, 255L));
  layout.vertical = isVertical;
  layout.imageSkinned = false;

  const float effBoardRadius = (cfg.boardRadius >= 0)
                                   ? static_cast<float>(cfg.boardRadius)
                                   : m.effectivePopupBoardRadiusDp();
  const float effPillRadius = (cfg.pillRadius >= 0)
                                  ? static_cast<float>(cfg.pillRadius)
                                  : m.effectivePopupPillRadiusDp();
  layout.boardRadiusPx = dp(effBoardRadius);
  layout.borderWidthPx = dp(m.borderWidthDp);
  layout.backdropArgb = skin.effectiveBackdrop;
  layout.borderArgb = ((skin.tokens.splitLine >> 24) == 0u) ? skin.tokens.keyStroke
                                                           : skin.tokens.splitLine;
  layout.hasPrevPage = state.hasPrevPage;
  layout.hasNextPage = state.hasNextPage;
  layout.showPageArrows = showControls;
  layout.showLangControl = showControls;

  // Measure digits 0..9 once for consistent column alignment inside pills.
  float digitWidth = 0.0f;
  if (numFmt != "none") {
    for (char d = '0'; d <= '9'; ++d) {
      std::string sample = formatCandidateNumber(d - '0', numFmt);
      if (sample.empty()) sample.push_back(d);
      digitWidth = std::max(digitWidth, measurer.measureWidth(sample, PopupFontRole::Number));
    }
  }

  const float fontScale = std::clamp(m.fontScale, 0.7f, 1.6f);
  const float effCandSp =
      (cfg.fontSize > 0) ? static_cast<float>(cfg.fontSize) : m.effectiveCandidateSp();
  const float effPreeditSp =
      (cfg.fontSize > 0) ? std::max(11.0f, effCandSp * 0.82f) : (m.preeditTextSp * fontScale);
  const float effCtrlSp =
      (cfg.fontSize > 0) ? std::max(11.0f, effCandSp * 0.88f) : (m.controlTextSp * fontScale);
  const float measuredPreeditH = measurer.measureLineHeight(PopupFontRole::Preedit);
  const float measuredCandH = std::max(measurer.measureLineHeight(PopupFontRole::CandidateNormal),
                                       measurer.measureLineHeight(PopupFontRole::CandidateBold));
  const float measuredCtrlH = measurer.measureLineHeight(PopupFontRole::Control);

  const float preeditRowPx = std::max(
      {dp(m.preeditRowDp), dp(effPreeditSp * 1.34f + 2.0f), measuredPreeditH + dp(2.0f)});
  const float candRowPx = std::max(
      {dp(m.candidateRowDp), dp(effCandSp * 1.36f + 2.0f * m.pillVerticalInsetDp + 4.0f),
       measuredCandH + dp(2.0f * m.pillVerticalInsetDp + 4.0f)});
  const float controlHeight =
      std::max({dp(m.controlHeightDp), dp(effCtrlSp * 1.32f + 4.0f), measuredCtrlH + dp(4.0f)});

  layout.langLabel = state.asciiMode ? "英" : "中";
  const float langWidth = std::max(
      dp(m.languageWidthDp),
      measurer.measureWidth(layout.langLabel, PopupFontRole::Control) + dp(m.languageExtraPadDp));
  const float arrowWidth = std::max(dp(m.arrowWidthDp), controlHeight * 0.78f);
  const float controlGap = dp(m.controlGapDp);
  const float controlsTotalWidth =
      showControls ? (controlGap + arrowWidth + arrowWidth + controlGap + langWidth) : 0.0f;

  const float paddingH = dp(m.paddingHorizontalDp);
  const float paddingV = dp(m.paddingVerticalDp);
  const float itemPadding = dp(m.itemPaddingDp);
  const float itemGap = dp(m.itemGapDp);
  const float numberGap = (numFmt == "none") ? 0.0f : dp(m.numberGapDp);
  const float commentGap = dp(kCommentGapDp);

  std::vector<MeasuredCand> measured;
  const int maxSlots =
      std::min(static_cast<int>(state.candidates.size()), std::max(1, m.maxPerPage));
  const int activeIndex =
      (maxSlots > 0) ? std::clamp(state.highlightedIndex, 0, maxSlots - 1) : 0;
  measured.reserve(static_cast<size_t>(maxSlots));

  float candidatesRowWidth = 0.0f;
  float maxSingleCandWidth = 0.0f;
  for (int i = 0; i < maxSlots; ++i) {
    const auto& c = state.candidates[static_cast<size_t>(i)];
    MeasuredCand mc;
    mc.index = i;
    mc.numberLabel = formatCandidateNumber(i + 1, numFmt);
    mc.numberWidth = digitWidth;
    mc.text = c.text;
    mc.comment = c.comment;
    mc.textWidth = measurer.measureWidth(
        c.text, (i == activeIndex) ? PopupFontRole::CandidateBold : PopupFontRole::CandidateNormal);
    if (!c.comment.empty()) {
      mc.commentWidth = measurer.measureWidth(c.comment, PopupFontRole::Comment);
    }
    mc.totalWidth = itemPadding + mc.numberWidth + numberGap + mc.textWidth +
                    (c.comment.empty() ? 0.0f : (commentGap + mc.commentWidth));
    if (i > 0) {
      candidatesRowWidth += itemGap;
    }
    candidatesRowWidth += mc.totalWidth;
    maxSingleCandWidth = std::max(maxSingleCandWidth, mc.totalWidth);
    measured.push_back(std::move(mc));
  }

  const bool showPreeditRow = !state.preedit.empty();
  const float preeditWidth =
      showPreeditRow ? measurer.measureWidth(state.preedit, PopupFontRole::Preedit) : 0.0f;

  const int workW = std::max(1, static_cast<int>(workArea.right - workArea.left));
  const int workMargin = static_cast<int>(std::lround(dp(m.floatMarginDp)));
  const int availWorkW = (workW > 2 * workMargin) ? (workW - 2 * workMargin) : workW;

  const float pillVInset = dp(m.pillVerticalInsetDp);
  const float pillRadius = dp(effPillRadius);
  layout.controlRadiusPx = pillRadius;

  // Resolve preedit & control colors
  layout.preeditArgb = (cfg.colorPinyin != 0)
                           ? cfg.colorPinyin
                           : (((skin.tokens.candidateText >> 24) == 0u) ? skin.tokens.keyText
                                                                        : skin.tokens.candidateText);

  const auto ctrlPressed = [&](PopupHitKind k) { return pressed.kind == k; };
  const auto ctrlHovered = [&](PopupHitKind k) { return hovered.kind == k; };

  if (showControls) {
    if (state.hasPrevPage && (ctrlPressed(PopupHitKind::Prev) || ctrlHovered(PopupHitKind::Prev))) {
      layout.prevArgb = skin.tokens.candidateHighlight;
      layout.prevPillArgb = zg::ColorMath::withAlpha(skin.tokens.candidateHighlight, 0x26);
    } else if (state.hasPrevPage) {
      layout.prevArgb = zg::ColorMath::withAlpha(skin.tokens.candidateText, 0xCC);
    } else {
      layout.prevArgb = zg::ColorMath::withAlpha(skin.tokens.candidateText, 0x33);
    }

    if (state.hasNextPage && (ctrlPressed(PopupHitKind::Next) || ctrlHovered(PopupHitKind::Next))) {
      layout.nextArgb = skin.tokens.candidateHighlight;
      layout.nextPillArgb = zg::ColorMath::withAlpha(skin.tokens.candidateHighlight, 0x26);
    } else if (state.hasNextPage) {
      layout.nextArgb = zg::ColorMath::withAlpha(skin.tokens.candidateText, 0xCC);
    } else {
      layout.nextArgb = zg::ColorMath::withAlpha(skin.tokens.candidateText, 0x33);
    }

    if (ctrlPressed(PopupHitKind::Language) || ctrlHovered(PopupHitKind::Language)) {
      layout.langArgb = skin.tokens.candidateHighlight;
      layout.langPillArgb = zg::ColorMath::withAlpha(skin.tokens.candidateHighlight, 0x28);
    } else {
      layout.langArgb = zg::ColorMath::withAlpha(skin.tokens.candidateText, 0xD9);
      layout.langPillArgb = zg::ColorMath::withAlpha(skin.tokens.candidateText, 0x12);
    }
  }

  auto styleSlotColors = [&](SlotLayout& slot) {
    const uint32_t pillBase = zg::CandidatePill::base(
        m.candidatePillColor, slot.strong, skin.tokens.candidateHighlight, skin.tokens.candidateText);
    slot.pillFillArgb = (m.candidateFirstPillOnly && !slot.strong)
                            ? 0u
                            : zg::CandidatePill::color(pillBase, m.candidatePillAlpha, slot.strong);

    const uint32_t preferredText =
        slot.strong ? skin.tokens.candidateHighlight : skin.tokens.candidateText;
    slot.textArgb =
        zg::CandidatePill::ink(slot.pillFillArgb, skin.effectiveBackdrop, preferredText);
    if (cfg.colorNumber != 0) {
      slot.numArgb = cfg.colorNumber;
    } else {
      slot.numArgb = slot.strong
                         ? slot.textArgb
                         : zg::CandidatePill::ink(
                               slot.pillFillArgb, skin.effectiveBackdrop,
                               zg::ColorMath::withAlpha(skin.tokens.candidateText, 0x99));
    }
    slot.commentArgb = (cfg.colorComment != 0)
                           ? cfg.colorComment
                           : zg::ColorMath::withAlpha(slot.textArgb, 0xB0);
  };

  if (!isVertical) {
    // --- M3 HORIZONTAL ---
    // Cap only overly long preedit text against maxFloatWidthDp (so long preedit tail-fits),
    // while allowing up to page_size=9 candidates to expand cleanly up to availWorkW.
    const float maxPreeditWinPx = dp(m.maxFloatWidthDp);
    const float cappedPreeditTotalW =
        std::min(2.0f * paddingH + preeditWidth + controlsTotalWidth, maxPreeditWinPx);
    const float candidatesTotalW = 2.0f * paddingH + candidatesRowWidth + controlsTotalWidth;
    const float desiredWidth = std::max(cappedPreeditTotalW, candidatesTotalW);
    const int minWidthPx = static_cast<int>(std::ceil(dp(kMinFloatWidthDp)));
    const int capW = std::max(1, availWorkW);

    layout.widthPx =
        std::clamp(static_cast<int>(std::ceil(desiredWidth)), std::min(minWidthPx, capW), capW);
    const float contentHeightPx = showPreeditRow ? (preeditRowPx + candRowPx) : candRowPx;
    layout.heightPx =
        std::max(1, static_cast<int>(std::lround(contentHeightPx + 2.0f * paddingV)));

    layout.windowRect = computePopupWindowRect(
        state.caretRect, layout.widthPx, layout.heightPx, workArea, m, dpiScale);

    const float row1Top = paddingV;
    const float row1Bottom = showPreeditRow ? (row1Top + preeditRowPx) : row1Top;
    const float row2Top = row1Bottom;
    const float row2Bottom = row2Top + candRowPx;
    const float row2Center = (row2Top + row2Bottom) * 0.5f;
    const float halfCtrl = controlHeight * 0.5f;

    float candidateRight = static_cast<float>(layout.widthPx) - paddingH;
    if (showControls) {
      float right = static_cast<float>(layout.widthPx) - paddingH;
      layout.langRect = {right - langWidth, row2Center - halfCtrl, right, row2Center + halfCtrl};
      right = layout.langRect.left - controlGap;
      layout.nextRect = {right - arrowWidth, row2Center - halfCtrl, right, row2Center + halfCtrl};
      right = layout.nextRect.left;
      layout.prevRect = {right - arrowWidth, row2Center - halfCtrl, right, row2Center + halfCtrl};
      candidateRight = std::max(paddingH, layout.prevRect.left - controlGap);
    }

    if (showPreeditRow) {
      layout.preeditRect = {paddingH, row1Top, candidateRight, row1Bottom};
      layout.fittedPreedit =
          tailFitPreedit(state.preedit, std::max(0.0f, candidateRight - paddingH), measurer);
    }

    layout.candidatesClipRect = {
        std::max(0.0f, paddingH - dp(1.0f)), row2Top, candidateRight + dp(1.0f), row2Bottom};

    const float pillInnerPadLeft = itemPadding * 0.5f;
    float x = paddingH;
    for (size_t i = 0; i < measured.size(); ++i) {
      const auto& mc = measured[i];
      if (i > 0 && x + mc.totalWidth > candidateRight + 0.5f) {
        break;
      }
      const float slotRight = std::min(x + mc.totalWidth, candidateRight);

      SlotLayout slot;
      slot.index = mc.index;
      slot.bounds = {x, row2Top, slotRight, row2Bottom};
      slot.pillRect = {x, row2Top + pillVInset, slotRight, row2Bottom - pillVInset};
      slot.numberLabel = mc.numberLabel;
      slot.text = mc.text;
      slot.comment = mc.comment;
      const bool isActive = (mc.index == activeIndex);
      slot.isBold = isActive;
      const bool isHovered = (hovered.kind == PopupHitKind::Slot && hovered.slotIndex == mc.index);
      const bool isPressed = (pressed.kind == PopupHitKind::Slot && pressed.slotIndex == mc.index);
      slot.strong = isActive || isHovered || isPressed;
      slot.pillRadiusPx = pillRadius;
      styleSlotColors(slot);

      float cx = slot.pillRect.left + pillInnerPadLeft;
      if (!mc.numberLabel.empty()) {
        slot.numberRect = {cx, slot.pillRect.top, cx + mc.numberWidth + 2.0f, slot.pillRect.bottom};
        cx += mc.numberWidth + numberGap;
      }
      const float textRight = std::min(slotRight, cx + mc.textWidth + 2.0f);
      slot.textRect = {cx, slot.pillRect.top, textRight, slot.pillRect.bottom};
      if (!mc.comment.empty()) {
        const float commentLeft = cx + mc.textWidth + commentGap;
        slot.commentRect = {commentLeft, slot.pillRect.top, slotRight, slot.pillRect.bottom};
      }

      layout.slots.push_back(std::move(slot));
      x += mc.totalWidth + itemGap;
    }
    return layout;
  }

  // --- M3 VERTICAL ---
  const float headerWidth = preeditWidth + (showControls ? controlsTotalWidth : 0.0f);
  const float desiredWidth = 2.0f * paddingH + std::max(headerWidth, maxSingleCandWidth);
  const int minWidthPx = static_cast<int>(std::ceil(dp(kMinVerticalWidthDp)));
  const int maxVertPx = static_cast<int>(
      std::floor(dp(kMaxVerticalWidthDp * std::max(1.0f, effCandSp / 16.0f))));
  const int capW = std::max(1, std::min(maxVertPx, availWorkW));

  layout.widthPx =
      std::clamp(static_cast<int>(std::ceil(desiredWidth)), std::min(minWidthPx, capW), capW);

  const bool showHeaderRow = showPreeditRow || showControls;
  const float headerRowH = showHeaderRow ? std::max(preeditRowPx, controlHeight) : 0.0f;
  const float rowH = std::max(dp(m.candidateRowDp - 2.0f), candRowPx - dp(2.0f));
  const float vGap = dp(std::max(2.0f, m.itemGapDp * 0.5f));
  const float candsTotalH = measured.empty()
                                ? 0.0f
                                : (static_cast<float>(measured.size()) * rowH +
                                   static_cast<float>(measured.size() - 1) * vGap);
  const float headerSepGap = (showHeaderRow && !measured.empty()) ? dp(4.0f) : 0.0f;
  layout.heightPx = std::max(
      1, static_cast<int>(std::ceil(2.0f * paddingV + headerRowH + headerSepGap + candsTotalH)));

  layout.windowRect = computePopupWindowRect(
      state.caretRect, layout.widthPx, layout.heightPx, workArea, m, dpiScale);

  const float contentRight = static_cast<float>(layout.widthPx) - paddingH;
  float y = paddingV;
  if (showHeaderRow) {
    const float headerCenter = y + headerRowH * 0.5f;
    const float halfCtrl = controlHeight * 0.5f;
    float preeditRight = contentRight;
    if (showControls) {
      float right = contentRight;
      layout.langRect = {right - langWidth, headerCenter - halfCtrl, right, headerCenter + halfCtrl};
      right = layout.langRect.left - controlGap;
      layout.nextRect = {right - arrowWidth, headerCenter - halfCtrl, right,
                         headerCenter + halfCtrl};
      right = layout.nextRect.left;
      layout.prevRect = {right - arrowWidth, headerCenter - halfCtrl, right,
                         headerCenter + halfCtrl};
      preeditRight = std::max(paddingH, layout.prevRect.left - controlGap);
    }
    if (showPreeditRow) {
      layout.preeditRect = {paddingH, y, preeditRight, y + headerRowH};
      layout.fittedPreedit =
          tailFitPreedit(state.preedit, std::max(0.0f, preeditRight - paddingH), measurer);
    }
    y += headerRowH + headerSepGap;
  }

  layout.candidatesClipRect = {
      std::max(0.0f, paddingH - dp(1.0f)), y, contentRight + dp(1.0f),
      static_cast<float>(layout.heightPx) - paddingV};

  const float pillInnerPadLeft = itemPadding * 0.5f;
  for (size_t i = 0; i < measured.size(); ++i) {
    const auto& mc = measured[i];
    SlotLayout slot;
    slot.index = mc.index;
    slot.bounds = {paddingH, y, contentRight, y + rowH};
    slot.pillRect = {paddingH, y + dp(1.5f), contentRight, y + rowH - dp(1.5f)};
    slot.numberLabel = mc.numberLabel;
    slot.text = mc.text;
    slot.comment = mc.comment;
    const bool isActive = (mc.index == activeIndex);
    slot.isBold = isActive;
    const bool isHovered = (hovered.kind == PopupHitKind::Slot && hovered.slotIndex == mc.index);
    const bool isPressed = (pressed.kind == PopupHitKind::Slot && pressed.slotIndex == mc.index);
    slot.strong = isActive || isHovered || isPressed;
    slot.pillRadiusPx = pillRadius;
    styleSlotColors(slot);

    float cx = slot.pillRect.left + pillInnerPadLeft;
    if (!mc.numberLabel.empty()) {
      slot.numberRect = {cx, slot.pillRect.top, cx + mc.numberWidth + 2.0f, slot.pillRect.bottom};
      cx += mc.numberWidth + numberGap;
    }
    const float textRight = std::min(contentRight - dp(4.0f), cx + mc.textWidth + 2.0f);
    slot.textRect = {cx, slot.pillRect.top, textRight, slot.pillRect.bottom};
    if (!mc.comment.empty()) {
      const float commentLeft = cx + mc.textWidth + commentGap;
      slot.commentRect = {commentLeft, slot.pillRect.top, contentRight - dp(4.0f),
                          slot.pillRect.bottom};
    }

    layout.slots.push_back(std::move(slot));
    y += rowH + vGap;
  }

  return layout;
}

PopupLayout computeImageSkinnedLayout(const PopupState& state,
                                      const PopupStyleContext& style,
                                      UINT dpi,
                                      const RECT& workArea,
                                      const ITextMeasurer& measurer,
                                      PopupHitTarget hovered,
                                      PopupHitTarget pressed) {
  const auto& pkg = *style.package;
  const auto& disp = pkg.display;
  const auto& cfg = style.config;

  PopupLayout layout;
  const UINT safeDpi = dpi > 0 ? dpi : 96u;
  const float dpiScale = static_cast<float>(safeDpi) / 96.0f;
  const float userScale = static_cast<float>(std::clamp(cfg.scalePct, 50, 150)) / 100.0f;
  const float s = dpiScale * userScale;

  const bool wantSplit = (cfg.windowMode == "split");
  const bool showPreedit = !state.preedit.empty();

  // Decide which scheme (H1/H2/V1/V2) is actually usable
  const CombinedScheme& h1 = pkg.horizontalCombined;
  const SplitScheme& h2 = pkg.horizontalSplit;
  const CombinedScheme& v1 = pkg.verticalCombined;
  const SplitScheme& v2 = pkg.verticalSplit;

  const bool isVertical = resolvePopupIsVertical(cfg, &pkg);
  bool fallbackCoverToOtherOrient = false;
  if (isVertical && !v1.hasImage() && !v2.hasCandidateImage()) {
    if (h1.hasImage() && h1.imageMode == ImageFitMode::Cover) {
      fallbackCoverToOtherOrient = true;
    }
  } else if (!isVertical && !h1.hasImage() && !h2.hasCandidateImage()) {
    if (v1.hasImage() && v1.imageMode == ImageFitMode::Cover) {
      fallbackCoverToOtherOrient = true;
    }
  }

  const CombinedScheme& combined =
      fallbackCoverToOtherOrient ? (isVertical ? h1 : v1) : (isVertical ? v1 : h1);
  const SplitScheme& split = isVertical ? v2 : h2;

  // Use split candidate-only image when embed_preedit is active (no preedit row) and H2/V2 has it,
  // OR use two-panel split when user explicitly chose "split" and both pinyin & candidate images exist.
  const bool useCandOnlySplit = !showPreedit && split.hasCandidateImage();
  const bool useDualSplit =
      showPreedit && wantSplit && split.hasPinyinImage() && split.hasCandidateImage();
  const bool useCombined = !useCandOnlySplit && !useDualSplit;

  layout.dpi = safeDpi;
  layout.scale = dpiScale;
  layout.contentScale = s;
  const float effOpacity =
      std::clamp(disp.opacity * (static_cast<float>(std::clamp(cfg.opacityPct, 40, 100)) / 100.0f),
                 0.3f, 1.0f);
  layout.windowAlpha = static_cast<uint8_t>(std::clamp(std::lround(effOpacity * 255.0f), 76L, 255L));
  layout.vertical = isVertical;
  layout.imageSkinned = true;
  layout.hasPrevPage = state.hasPrevPage;
  layout.hasNextPage = state.hasNextPage;

  // Colors (user override > skin display > sensible fallback)
  const uint32_t pinyinCol = (cfg.colorPinyin != 0) ? cfg.colorPinyin : disp.pinyinColor;
  const uint32_t firstCol = (cfg.colorFirst != 0) ? cfg.colorFirst : disp.firstCandidateColor;
  const uint32_t candCol = (cfg.colorCandidate != 0) ? cfg.colorCandidate : disp.candidateColor;
  const uint32_t numCol = (cfg.colorNumber != 0)
                              ? cfg.colorNumber
                              : (disp.numberColor != 0 ? disp.numberColor : candCol);
  const uint32_t firstNumCol = (cfg.colorNumber != 0)
                                   ? cfg.colorNumber
                                   : (disp.firstNumberColor != 0 ? disp.firstNumberColor : firstCol);
  const uint32_t commentCol = (cfg.colorComment != 0)
                                  ? cfg.colorComment
                                  : (disp.commentColor != 0 ? disp.commentColor : pinyinCol);
  const uint32_t ctrlCol = (disp.controlColor != 0) ? disp.controlColor : candCol;

  layout.preeditArgb = pinyinCol;
  layout.textShadowArgb = disp.textShadowColor;
  layout.backdropArgb = (cfg.colorBg != 0) ? cfg.colorBg : disp.backgroundColor;
  layout.borderArgb = (cfg.colorBorder != 0) ? cfg.colorBorder : disp.borderColor;
  layout.boardRadiusPx =
      static_cast<float>(cfg.boardRadius >= 0 ? cfg.boardRadius : disp.boardRadius) * s;
  layout.borderWidthPx =
      (cfg.borderWidthX10 >= 0 ? (static_cast<float>(cfg.borderWidthX10) / 10.0f) : disp.borderWidth) * s;

  const std::string numFmt =
      (cfg.numberFormat == "auto") ? disp.numberFormat : cfg.numberFormat;
  const float baseFontPx =
      static_cast<float>(cfg.fontSize > 0 ? cfg.fontSize : disp.fontSize) * s;
  const float measuredLineH = std::max({measurer.measureLineHeight(PopupFontRole::Preedit),
                                        measurer.measureLineHeight(PopupFontRole::CandidateNormal),
                                        measurer.measureLineHeight(PopupFontRole::CandidateBold)});
  const float lineH =
      std::max({14.0f * s, std::ceil(baseFontPx * 1.32f), std::ceil(measuredLineH)});
  const float candGap =
      static_cast<float>(cfg.candidateGap >= 0 ? cfg.candidateGap : disp.candidateGap) * s;
  const float vertGap = static_cast<float>(std::max(2, disp.verticalItemGap)) * s;
  const float commentGap = 3.0f * s;
  const float pillPadH = 4.0f * s;
  const float pillRadius =
      static_cast<float>(cfg.pillRadius >= 0 ? cfg.pillRadius : disp.pillRadius) * s;
  layout.controlRadiusPx = pillRadius;

  const bool showArrows = (cfg.showControls == "hide")
                              ? false
                              : (cfg.showControls == "show" ? true : disp.showPageArrows);
  const bool showLang = (cfg.showControls == "show")
                            ? true
                            : (cfg.showControls == "hide" ? false : disp.showLanguageBadge);
  layout.showPageArrows = showArrows;
  layout.showLangControl = showLang;
  layout.langLabel = state.asciiMode ? "英" : "中";

  const PageButtonSpec& prevSpec = useCombined ? combined.prevPage : split.prevPage;
  const PageButtonSpec& nextSpec = useCombined ? combined.nextPage : split.nextPage;
  const bool prevHovered = (hovered.kind == PopupHitKind::Prev);
  const bool prevPressed = (pressed.kind == PopupHitKind::Prev);
  const bool nextHovered = (hovered.kind == PopupHitKind::Next);
  const bool nextPressed = (pressed.kind == PopupHitKind::Next);
  layout.prevImage = pickPageBtnImage(prevSpec, prevHovered, prevPressed);
  layout.nextImage = pickPageBtnImage(nextSpec, nextHovered, nextPressed);

  const ImageSize prevImgSz = lookupImageSize(style, layout.prevImage);
  const ImageSize nextImgSz = lookupImageSize(style, layout.nextImage);
  const float fallbackArrowW = std::max(14.0f * s, std::ceil(baseFontPx * 0.72f));
  const float prevW = prevImgSz.valid() ? static_cast<float>(prevImgSz.width) * s : fallbackArrowW;
  const float prevH = prevImgSz.valid() ? static_cast<float>(prevImgSz.height) * s : lineH;
  const float nextW = nextImgSz.valid() ? static_cast<float>(nextImgSz.width) * s : fallbackArrowW;
  const float nextH = nextImgSz.valid() ? static_cast<float>(nextImgSz.height) * s : lineH;
  const float arrowGap = 4.0f * s;
  const float langW = showLang
                          ? std::max(24.0f * s,
                                     measurer.measureWidth(layout.langLabel, PopupFontRole::Control) +
                                         8.0f * s)
                          : 0.0f;
  const bool arrowsAutoPlaced =
      showArrows && (prevSpec.x < 0 || prevSpec.y < 0 || nextSpec.x < 0 || nextSpec.y < 0);
  const float inlineControlsW =
      (arrowsAutoPlaced ? (6.0f * s + prevW + arrowGap + nextW) : 0.0f) +
      (showLang ? (6.0f * s + langW) : 0.0f);

  // Measure candidates
  const int maxSlots = std::min(static_cast<int>(state.candidates.size()),
                                std::max(1, style.skin.metrics.maxPerPage));
  const int activeIndex =
      (maxSlots > 0) ? std::clamp(state.highlightedIndex, 0, maxSlots - 1) : 0;
  std::vector<MeasuredCand> measured;
  measured.reserve(static_cast<size_t>(maxSlots));
  float horizCandsW = 0.0f;
  float maxSingleCandW = 0.0f;
  for (int i = 0; i < maxSlots; ++i) {
    const auto& c = state.candidates[static_cast<size_t>(i)];
    MeasuredCand mc;
    mc.index = i;
    mc.numberLabel = formatCandidateNumber(i + 1, numFmt);
    mc.numberWidth = mc.numberLabel.empty()
                         ? 0.0f
                         : measurer.measureWidth(mc.numberLabel, PopupFontRole::Number);
    mc.text = c.text;
    mc.comment = c.comment;
    const PopupFontRole role = (i == activeIndex && disp.firstBold)
                                   ? PopupFontRole::CandidateBold
                                   : PopupFontRole::CandidateNormal;
    mc.textWidth = measurer.measureWidth(c.text, role);
    if (!c.comment.empty()) {
      mc.commentWidth = measurer.measureWidth(c.comment, PopupFontRole::Comment);
    }
    mc.totalWidth = mc.numberWidth + mc.textWidth +
                    (c.comment.empty() ? 0.0f : (commentGap + mc.commentWidth));
    if (i > 0) horizCandsW += candGap;
    horizCandsW += mc.totalWidth;
    maxSingleCandW = std::max(maxSingleCandW, mc.totalWidth);
    measured.push_back(std::move(mc));
  }

  const float preeditW =
      showPreedit ? measurer.measureWidth(state.preedit, PopupFontRole::Preedit) : 0.0f;

  // Control colors
  const auto resolveCtrlColors = [&]() {
    if (prevPressed || (state.hasPrevPage && prevHovered)) {
      layout.prevArgb = firstCol;
      layout.prevPillArgb = disp.hoverPillColor;
    } else if (state.hasPrevPage) {
      layout.prevArgb = zg::ColorMath::withAlpha(ctrlCol, 0xE0);
    } else {
      layout.prevArgb = zg::ColorMath::withAlpha(ctrlCol, 0x48);
    }
    if (nextPressed || (state.hasNextPage && nextHovered)) {
      layout.nextArgb = firstCol;
      layout.nextPillArgb = disp.hoverPillColor;
    } else if (state.hasNextPage) {
      layout.nextArgb = zg::ColorMath::withAlpha(ctrlCol, 0xE0);
    } else {
      layout.nextArgb = zg::ColorMath::withAlpha(ctrlCol, 0x48);
    }
    if (showLang) {
      if (pressed.kind == PopupHitKind::Language || hovered.kind == PopupHitKind::Language) {
        layout.langArgb = firstCol;
        layout.langPillArgb = disp.hoverPillColor;
      } else {
        layout.langArgb = zg::ColorMath::withAlpha(ctrlCol, 0xE0);
        layout.langPillArgb = zg::ColorMath::withAlpha(ctrlCol, 0x18);
      }
    }
  };
  resolveCtrlColors();

  // Compute panel geometry & text coordinates
  const int workW = std::max(1, static_cast<int>(workArea.right - workArea.left));
  const int maxWinW = std::max(240, workW - static_cast<int>(std::lround(16.0f * dpiScale)));

  float candStartX = 0.0f;
  float candStartY = 0.0f;
  float candClipRight = 0.0f;
  float candClipBottom = 0.0f;
  float controlsBaselineY = 0.0f;
  float panelRightMarginX = 0.0f;
  float overlayArtScale = s;

  if (useCombined) {
    const ImageSize bgSz = lookupImageSize(style, combined.image);
    const bool isCover = (combined.imageMode == ImageFitMode::Cover);
    const float userImgScale =
        isCover ? std::clamp(combined.imageScale, 0.2f, 5.0f)
                : std::clamp(combined.imageScale, 0.35f, 3.0f);
    const float userOffX = std::clamp(combined.imageOffsetX, -5.0f, 5.0f);
    const float userOffY = std::clamp(combined.imageOffsetY, -5.0f, 5.0f);
    const float userImgOpacity = std::clamp(combined.imageOpacity, 0.05f, 1.0f);

    const MarginBox effPm =
        isCover ? effectiveCoverMargin(combined.pinyinMargin, 8, 4, 12, 12) : combined.pinyinMargin;
    const MarginBox effCm =
        isCover ? effectiveCoverMargin(combined.candidateMargin, 4, 8, 12, 12)
                : combined.candidateMargin;
    const float sepH = (showPreedit && combined.separator.enabled)
                           ? static_cast<float>(std::max(1, combined.separator.thickness)) * s
                           : 0.0f;
    const float pmBot = showPreedit ? (static_cast<float>(effPm.bottom) * s) : 0.0f;
    const float cmTop = showPreedit ? (static_cast<float>(effCm.top) * s) : 0.0f;

    float artScale = isCover ? s : (s * userImgScale);
    float pyTop = 0.0f;
    float pyBottom = 0.0f;
    float sepY = 0.0f;
    float cmBot = 0.0f;

    if (!isVertical) {
      if (isCover) {
        overlayArtScale = s;
        float ovRightW = 0.0f;
        float ovBotH = 0.0f;
        computeOverlayReservedMargins(combined.overlays, style, false, s, ovRightW, ovBotH);

        const float pmLeft = static_cast<float>(effPm.left) * s;
        const float cmLeft = static_cast<float>(effCm.left) * s;
        const float rawCmRight = static_cast<float>(effCm.right) * s;
        const float cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * s)
                                  ? (rawCmRight + ovRightW)
                                  : rawCmRight;
        const float rawPmRight = static_cast<float>(effPm.right) * s;
        const float basePmRight = (ovRightW > 0.0f && rawPmRight < ovRightW + 16.0f * s)
                                      ? (rawPmRight + ovRightW)
                                      : rawPmRight;
        const float pmRight = std::max(basePmRight, cmRight);

        const float minW = kMinFloatWidthDp * s;
        const float needPreeditW = showPreedit ? (pmLeft + preeditW + pmRight) : 0.0f;
        const float needCandW = cmLeft + horizCandsW + inlineControlsW + cmRight;
        layout.widthPx =
            std::clamp(static_cast<int>(std::ceil(std::max({minW, needPreeditW, needCandW}))), 1,
                       maxWinW);

        pyTop = static_cast<float>(effPm.top) * s;
        pyBottom = showPreedit ? (pyTop + lineH) : pyTop;
        sepY = pyBottom + pmBot;
        candStartX = cmLeft;
        candStartY = showPreedit ? (sepY + sepH + cmTop)
                                 : (static_cast<float>(std::max(effPm.top, effCm.top)) * s);
        cmBot = static_cast<float>(effCm.bottom) * s;
        layout.heightPx = std::max(1, static_cast<int>(std::ceil(candStartY + lineH + cmBot)));

        if (bgSz.valid()) {
          ImagePanelDraw panel;
          panel.image = combined.image;
          panel.rect = RectF{0.0f, 0.0f, static_cast<float>(layout.widthPx),
                             static_cast<float>(layout.heightPx)};
          panel.hSlice = combined.horizontalSlice;
          panel.vSlice = combined.verticalSlice;
          panel.srcWidth = bgSz.width;
          panel.srcHeight = bgSz.height;
          panel.artScale = s;
          panel.fitMode = ImageFitMode::Cover;
          panel.imageScale = userImgScale;
          panel.imageOffsetX = userOffX;
          panel.imageOffsetY = userOffY;
          panel.imageOpacity = userImgOpacity;
          panel.clipRadiusPx = layout.boardRadiusPx;
          panel.fillBackdropArgb = layout.backdropArgb;
          panel.borderArgb = layout.borderArgb;
          panel.borderWidthPx = layout.borderWidthPx;
          layout.imagePanels.push_back(std::move(panel));
        }

        if (showPreedit) {
          const float pyRight = std::max(pmLeft, static_cast<float>(layout.widthPx) - pmRight);
          layout.preeditRect = {pmLeft, pyTop, pyRight, pyBottom};
          layout.fittedPreedit =
              tailFitPreedit(state.preedit, std::max(0.0f, pyRight - pmLeft), measurer);
        }

        if (showPreedit && combined.separator.enabled) {
          const float sepL = std::max(cmLeft, static_cast<float>(combined.separator.left) * s);
          const float sepR = static_cast<float>(layout.widthPx) -
                             std::max(cmRight, static_cast<float>(combined.separator.right) * s);
          if (sepR > sepL) {
            layout.separator.enabled = true;
            layout.separator.image = combined.separator.image;
            layout.separator.rect = {sepL, sepY, sepR, sepY + sepH};
            layout.separator.colorArgb =
                combined.separator.color != 0
                    ? combined.separator.color
                    : (disp.separatorColor != 0 ? disp.separatorColor
                                                : zg::ColorMath::withAlpha(candCol, 0x55));
          }
        }

        panelRightMarginX = static_cast<float>(layout.widthPx) - cmRight;
        candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
        candClipBottom = candStartY + lineH;
        controlsBaselineY = candStartY;

        appendOverlays(layout, combined.overlays, style, 0.0f, 0.0f,
                       static_cast<float>(layout.widthPx), static_cast<float>(layout.heightPx), s);
      } else {
        const float baseArtS = s * userImgScale;
        float panelH = 0.0f;
        float bodyTopY = 0.0f;
        float effPmBot = pmBot;
        float effCmTop = cmTop;

        if (showPreedit && bgSz.valid()) {
          const float natHRaw = static_cast<float>(bgSz.height);
          const int effInnerTopI =
              (bgSz.hasFrameInner() && bgSz.frameInnerTop >= combined.pinyinMargin.top - 24)
                  ? bgSz.frameInnerTop
                  : std::max(0, combined.pinyinMargin.top - 6);
          const int effInnerBotI =
              (bgSz.hasFrameInner() &&
               bgSz.frameInnerBottom <= bgSz.height - combined.candidateMargin.bottom + 4)
                  ? bgSz.frameInnerBottom
                  : std::max(effInnerTopI + 1, bgSz.height - combined.candidateMargin.bottom);
          const float effInnerTopRaw = static_cast<float>(effInnerTopI);
          const float effInnerBotRaw = static_cast<float>(effInnerBotI);
          const float innerHAtBase = std::max(1.0f, effInnerBotRaw - effInnerTopRaw) * baseArtS;
          const float minPad = 2.0f * baseArtS;
          const float minGap = sepH + 2.0f * baseArtS;
          const float minNeededH = 2.0f * lineH + minGap + 2.0f * minPad;
          const float overflowGrowth =
              (minNeededH <= innerHAtBase + 0.5f)
                  ? 1.0f
                  : std::clamp(minNeededH / std::max(1.0f, innerHAtBase), 1.0f, 2.8f);
          artScale = baseArtS * overflowGrowth;
          panelH = (overflowGrowth > 1.0f) ? std::ceil(natHRaw * artScale) : (natHRaw * artScale);

          const float rawFs = static_cast<float>(std::clamp(disp.fontSize, 10, 36));
          const float origWlh = std::ceil(rawFs * 1.32f) * artScale;
          const float rawSepH =
              combined.separator.enabled
                  ? static_cast<float>(std::max(1, combined.separator.thickness))
                  : 0.0f;
          const float origGap =
              (static_cast<float>(std::max(0, combined.pinyinMargin.bottom) +
                                  std::max(0, combined.candidateMargin.top)) +
               rawSepH) *
              artScale;
          const float origPyCenter =
              static_cast<float>(combined.pinyinMargin.top) * artScale + origWlh * 0.5f;
          const float origCandCenter = static_cast<float>(combined.pinyinMargin.top) * artScale +
                                       origWlh + origGap + origWlh * 0.5f;

          const float innerTopPx = effInnerTopRaw * artScale;
          const float innerBotPx = effInnerBotRaw * artScale;
          const float effInnerHPx = std::max(1.0f, innerBotPx - innerTopPx);
          const float scalePad = 2.0f * artScale;
          const float effMinGap = sepH + scalePad;
          const float maxGap = std::max(0.0f, effInnerHPx - 2.0f * scalePad - 2.0f * lineH);
          const float lowGap = std::min(effMinGap, maxGap);
          const float targetGap = (origCandCenter - origPyCenter) - lineH;
          const float effGap = std::clamp(targetGap, lowGap, maxGap);

          const float loPy = innerTopPx + scalePad;
          const float hiPy = std::max(loPy, innerBotPx - scalePad - (2.0f * lineH + effGap));
          bodyTopY = std::clamp(origPyCenter - lineH * 0.5f, loPy, hiPy);

          const float origGapNonSep = static_cast<float>(std::max(0, combined.pinyinMargin.bottom) +
                                                         std::max(0, combined.candidateMargin.top));
          const float sepFrac =
              (origGapNonSep > 0.5f)
                  ? (static_cast<float>(std::max(0, combined.pinyinMargin.bottom)) / origGapNonSep)
                  : 0.5f;
          const float remGap = std::max(0.0f, effGap - sepH);
          effPmBot = remGap * sepFrac;
          effCmTop = remGap - effPmBot;
        } else {
          const float bodyH = showPreedit ? (lineH + pmBot + sepH + cmTop + lineH) : lineH;
          const HorizontalFrameFit fit = fitHorizontalFrame(
              bgSz, 96.0f, baseArtS, bodyH,
              showPreedit ? combined.pinyinMargin.top : combined.candidateMargin.top,
              combined.candidateMargin.bottom, /*centerInsideFrame=*/!showPreedit);
          artScale = fit.artScale;
          panelH = fit.panelH;
          bodyTopY = fit.bodyTopY;
        }
        overlayArtScale = artScale;

        float ovRightW = 0.0f;
        float ovBotH = 0.0f;
        computeOverlayReservedMargins(combined.overlays, style, false, artScale, ovRightW, ovBotH);

        const float natW = bgSz.valid() ? static_cast<float>(bgSz.width) * artScale : 360.0f * artScale;
        const float pmLeft = static_cast<float>(combined.pinyinMargin.left) * artScale;
        const float cmLeft = static_cast<float>(combined.candidateMargin.left) * artScale;
        const float rawCmRight = static_cast<float>(combined.candidateMargin.right) * artScale;
        const float cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * artScale)
                                  ? (rawCmRight + ovRightW)
                                  : rawCmRight;
        const float rawPmRight = static_cast<float>(combined.pinyinMargin.right) * artScale;
        const float basePmRight = (ovRightW > 0.0f && rawPmRight < ovRightW + 16.0f * artScale)
                                      ? (rawPmRight + ovRightW)
                                      : rawPmRight;
        // Keep preedit safely clear of right-side character illustrations protected by candidateMargin.right.
        const float pmRight = std::max(basePmRight, cmRight);

        const float needPreeditW = showPreedit ? (pmLeft + preeditW + pmRight) : 0.0f;
        const float needCandW = cmLeft + horizCandsW + inlineControlsW + cmRight;
        const float desiredW = std::max({natW, needPreeditW, needCandW});
        layout.widthPx = std::clamp(static_cast<int>(std::ceil(desiredW)), 1, maxWinW);
        layout.heightPx = std::max(1, static_cast<int>(std::ceil(panelH)));

        if (showPreedit) {
          pyTop = bodyTopY;
          pyBottom = pyTop + lineH;
          sepY = pyBottom + effPmBot;
          candStartY = sepY + sepH + effCmTop;
        } else {
          candStartY = bodyTopY;
        }
        candStartX = cmLeft;
        cmBot = std::max(0.0f, static_cast<float>(layout.heightPx) - (candStartY + lineH));

        if (bgSz.valid()) {
          ImagePanelDraw panel;
          panel.image = combined.image;
          panel.rect = RectF{0.0f, 0.0f, static_cast<float>(layout.widthPx),
                             static_cast<float>(layout.heightPx)};
          panel.hSlice = combined.horizontalSlice;
          panel.vSlice = combined.verticalSlice;
          panel.srcWidth = bgSz.width;
          panel.srcHeight = bgSz.height;
          panel.artScale = artScale;
          panel.fitMode = ImageFitMode::NineSlice;
          panel.imageScale = userImgScale;
          panel.imageOffsetX = userOffX;
          panel.imageOffsetY = userOffY;
          panel.imageOpacity = userImgOpacity;
          layout.imagePanels.push_back(std::move(panel));
        }

        if (showPreedit) {
          const float pyRight = std::max(pmLeft, static_cast<float>(layout.widthPx) - pmRight);
          layout.preeditRect = {pmLeft, pyTop, pyRight, pyBottom};
          layout.fittedPreedit =
              tailFitPreedit(state.preedit, std::max(0.0f, pyRight - pmLeft), measurer);
        }

        if (showPreedit && combined.separator.enabled) {
          const float sepL = std::max(cmLeft, static_cast<float>(combined.separator.left) * artScale);
          const float sepR = static_cast<float>(layout.widthPx) -
                             std::max(cmRight, static_cast<float>(combined.separator.right) * artScale);
          if (sepR > sepL) {
            layout.separator.enabled = true;
            layout.separator.image = combined.separator.image;
            layout.separator.rect = {sepL, sepY, sepR, sepY + sepH};
            layout.separator.colorArgb =
                combined.separator.color != 0
                    ? combined.separator.color
                    : (disp.separatorColor != 0 ? disp.separatorColor
                                                : zg::ColorMath::withAlpha(candCol, 0x55));
          }
        }

        panelRightMarginX = static_cast<float>(layout.widthPx) - cmRight;
        candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
        candClipBottom = candStartY + lineH;
        controlsBaselineY = candStartY;

        appendOverlays(layout, combined.overlays, style, 0.0f, 0.0f,
                       static_cast<float>(layout.widthPx), static_cast<float>(layout.heightPx), artScale);
      }
    } else if (isCover) {
      overlayArtScale = s;
      float ovRightW = 0.0f;
      float ovBotH = 0.0f;
      computeOverlayReservedMargins(combined.overlays, style, true, s, ovRightW, ovBotH);

      const float pmTop = static_cast<float>(effPm.top) * s;
      const float pmLeft = static_cast<float>(effPm.left) * s;
      const float rawPmRight = static_cast<float>(effPm.right) * s;
      const float pmRight = (ovRightW > 0.0f && rawPmRight < ovRightW + 16.0f * s)
                                ? (rawPmRight + ovRightW)
                                : rawPmRight;

      const float baseCmBot = static_cast<float>(effCm.bottom) * s;
      cmBot = (ovBotH > 0.0f) ? std::max(baseCmBot, ovBotH + 4.0f * s) : baseCmBot;
      const float cmLeft = static_cast<float>(effCm.left) * s;
      const float rawCmRight = static_cast<float>(effCm.right) * s;
      const float cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * s)
                                ? (rawCmRight + ovRightW)
                                : rawCmRight;

      const float minW = kMinVerticalWidthDp * s;
      const float needPreeditW =
          showPreedit ? (pmLeft + preeditW + inlineControlsW + pmRight) : 0.0f;
      const float needCandW =
          cmLeft + maxSingleCandW + (showPreedit ? 0.0f : inlineControlsW) + cmRight;
      layout.widthPx =
          std::clamp(static_cast<int>(std::ceil(std::max({minW, needPreeditW, needCandW}))), 1,
                     maxWinW);

      pyTop = pmTop;
      pyBottom = showPreedit ? (pyTop + lineH) : pyTop;
      sepY = pyBottom + pmBot;
      candStartX = cmLeft;
      candStartY = showPreedit ? (sepY + sepH + cmTop)
                               : (static_cast<float>(std::max(effPm.top, effCm.top)) * s);

      const float candsBlockH = measured.empty()
                                    ? lineH
                                    : (static_cast<float>(measured.size()) * lineH +
                                       static_cast<float>(measured.size() - 1) * vertGap);
      layout.heightPx = std::max(1, static_cast<int>(std::ceil(candStartY + candsBlockH + cmBot)));

      if (bgSz.valid()) {
        ImagePanelDraw panel;
        panel.image = combined.image;
        panel.rect = RectF{0.0f, 0.0f, static_cast<float>(layout.widthPx),
                           static_cast<float>(layout.heightPx)};
        panel.hSlice = combined.horizontalSlice;
        panel.vSlice = combined.verticalSlice;
        panel.srcWidth = bgSz.width;
        panel.srcHeight = bgSz.height;
        panel.artScale = s;
        panel.fitMode = ImageFitMode::Cover;
        panel.imageScale = userImgScale;
        panel.imageOffsetX = userOffX;
        panel.imageOffsetY = userOffY;
        panel.imageOpacity = userImgOpacity;
        panel.clipRadiusPx = layout.boardRadiusPx;
        panel.fillBackdropArgb = layout.backdropArgb;
        panel.borderArgb = layout.borderArgb;
        panel.borderWidthPx = layout.borderWidthPx;
        layout.imagePanels.push_back(std::move(panel));
      }

      if (showPreedit) {
        const float pyRight =
            std::max(pmLeft, static_cast<float>(layout.widthPx) - pmRight - inlineControlsW);
        layout.preeditRect = {pmLeft, pyTop, pyRight, pyBottom};
        layout.fittedPreedit =
            tailFitPreedit(state.preedit, std::max(0.0f, pyRight - pmLeft), measurer);
      }

      if (showPreedit && combined.separator.enabled) {
        const float sepL = std::max(cmLeft, static_cast<float>(combined.separator.left) * s);
        const float sepR = static_cast<float>(layout.widthPx) -
                           std::max(cmRight, static_cast<float>(combined.separator.right) * s);
        if (sepR > sepL) {
          layout.separator.enabled = true;
          layout.separator.image = combined.separator.image;
          layout.separator.rect = {sepL, sepY, sepR, sepY + sepH};
          layout.separator.colorArgb =
              combined.separator.color != 0
                  ? combined.separator.color
                  : (disp.separatorColor != 0 ? disp.separatorColor
                                              : zg::ColorMath::withAlpha(candCol, 0x55));
        }
      }

      panelRightMarginX = static_cast<float>(layout.widthPx) - cmRight;
      candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
      candClipBottom = std::max(candStartY + lineH, static_cast<float>(layout.heightPx) - cmBot);
      controlsBaselineY = showPreedit ? pyTop : candStartY;

      appendOverlays(layout, combined.overlays, style, 0.0f, 0.0f,
                     static_cast<float>(layout.widthPx), static_cast<float>(layout.heightPx), s);
    } else {
      const float vArtS = s * userImgScale;
      overlayArtScale = vArtS;
      const float natW = bgSz.valid() ? static_cast<float>(bgSz.width) * vArtS : 360.0f * vArtS;
      const float natH = bgSz.valid() ? static_cast<float>(bgSz.height) * vArtS : 96.0f * vArtS;

      float ovRightW = 0.0f;
      float ovBotH = 0.0f;
      computeOverlayReservedMargins(combined.overlays, style, true, vArtS, ovRightW, ovBotH);

      const float pmTop = effectiveVerticalTopMargin(bgSz, combined.pinyinMargin.top, vArtS);
      const float pmLeft = static_cast<float>(combined.pinyinMargin.left) * vArtS;
      const float rawPmRight = static_cast<float>(combined.pinyinMargin.right) * vArtS;
      const float pmRight = (ovRightW > 0.0f && rawPmRight < ovRightW + 16.0f * vArtS)
                                ? (rawPmRight + ovRightW)
                                : rawPmRight;

      const float baseCmBot = effectiveVerticalBottomMargin(
          bgSz, combined.pinyinMargin.top, combined.candidateMargin.bottom, vArtS);
      cmBot = (ovBotH > 0.0f) ? std::max(baseCmBot, ovBotH + 4.0f * vArtS) : baseCmBot;
      const float cmLeft = static_cast<float>(combined.candidateMargin.left) * vArtS;
      const float rawCmRight = static_cast<float>(combined.candidateMargin.right) * vArtS;
      const float cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * vArtS)
                                ? (rawCmRight + ovRightW)
                                : rawCmRight;

      const float needPreeditW =
          showPreedit ? (pmLeft + preeditW + inlineControlsW + pmRight) : 0.0f;
      const float needCandW =
          cmLeft + maxSingleCandW + (showPreedit ? 0.0f : inlineControlsW) + cmRight;
      const float desiredW = std::max({natW, needPreeditW, needCandW});
      layout.widthPx = std::clamp(static_cast<int>(std::ceil(desiredW)), 1, maxWinW);

      pyTop = pmTop;
      pyBottom = showPreedit ? (pyTop + lineH) : pyTop;
      sepY = pyBottom + pmBot;
      candStartX = cmLeft;
      candStartY = showPreedit ? (sepY + sepH + cmTop) : pmTop;

      const float candsBlockH = measured.empty()
                                    ? lineH
                                    : (static_cast<float>(measured.size()) * lineH +
                                       static_cast<float>(measured.size() - 1) * vertGap);
      const float desiredH = std::max(natH, candStartY + candsBlockH + cmBot);
      layout.heightPx = std::max(1, static_cast<int>(std::ceil(desiredH)));

      if (bgSz.valid()) {
        ImagePanelDraw panel;
        panel.image = combined.image;
        panel.rect = RectF{0.0f, 0.0f, static_cast<float>(layout.widthPx),
                           static_cast<float>(layout.heightPx)};
        panel.hSlice = combined.horizontalSlice;
        panel.vSlice = combined.verticalSlice;
        panel.srcWidth = bgSz.width;
        panel.srcHeight = bgSz.height;
        panel.artScale = vArtS;
        panel.fitMode = ImageFitMode::NineSlice;
        panel.imageScale = userImgScale;
        panel.imageOffsetX = userOffX;
        panel.imageOffsetY = userOffY;
        panel.imageOpacity = userImgOpacity;
        layout.imagePanels.push_back(std::move(panel));
      }

      if (showPreedit) {
        const float pyRight =
            std::max(pmLeft, static_cast<float>(layout.widthPx) - pmRight - inlineControlsW);
        layout.preeditRect = {pmLeft, pyTop, pyRight, pyBottom};
        layout.fittedPreedit =
            tailFitPreedit(state.preedit, std::max(0.0f, pyRight - pmLeft), measurer);
      }

      if (showPreedit && combined.separator.enabled) {
        const float sepL = std::max(cmLeft, static_cast<float>(combined.separator.left) * vArtS);
        const float sepR = static_cast<float>(layout.widthPx) -
                           std::max(cmRight, static_cast<float>(combined.separator.right) * vArtS);
        if (sepR > sepL) {
          layout.separator.enabled = true;
          layout.separator.image = combined.separator.image;
          layout.separator.rect = {sepL, sepY, sepR, sepY + sepH};
          layout.separator.colorArgb =
              combined.separator.color != 0
                  ? combined.separator.color
                  : (disp.separatorColor != 0 ? disp.separatorColor
                                              : zg::ColorMath::withAlpha(candCol, 0x55));
        }
      }

      panelRightMarginX = static_cast<float>(layout.widthPx) - cmRight;
      candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
      candClipBottom = std::max(candStartY + lineH, static_cast<float>(layout.heightPx) - cmBot);
      controlsBaselineY = showPreedit ? pyTop : candStartY;

      appendOverlays(layout, combined.overlays, style, 0.0f, 0.0f,
                     static_cast<float>(layout.widthPx), static_cast<float>(layout.heightPx), vArtS);
    }
  } else if (useCandOnlySplit) {
    // Candidate-only panel (H2 / V2 zhongwen_pic) when preedit is embedded in host app
    const ImageSize bgSz = lookupImageSize(style, split.candidateImage);
    const bool isCover = (split.candidateImageMode == ImageFitMode::Cover);
    const float userImgScale =
        isCover ? std::clamp(split.candidateImageScale, 0.2f, 5.0f)
                : std::clamp(split.candidateImageScale, 0.35f, 3.0f);
    const float userOffX = std::clamp(split.candidateImageOffsetX, -5.0f, 5.0f);
    const float userOffY = std::clamp(split.candidateImageOffsetY, -5.0f, 5.0f);
    const float userImgOpacity = std::clamp(split.candidateImageOpacity, 0.05f, 1.0f);
    const MarginBox effCm =
        isCover ? effectiveCoverMargin(split.candidateMargin, 8, 8, 12, 12) : split.candidateMargin;

    if (!isVertical) {
      if (isCover) {
        overlayArtScale = s;
        float ovRightW = 0.0f;
        float ovBotH = 0.0f;
        computeOverlayReservedMargins(split.overlays, style, false, s, ovRightW, ovBotH);

        const float cmLeft = static_cast<float>(effCm.left) * s;
        const float rawCmRight = static_cast<float>(effCm.right) * s;
        const float cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * s)
                                  ? (rawCmRight + ovRightW)
                                  : rawCmRight;
        const float minW = kMinFloatWidthDp * s;
        const float needCandW = cmLeft + horizCandsW + inlineControlsW + cmRight;
        layout.widthPx =
            std::clamp(static_cast<int>(std::ceil(std::max(minW, needCandW))), 1, maxWinW);
        candStartX = cmLeft;
        candStartY = static_cast<float>(effCm.top) * s;
        const float cmBot = static_cast<float>(effCm.bottom) * s;
        layout.heightPx = std::max(1, static_cast<int>(std::ceil(candStartY + lineH + cmBot)));

        if (bgSz.valid()) {
          ImagePanelDraw panel;
          panel.image = split.candidateImage;
          panel.rect = RectF{0.0f, 0.0f, static_cast<float>(layout.widthPx),
                             static_cast<float>(layout.heightPx)};
          panel.hSlice = split.candidateHorizontalSlice;
          panel.vSlice = split.candidateVerticalSlice;
          panel.srcWidth = bgSz.width;
          panel.srcHeight = bgSz.height;
          panel.artScale = s;
          panel.fitMode = ImageFitMode::Cover;
          panel.imageScale = userImgScale;
          panel.imageOffsetX = userOffX;
          panel.imageOffsetY = userOffY;
          panel.imageOpacity = userImgOpacity;
          panel.clipRadiusPx = layout.boardRadiusPx;
          panel.fillBackdropArgb = layout.backdropArgb;
          panel.borderArgb = layout.borderArgb;
          panel.borderWidthPx = layout.borderWidthPx;
          layout.imagePanels.push_back(std::move(panel));
        }

        panelRightMarginX = static_cast<float>(layout.widthPx) - cmRight;
        candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
        candClipBottom = candStartY + lineH;
        controlsBaselineY = candStartY;

        appendOverlays(layout, split.overlays, style, 0.0f, 0.0f,
                       static_cast<float>(layout.widthPx), static_cast<float>(layout.heightPx), s);
      } else {
        const HorizontalFrameFit fit = fitHorizontalFrame(
            bgSz, 72.0f, s * userImgScale, lineH, split.candidateMargin.top,
            split.candidateMargin.bottom, /*centerInsideFrame=*/false);
        const float artScale = fit.artScale;
        overlayArtScale = artScale;

        float ovRightW = 0.0f;
        float ovBotH = 0.0f;
        computeOverlayReservedMargins(split.overlays, style, false, artScale, ovRightW, ovBotH);

        const float natW = bgSz.valid() ? static_cast<float>(bgSz.width) * artScale : 360.0f * artScale;
        const float cmLeft = static_cast<float>(split.candidateMargin.left) * artScale;
        const float rawCmRight = static_cast<float>(split.candidateMargin.right) * artScale;
        const float cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * artScale)
                                  ? (rawCmRight + ovRightW)
                                  : rawCmRight;

        const float needCandW = cmLeft + horizCandsW + inlineControlsW + cmRight;
        layout.widthPx =
            std::clamp(static_cast<int>(std::ceil(std::max(natW, needCandW))), 1, maxWinW);
        layout.heightPx = std::max(1, static_cast<int>(std::ceil(fit.panelH)));

        candStartX = cmLeft;
        candStartY = fit.bodyTopY;

        if (bgSz.valid()) {
          ImagePanelDraw panel;
          panel.image = split.candidateImage;
          panel.rect = RectF{0.0f, 0.0f, static_cast<float>(layout.widthPx),
                             static_cast<float>(layout.heightPx)};
          panel.hSlice = split.candidateHorizontalSlice;
          panel.vSlice = split.candidateVerticalSlice;
          panel.srcWidth = bgSz.width;
          panel.srcHeight = bgSz.height;
          panel.artScale = artScale;
          panel.fitMode = ImageFitMode::NineSlice;
          panel.imageScale = userImgScale;
          panel.imageOffsetX = userOffX;
          panel.imageOffsetY = userOffY;
          panel.imageOpacity = userImgOpacity;
          layout.imagePanels.push_back(std::move(panel));
        }

        panelRightMarginX = static_cast<float>(layout.widthPx) - cmRight;
        candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
        candClipBottom = candStartY + lineH;
        controlsBaselineY = candStartY;

        appendOverlays(layout, split.overlays, style, 0.0f, 0.0f,
                       static_cast<float>(layout.widthPx), static_cast<float>(layout.heightPx), artScale);
      }
    } else if (isCover) {
      overlayArtScale = s;
      float ovRightW = 0.0f;
      float ovBotH = 0.0f;
      computeOverlayReservedMargins(split.overlays, style, true, s, ovRightW, ovBotH);

      const float cmTop = static_cast<float>(effCm.top) * s;
      const float baseCmBot = static_cast<float>(effCm.bottom) * s;
      const float cmBot = (ovBotH > 0.0f) ? std::max(baseCmBot, ovBotH + 4.0f * s) : baseCmBot;
      const float cmLeft = static_cast<float>(effCm.left) * s;
      const float rawCmRight = static_cast<float>(effCm.right) * s;
      const float cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * s)
                                ? (rawCmRight + ovRightW)
                                : rawCmRight;

      const float minW = kMinVerticalWidthDp * s;
      const float needCandW = cmLeft + maxSingleCandW + inlineControlsW + cmRight;
      layout.widthPx =
          std::clamp(static_cast<int>(std::ceil(std::max(minW, needCandW))), 1, maxWinW);

      candStartX = cmLeft;
      candStartY = cmTop;
      const float candsBlockH = measured.empty()
                                    ? lineH
                                    : (static_cast<float>(measured.size()) * lineH +
                                       static_cast<float>(measured.size() - 1) * vertGap);
      layout.heightPx = std::max(1, static_cast<int>(std::ceil(candStartY + candsBlockH + cmBot)));

      if (bgSz.valid()) {
        ImagePanelDraw panel;
        panel.image = split.candidateImage;
        panel.rect = RectF{0.0f, 0.0f, static_cast<float>(layout.widthPx),
                           static_cast<float>(layout.heightPx)};
        panel.hSlice = split.candidateHorizontalSlice;
        panel.vSlice = split.candidateVerticalSlice;
        panel.srcWidth = bgSz.width;
        panel.srcHeight = bgSz.height;
        panel.artScale = s;
        panel.fitMode = ImageFitMode::Cover;
        panel.imageScale = userImgScale;
        panel.imageOffsetX = userOffX;
        panel.imageOffsetY = userOffY;
        panel.imageOpacity = userImgOpacity;
        panel.clipRadiusPx = layout.boardRadiusPx;
        panel.fillBackdropArgb = layout.backdropArgb;
        panel.borderArgb = layout.borderArgb;
        panel.borderWidthPx = layout.borderWidthPx;
        layout.imagePanels.push_back(std::move(panel));
      }

      panelRightMarginX = static_cast<float>(layout.widthPx) - cmRight;
      candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
      candClipBottom = std::max(candStartY + lineH, static_cast<float>(layout.heightPx) - cmBot);
      controlsBaselineY = candStartY;

      appendOverlays(layout, split.overlays, style, 0.0f, 0.0f,
                     static_cast<float>(layout.widthPx), static_cast<float>(layout.heightPx), s);
    } else {
      const float vArtS = s * userImgScale;
      overlayArtScale = vArtS;
      const float natW = bgSz.valid() ? static_cast<float>(bgSz.width) * vArtS : 360.0f * vArtS;
      const float natH = bgSz.valid() ? static_cast<float>(bgSz.height) * vArtS : 72.0f * vArtS;

      float ovRightW = 0.0f;
      float ovBotH = 0.0f;
      computeOverlayReservedMargins(split.overlays, style, true, vArtS, ovRightW, ovBotH);

      const float cmTop = effectiveVerticalTopMargin(bgSz, split.candidateMargin.top, vArtS);
      const float baseCmBot = effectiveVerticalBottomMargin(
          bgSz, split.candidateMargin.top, split.candidateMargin.bottom, vArtS);
      const float cmBot = (ovBotH > 0.0f) ? std::max(baseCmBot, ovBotH + 4.0f * vArtS) : baseCmBot;
      const float cmLeft = static_cast<float>(split.candidateMargin.left) * vArtS;
      const float rawCmRight = static_cast<float>(split.candidateMargin.right) * vArtS;
      const float cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * vArtS)
                                ? (rawCmRight + ovRightW)
                                : rawCmRight;

      const float needCandW = cmLeft + maxSingleCandW + inlineControlsW + cmRight;
      layout.widthPx =
          std::clamp(static_cast<int>(std::ceil(std::max(natW, needCandW))), 1, maxWinW);

      candStartX = cmLeft;
      candStartY = cmTop;
      const float candsBlockH = measured.empty()
                                    ? lineH
                                    : (static_cast<float>(measured.size()) * lineH +
                                       static_cast<float>(measured.size() - 1) * vertGap);
      layout.heightPx =
          std::max(1, static_cast<int>(std::ceil(std::max(natH, candStartY + candsBlockH + cmBot))));

      if (bgSz.valid()) {
        ImagePanelDraw panel;
        panel.image = split.candidateImage;
        panel.rect = RectF{0.0f, 0.0f, static_cast<float>(layout.widthPx),
                           static_cast<float>(layout.heightPx)};
        panel.hSlice = split.candidateHorizontalSlice;
        panel.vSlice = split.candidateVerticalSlice;
        panel.srcWidth = bgSz.width;
        panel.srcHeight = bgSz.height;
        panel.artScale = vArtS;
        panel.fitMode = ImageFitMode::NineSlice;
        panel.imageScale = userImgScale;
        panel.imageOffsetX = userOffX;
        panel.imageOffsetY = userOffY;
        panel.imageOpacity = userImgOpacity;
        layout.imagePanels.push_back(std::move(panel));
      }

      panelRightMarginX = static_cast<float>(layout.widthPx) - cmRight;
      candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
      candClipBottom = std::max(candStartY + lineH, static_cast<float>(layout.heightPx) - cmBot);
      controlsBaselineY = candStartY;

      appendOverlays(layout, split.overlays, style, 0.0f, 0.0f,
                     static_cast<float>(layout.widthPx), static_cast<float>(layout.heightPx), vArtS);
    }
  } else {
    // Dual split panels: upper pinyin panel (pinyin_pic) + gap + lower candidate panel (zhongwen_pic)
    const ImageSize pySz = lookupImageSize(style, split.pinyinImage);
    const ImageSize cdSz = lookupImageSize(style, split.candidateImage);

    const bool pyCover = (split.pinyinImageMode == ImageFitMode::Cover);
    const float pyUserScale =
        pyCover ? std::clamp(split.pinyinImageScale, 0.2f, 5.0f)
                : std::clamp(split.pinyinImageScale, 0.35f, 3.0f);
    const float pyOffX = std::clamp(split.pinyinImageOffsetX, -5.0f, 5.0f);
    const float pyOffY = std::clamp(split.pinyinImageOffsetY, -5.0f, 5.0f);
    const float pyOpacity = std::clamp(split.pinyinImageOpacity, 0.05f, 1.0f);

    float pyScale = s;
    float pmLeft = 0.0f;
    float pmRight = 0.0f;
    float pyPanelW = 0.0f;
    float pyPanelH = 0.0f;
    float pyBodyTopY = 0.0f;
    if (pyCover) {
      const MarginBox effPm = effectiveCoverMargin(split.pinyinMargin, 6, 6, 12, 12);
      pmLeft = static_cast<float>(effPm.left) * s;
      pmRight = static_cast<float>(effPm.right) * s;
      pyPanelW = std::clamp(std::ceil(std::max(140.0f * s, pmLeft + preeditW + pmRight)), 1.0f,
                            static_cast<float>(maxWinW));
      pyBodyTopY = static_cast<float>(effPm.top) * s;
      pyPanelH = std::ceil(pyBodyTopY + lineH + static_cast<float>(effPm.bottom) * s);
    } else {
      const HorizontalFrameFit pyFit = fitHorizontalFrame(
          pySz, 44.0f, s * pyUserScale, lineH, split.pinyinMargin.top, split.pinyinMargin.bottom,
          /*centerInsideFrame=*/false);
      pyScale = pyFit.artScale;
      pmLeft = static_cast<float>(split.pinyinMargin.left) * pyScale;
      pmRight = static_cast<float>(split.pinyinMargin.right) * pyScale;
      const float pyNatW = pySz.valid() ? static_cast<float>(pySz.width) * pyScale : 240.0f * pyScale;
      pyPanelW = std::clamp(std::ceil(std::max(pyNatW, pmLeft + preeditW + pmRight)), 1.0f,
                            static_cast<float>(maxWinW));
      pyPanelH = std::ceil(pyFit.panelH);
      pyBodyTopY = pyFit.bodyTopY;
    }

    const bool cdCover = (split.candidateImageMode == ImageFitMode::Cover);
    const float cdUserScale =
        cdCover ? std::clamp(split.candidateImageScale, 0.2f, 5.0f)
                : std::clamp(split.candidateImageScale, 0.35f, 3.0f);
    const float cdOffX = std::clamp(split.candidateImageOffsetX, -5.0f, 5.0f);
    const float cdOffY = std::clamp(split.candidateImageOffsetY, -5.0f, 5.0f);
    const float cdOpacity = std::clamp(split.candidateImageOpacity, 0.05f, 1.0f);

    float cdScale = s;
    float cdPanelW = 0.0f;
    float cdPanelH = 0.0f;
    float cmLeft = 0.0f;
    float cmRight = 0.0f;
    float cmBot = 0.0f;
    float cdLocalStartY = 0.0f;

    if (!isVertical) {
      if (cdCover) {
        const MarginBox effCm = effectiveCoverMargin(split.candidateMargin, 8, 8, 12, 12);
        cdScale = s;
        overlayArtScale = s;
        float ovRightW = 0.0f;
        float ovBotH = 0.0f;
        computeOverlayReservedMargins(split.overlays, style, false, s, ovRightW, ovBotH);
        cmLeft = static_cast<float>(effCm.left) * s;
        const float rawCmRight = static_cast<float>(effCm.right) * s;
        cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * s)
                      ? (rawCmRight + ovRightW)
                      : rawCmRight;
        cdPanelW = std::clamp(
            std::ceil(std::max(kMinFloatWidthDp * s, cmLeft + horizCandsW + inlineControlsW + cmRight)),
            1.0f, static_cast<float>(maxWinW));
        cdLocalStartY = static_cast<float>(effCm.top) * s;
        cmBot = static_cast<float>(effCm.bottom) * s;
        cdPanelH = std::ceil(cdLocalStartY + lineH + cmBot);
      } else {
        const HorizontalFrameFit cdFit = fitHorizontalFrame(
            cdSz, 64.0f, s * cdUserScale, lineH, split.candidateMargin.top,
            split.candidateMargin.bottom, /*centerInsideFrame=*/false);
        cdScale = cdFit.artScale;
        overlayArtScale = cdScale;

        float ovRightW = 0.0f;
        float ovBotH = 0.0f;
        computeOverlayReservedMargins(split.overlays, style, false, cdScale, ovRightW, ovBotH);

        cmLeft = static_cast<float>(split.candidateMargin.left) * cdScale;
        const float rawCmRight = static_cast<float>(split.candidateMargin.right) * cdScale;
        cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * cdScale)
                      ? (rawCmRight + ovRightW)
                      : rawCmRight;
        const float cdNatW = cdSz.valid() ? static_cast<float>(cdSz.width) * cdScale : 360.0f * cdScale;
        cdPanelW = std::clamp(
            std::ceil(std::max(cdNatW, cmLeft + horizCandsW + inlineControlsW + cmRight)), 1.0f,
            static_cast<float>(maxWinW));
        cdPanelH = std::ceil(cdFit.panelH);
        cdLocalStartY = cdFit.bodyTopY;
        cmBot = std::max(0.0f, cdPanelH - (cdLocalStartY + lineH));
      }
    } else if (cdCover) {
      const MarginBox effCm = effectiveCoverMargin(split.candidateMargin, 8, 8, 12, 12);
      cdScale = s;
      overlayArtScale = s;
      float ovRightW = 0.0f;
      float ovBotH = 0.0f;
      computeOverlayReservedMargins(split.overlays, style, true, s, ovRightW, ovBotH);

      const float cmTop = static_cast<float>(effCm.top) * s;
      const float baseCmBot = static_cast<float>(effCm.bottom) * s;
      cmBot = (ovBotH > 0.0f) ? std::max(baseCmBot, ovBotH + 4.0f * s) : baseCmBot;
      cmLeft = static_cast<float>(effCm.left) * s;
      const float rawCmRight = static_cast<float>(effCm.right) * s;
      cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * s)
                    ? (rawCmRight + ovRightW)
                    : rawCmRight;
      const float candsBlockH = measured.empty()
                                    ? lineH
                                    : (static_cast<float>(measured.size()) * lineH +
                                       static_cast<float>(measured.size() - 1) * vertGap);
      cdPanelW = std::clamp(
          std::ceil(std::max(kMinVerticalWidthDp * s,
                             cmLeft + maxSingleCandW + inlineControlsW + cmRight)),
          1.0f, static_cast<float>(maxWinW));
      cdPanelH = std::ceil(cmTop + candsBlockH + cmBot);
      cdLocalStartY = cmTop;
    } else {
      cdScale = s * cdUserScale;
      overlayArtScale = cdScale;
      float ovRightW = 0.0f;
      float ovBotH = 0.0f;
      computeOverlayReservedMargins(split.overlays, style, true, cdScale, ovRightW, ovBotH);

      const float cmTop = effectiveVerticalTopMargin(cdSz, split.candidateMargin.top, cdScale);
      const float baseCmBot = effectiveVerticalBottomMargin(
          cdSz, split.candidateMargin.top, split.candidateMargin.bottom, cdScale);
      cmBot = (ovBotH > 0.0f) ? std::max(baseCmBot, ovBotH + 4.0f * cdScale) : baseCmBot;
      cmLeft = static_cast<float>(split.candidateMargin.left) * cdScale;
      const float rawCmRight = static_cast<float>(split.candidateMargin.right) * cdScale;
      cmRight = (ovRightW > 0.0f && rawCmRight < ovRightW + 16.0f * cdScale)
                    ? (rawCmRight + ovRightW)
                    : rawCmRight;
      const float cdNatW = cdSz.valid() ? static_cast<float>(cdSz.width) * cdScale : 360.0f * cdScale;
      const float cdNatH = cdSz.valid() ? static_cast<float>(cdSz.height) * cdScale : 64.0f * cdScale;
      const float candsBlockH = measured.empty()
                                    ? lineH
                                    : (static_cast<float>(measured.size()) * lineH +
                                       static_cast<float>(measured.size() - 1) * vertGap);
      cdPanelW = std::clamp(
          std::ceil(std::max(cdNatW, cmLeft + maxSingleCandW + inlineControlsW + cmRight)), 1.0f,
          static_cast<float>(maxWinW));
      cdPanelH = std::ceil(std::max(cdNatH, cmTop + candsBlockH + cmBot));
      cdLocalStartY = cmTop;
    }

    const float winGap = static_cast<float>(split.windowGap) * s;
    layout.widthPx = std::max(1, static_cast<int>(std::ceil(std::max(pyPanelW, cdPanelW))));
    layout.heightPx = std::max(1, static_cast<int>(std::ceil(pyPanelH + winGap + cdPanelH)));

    if (pySz.valid()) {
      ImagePanelDraw panel;
      panel.image = split.pinyinImage;
      panel.rect = RectF{0.0f, 0.0f, pyPanelW, pyPanelH};
      panel.hSlice = split.pinyinHorizontalSlice;
      panel.vSlice = split.pinyinVerticalSlice;
      panel.srcWidth = pySz.width;
      panel.srcHeight = pySz.height;
      panel.artScale = pyScale;
      panel.fitMode = split.pinyinImageMode;
      panel.imageScale = pyUserScale;
      panel.imageOffsetX = pyOffX;
      panel.imageOffsetY = pyOffY;
      panel.imageOpacity = pyOpacity;
      panel.clipRadiusPx = layout.boardRadiusPx;
      panel.fillBackdropArgb = layout.backdropArgb;
      panel.borderArgb = layout.borderArgb;
      panel.borderWidthPx = layout.borderWidthPx;
      layout.imagePanels.push_back(std::move(panel));
    }
    const float cdTop = pyPanelH + winGap;
    if (cdSz.valid()) {
      ImagePanelDraw panel;
      panel.image = split.candidateImage;
      panel.rect = RectF{0.0f, cdTop, cdPanelW, cdTop + cdPanelH};
      panel.hSlice = split.candidateHorizontalSlice;
      panel.vSlice = split.candidateVerticalSlice;
      panel.srcWidth = cdSz.width;
      panel.srcHeight = cdSz.height;
      panel.artScale = cdScale;
      panel.fitMode = split.candidateImageMode;
      panel.imageScale = cdUserScale;
      panel.imageOffsetX = cdOffX;
      panel.imageOffsetY = cdOffY;
      panel.imageOpacity = cdOpacity;
      panel.clipRadiusPx = layout.boardRadiusPx;
      panel.fillBackdropArgb = layout.backdropArgb;
      panel.borderArgb = layout.borderArgb;
      panel.borderWidthPx = layout.borderWidthPx;
      layout.imagePanels.push_back(std::move(panel));
    }

    const float pyRight = std::max(pmLeft, pyPanelW - pmRight);
    layout.preeditRect = {pmLeft, pyBodyTopY, pyRight, pyBodyTopY + lineH};
    layout.fittedPreedit =
        tailFitPreedit(state.preedit, std::max(0.0f, pyRight - pmLeft), measurer);

    candStartX = cmLeft;
    candStartY = cdTop + cdLocalStartY;
    panelRightMarginX = cdPanelW - cmRight;
    candClipRight = std::max(cmLeft, panelRightMarginX - inlineControlsW);
    candClipBottom = std::max(candStartY + lineH, cdTop + cdPanelH - cmBot);
    controlsBaselineY = candStartY;

    appendOverlays(layout, split.overlays, style, 0.0f, cdTop, cdPanelW, cdPanelH, cdScale);
  }

  // Place prev/next & optional language badge
  if (showArrows) {
    if (!arrowsAutoPlaced) {
      const float px = static_cast<float>(prevSpec.x) * overlayArtScale;
      const float py = static_cast<float>(prevSpec.y) * overlayArtScale;
      const float nx = static_cast<float>(nextSpec.x) * overlayArtScale;
      const float ny = static_cast<float>(nextSpec.y) * overlayArtScale;
      const float btnScale = overlayArtScale / std::max(0.01f, s);
      layout.prevRect = {px, py, px + prevW * btnScale, py + prevH * btnScale};
      layout.nextRect = {nx, ny, nx + nextW * btnScale, ny + nextH * btnScale};
      if (showLang) {
        layout.langRect = {panelRightMarginX - langW, controlsBaselineY, panelRightMarginX,
                           controlsBaselineY + lineH};
      }
    } else {
      float right = panelRightMarginX;
      if (showLang) {
        layout.langRect = {right - langW, controlsBaselineY, right, controlsBaselineY + lineH};
        right = layout.langRect.left - 6.0f * s;
      }
      const float centerY = controlsBaselineY + lineH * 0.5f;
      layout.nextRect = {right - nextW, centerY - nextH * 0.5f, right, centerY + nextH * 0.5f};
      right = layout.nextRect.left - arrowGap;
      layout.prevRect = {right - prevW, centerY - prevH * 0.5f, right, centerY + prevH * 0.5f};
    }
  } else if (showLang) {
    layout.langRect = {panelRightMarginX - langW, controlsBaselineY, panelRightMarginX,
                       controlsBaselineY + lineH};
  }

  const float effPillPadH = isVertical ? pillPadH : std::min(pillPadH, std::max(0.0f, candGap * 0.45f));
  layout.candidatesClipRect = {std::max(0.0f, candStartX - effPillPadH),
                               std::max(0.0f, candStartY - 2.0f * s),
                               std::min(static_cast<float>(layout.widthPx),
                                        (isVertical ? panelRightMarginX : candClipRight) + effPillPadH),
                               std::min(static_cast<float>(layout.heightPx), candClipBottom + 2.0f * s)};

  // Populate candidate slots
  const uint32_t effectiveHighlightBg =
      (cfg.colorPill != 0) ? cfg.colorPill : disp.highlightBgColor;
  const bool drawFirstPill = disp.highlightFirstPill || (effectiveHighlightBg != 0) ||
                             (useCombined && !combined.highlightImage.empty());

  if (!isVertical) {
    float x = candStartX;
    for (size_t i = 0; i < measured.size(); ++i) {
      const auto& mc = measured[i];
      if (i > 0 && x + mc.totalWidth > candClipRight + 2.0f) {
        break;
      }
      const float slotRight = std::min(x + mc.totalWidth, candClipRight);
      const bool isHovered = (hovered.kind == PopupHitKind::Slot && hovered.slotIndex == mc.index);
      const bool isPressed = (pressed.kind == PopupHitKind::Slot && pressed.slotIndex == mc.index);
      const bool isActive = (mc.index == activeIndex);

      SlotLayout slot;
      slot.index = mc.index;
      slot.bounds = {x - effPillPadH, candStartY - 2.0f * s, slotRight + effPillPadH,
                     candStartY + lineH + 2.0f * s};
      slot.pillRect = slot.bounds;
      slot.numberLabel = mc.numberLabel;
      slot.text = mc.text;
      slot.comment = mc.comment;
      slot.isBold = isActive && disp.firstBold;
      slot.strong = isActive || isHovered || isPressed;
      slot.pillRadiusPx = pillRadius;

      if (isActive && drawFirstPill) {
        slot.pillFillArgb = effectiveHighlightBg;
        if (useCombined && !combined.highlightImage.empty()) {
          slot.highlightImage = combined.highlightImage;
          slot.highlightSlice = combined.highlightSlice;
        }
      } else if (isHovered || isPressed) {
        slot.pillFillArgb = disp.hoverPillColor;
      }

      slot.textArgb = isActive ? firstCol : candCol;
      slot.numArgb = isActive ? firstNumCol : numCol;
      slot.commentArgb = commentCol;

      float cx = x;
      if (!mc.numberLabel.empty()) {
        slot.numberRect = {cx, candStartY, cx + mc.numberWidth + 2.0f, candStartY + lineH};
        cx += mc.numberWidth;
      }
      slot.textRect = {cx, candStartY, std::min(slotRight, cx + mc.textWidth + 2.0f),
                       candStartY + lineH};
      if (!mc.comment.empty()) {
        const float commentLeft = cx + mc.textWidth + commentGap;
        slot.commentRect = {commentLeft, candStartY, slotRight, candStartY + lineH};
      }

      layout.slots.push_back(std::move(slot));
      x += mc.totalWidth + candGap;
    }
  } else {
    float y = candStartY;
    const bool controlsShareFirstRow =
        (std::abs(controlsBaselineY - candStartY) < 1.0f) && (inlineControlsW > 0.0f);
    for (size_t i = 0; i < measured.size(); ++i) {
      const auto& mc = measured[i];
      const bool isHovered = (hovered.kind == PopupHitKind::Slot && hovered.slotIndex == mc.index);
      const bool isPressed = (pressed.kind == PopupHitKind::Slot && pressed.slotIndex == mc.index);
      const bool isActive = (mc.index == activeIndex);
      const float rowRight = (i == 0 && controlsShareFirstRow) ? candClipRight : panelRightMarginX;

      SlotLayout slot;
      slot.index = mc.index;
      slot.bounds = {candStartX - pillPadH, y - 1.0f * s, rowRight,
                     y + lineH + 1.0f * s};
      slot.pillRect = slot.bounds;
      slot.numberLabel = mc.numberLabel;
      slot.text = mc.text;
      slot.comment = mc.comment;
      slot.isBold = isActive && disp.firstBold;
      slot.strong = isActive || isHovered || isPressed;
      slot.pillRadiusPx = pillRadius;

      if (isActive && drawFirstPill) {
        slot.pillFillArgb = effectiveHighlightBg;
        if (useCombined && !combined.highlightImage.empty()) {
          slot.highlightImage = combined.highlightImage;
          slot.highlightSlice = combined.highlightSlice;
        }
      } else if (isHovered || isPressed) {
        slot.pillFillArgb = disp.hoverPillColor;
      }

      slot.textArgb = isActive ? firstCol : candCol;
      slot.numArgb = isActive ? firstNumCol : numCol;
      slot.commentArgb = commentCol;

      float cx = candStartX;
      if (!mc.numberLabel.empty()) {
        slot.numberRect = {cx, y, std::min(rowRight, cx + mc.numberWidth + 2.0f), y + lineH};
        cx += mc.numberWidth;
      }
      slot.textRect = {cx, y, std::min(rowRight, cx + mc.textWidth + 2.0f), y + lineH};
      if (!mc.comment.empty()) {
        const float commentLeft = cx + mc.textWidth + commentGap;
        if (commentLeft < rowRight) {
          slot.commentRect = {commentLeft, y, rowRight, y + lineH};
        }
      }

      layout.slots.push_back(std::move(slot));
      y += lineH + vertGap;
    }
  }

  // Apply optional user-dragged image offsets for NineSlice panels cleanly without clipping.
  applyNineSlicePanelOffsets(layout);

  // Query vertical opaque bounds [minTop, maxBot) across all rendered panels and overlays
  // intersecting the destination horizontal range [qx0, qx1).
  auto accumulateOpaqueInBand = [&](float qx0, float qx1, float& outMinTop, float& outMaxBot,
                                    bool& outFound) {
    if (qx1 <= qx0) return;

    auto scanSrcCols = [](const ImageSize& sz, int col0, int col1, float& outMinSy,
                          float& outMaxSy) -> bool {
      if (col1 <= col0) return false;
      if (sz.hasColOpaqueProfile()) {
        int minSy = sz.height;
        int maxSy = 0;
        for (int c = col0; c < col1; ++c) {
          const int t = sz.colOpaqueTop[static_cast<size_t>(c)];
          const int b = sz.colOpaqueBottom[static_cast<size_t>(c)];
          if (t < b) {
            if (t < minSy) minSy = t;
            if (b > maxSy) maxSy = b;
          }
        }
        if (minSy < maxSy) {
          outMinSy = static_cast<float>(minSy);
          outMaxSy = static_cast<float>(maxSy);
          return true;
        }
        return false;
      }
      const int oL = sz.effOpaqueLeft();
      const int oR = sz.effOpaqueRight();
      if (col1 <= oL || col0 >= oR) return false;
      const int oT = sz.effOpaqueTop();
      const int oB = sz.effOpaqueBottom();
      if (oT >= oB) return false;
      outMinSy = static_cast<float>(oT);
      outMaxSy = static_cast<float>(oB);
      return true;
    };

    for (const auto& p : layout.imagePanels) {
      if (p.rect.empty()) continue;
      if (p.fitMode == ImageFitMode::Cover) {
        if (qx1 > p.rect.left && qx0 < p.rect.right) {
          outMinTop = std::min(outMinTop, p.rect.top);
          outMaxBot = std::max(outMaxBot, p.rect.bottom);
          outFound = true;
        }
        continue;
      }
      const ImageSize sz = lookupImageSize(style, p.image);
      if (!sz.valid()) continue;

      const float pScale = (p.artScale > 0.0f) ? p.artScale : s;
      const float sw = static_cast<float>(sz.width);
      const float sh = static_cast<float>(sz.height);
      float sl = static_cast<float>(std::max(0, p.hSlice.start));
      float sr = static_cast<float>(std::max(0, p.hSlice.end));
      if (sl + sr >= sw && (sl + sr) > 0.0f) {
        const float k = std::max(0.0f, sw - 1.0f) / (sl + sr);
        sl *= k;
        sr *= k;
      }
      float st = static_cast<float>(std::max(0, p.vSlice.start));
      float sb = static_cast<float>(std::max(0, p.vSlice.end));
      if (st + sb >= sh && (st + sb) > 0.0f) {
        const float k = std::max(0.0f, sh - 1.0f) / (st + sb);
        st *= k;
        sb *= k;
      }

      const float x0 = std::floor(p.rect.left);
      const float y0 = std::floor(p.rect.top);
      const float x3 = std::ceil(p.rect.right);
      const float y3 = std::ceil(p.rect.bottom);
      const float dw = std::max(0.0f, x3 - x0);
      const float dh = std::max(0.0f, y3 - y0);
      if (dw <= 0.0f || dh <= 0.0f) continue;

      const float dl = std::min(std::round(sl * pScale), dw);
      const float dr = std::min(std::round(sr * pScale), std::max(0.0f, dw - dl));
      const float dt = std::min(std::round(st * pScale), dh);
      const float db = std::min(std::round(sb * pScale), std::max(0.0f, dh - dt));
      const float smw = std::max(0.0f, sw - sl - sr);
      const float smh = std::max(0.0f, sh - st - sb);
      const float dmw = std::max(0.0f, dw - dl - dr);
      const float dmh = std::max(0.0f, dh - dt - db);

      float panelMinSy = sh;
      float panelMaxSy = 0.0f;
      bool panelFound = false;

      auto queryHSeg = [&](float dstA, float dstB, float srcA, float srcB, bool isTileMid) {
        if (dstB <= dstA || srcB <= srcA) return;
        const float ix0 = std::max(qx0, dstA);
        const float ix1 = std::min(qx1, dstB);
        if (ix1 <= ix0) return;

        int col0 = 0;
        int col1 = 0;
        if (isTileMid) {
          col0 = std::clamp(static_cast<int>(std::floor(srcA)), 0, sz.width - 1);
          col1 = std::clamp(static_cast<int>(std::ceil(srcB)), col0 + 1, sz.width);
        } else {
          const float dstW = dstB - dstA;
          const float srcW = srcB - srcA;
          const float fx0 = srcA + ((ix0 - dstA) / dstW) * srcW;
          const float fx1 = srcA + ((ix1 - dstA) / dstW) * srcW;
          col0 = std::clamp(static_cast<int>(std::floor(fx0)), 0, sz.width - 1);
          col1 = std::clamp(static_cast<int>(std::ceil(fx1)), col0 + 1, sz.width);
        }
        float segMinSy = sh;
        float segMaxSy = 0.0f;
        if (scanSrcCols(sz, col0, col1, segMinSy, segMaxSy)) {
          panelMinSy = std::min(panelMinSy, segMinSy);
          panelMaxSy = std::max(panelMaxSy, segMaxSy);
          panelFound = true;
        }
      };

      queryHSeg(x0, x0 + dl, 0.0f, sl, /*isTileMid=*/false);
      queryHSeg(x0 + dl, x0 + dl + dmw, sl, sw - sr,
                /*isTileMid=*/(p.hSlice.mode == SliceMode::Tile && smw > 1.5f));
      queryHSeg(x3 - dr, x3, sw - sr, sw, /*isTileMid=*/false);

      if (panelFound && panelMinSy < panelMaxSy) {
        auto mapNineSliceY = [&](float sy) -> float {
          if (sy <= st) {
            return (st > 0.0f) ? (y0 + (sy / st) * dt) : y0;
          }
          if (sy <= sh - sb) {
            return (smh > 0.0f) ? (y0 + dt + ((sy - st) / smh) * dmh) : (y0 + dt);
          }
          return (sb > 0.0f) ? ((y3 - db) + ((sy - (sh - sb)) / sb) * db) : y3;
        };
        const float oT = std::clamp(mapNineSliceY(panelMinSy), y0, y3);
        const float oB = std::clamp(mapNineSliceY(panelMaxSy), oT, y3);
        outMinTop = std::min(outMinTop, oT);
        outMaxBot = std::max(outMaxBot, oB);
        outFound = true;
      }
    }

    for (const auto& ov : layout.overlays) {
      if (ov.rect.empty()) continue;
      const ImageSize sz = lookupImageSize(style, ov.image);
      if (!sz.valid()) continue;
      const float ix0 = std::max(qx0, ov.rect.left);
      const float ix1 = std::min(qx1, ov.rect.right);
      if (ix1 <= ix0) continue;

      const float ovW = ov.rect.width();
      const float u0 = (ix0 - ov.rect.left) / ovW;
      const float u1 = (ix1 - ov.rect.left) / ovW;
      const int col0 = std::clamp(static_cast<int>(std::floor(u0 * sz.width)), 0, sz.width - 1);
      const int col1 = std::clamp(static_cast<int>(std::ceil(u1 * sz.width)), col0 + 1, sz.width);

      float minSy = static_cast<float>(sz.height);
      float maxSy = 0.0f;
      if (scanSrcCols(sz, col0, col1, minSy, maxSy) && minSy < maxSy) {
        const float oT = std::clamp(
            ov.rect.top + (minSy / static_cast<float>(sz.height)) * ov.rect.height(), ov.rect.top,
            ov.rect.bottom);
        const float oB = std::clamp(
            ov.rect.top + (maxSy / static_cast<float>(sz.height)) * ov.rect.height(), oT,
            ov.rect.bottom);
        outMinTop = std::min(outMinTop, oT);
        outMaxBot = std::max(outMaxBot, oB);
        outFound = true;
      }
    }
  };

  float minOpaqueLeft = static_cast<float>(layout.widthPx);
  float maxOpaqueRight = 0.0f;
  bool hasHorizOpaque = false;
  for (const auto& p : layout.imagePanels) {
    if (p.rect.empty()) continue;
    if (p.fitMode == ImageFitMode::Cover) {
      minOpaqueLeft = std::min(minOpaqueLeft, p.rect.left);
      maxOpaqueRight = std::max(maxOpaqueRight, p.rect.right);
      hasHorizOpaque = true;
      continue;
    }
    const ImageSize sz = lookupImageSize(style, p.image);
    if (!sz.valid()) continue;
    const float imgScale = (p.artScale > 0.0f) ? p.artScale : s;
    const float oL =
        std::clamp(p.rect.left + static_cast<float>(sz.effOpaqueLeft()) * imgScale, p.rect.left,
                   p.rect.right);
    const float rightPad =
        static_cast<float>(std::max(0, sz.width - sz.effOpaqueRight())) * imgScale;
    const float oR = std::clamp(p.rect.right - rightPad, oL, p.rect.right);
    minOpaqueLeft = std::min(minOpaqueLeft, oL);
    maxOpaqueRight = std::max(maxOpaqueRight, oR);
    hasHorizOpaque = true;
  }
  for (const auto& ov : layout.overlays) {
    if (ov.rect.empty()) continue;
    const ImageSize sz = lookupImageSize(style, ov.image);
    if (!sz.valid()) continue;
    const float oL =
        std::clamp(ov.rect.left + static_cast<float>(sz.effOpaqueLeft()) * overlayArtScale,
                   ov.rect.left, ov.rect.right);
    const float rightPad =
        static_cast<float>(std::max(0, sz.width - sz.effOpaqueRight())) * overlayArtScale;
    const float oR = std::clamp(ov.rect.right - rightPad, oL, ov.rect.right);
    minOpaqueLeft = std::min(minOpaqueLeft, oL);
    maxOpaqueRight = std::max(maxOpaqueRight, oR);
    hasHorizOpaque = true;
  }

  float globalMinTop = static_cast<float>(layout.heightPx);
  float globalMaxBot = 0.0f;
  bool hasOpaqueBounds = false;
  accumulateOpaqueInBand(-1e6f, 1e6f, globalMinTop, globalMaxBot, hasOpaqueBounds);

  const int anchorLeftPx =
      hasHorizOpaque ? static_cast<int>(std::floor(std::max(0.0f, minOpaqueLeft))) : 0;
  const int globalTopPx =
      hasOpaqueBounds ? static_cast<int>(std::floor(std::max(0.0f, globalMinTop))) : 0;
  const int globalBotPadPx =
      hasOpaqueBounds
          ? static_cast<int>(
                std::floor(std::max(0.0f, static_cast<float>(layout.heightPx) - globalMaxBot)))
          : 0;

  const LONG targetLeft = computePopupWindowLeft(
      state.caretRect, layout.widthPx, anchorLeftPx, workArea, style.skin.metrics, dpiScale);
  const float opaqueW = (hasHorizOpaque && maxOpaqueRight > minOpaqueLeft)
                            ? std::max(1.0f, maxOpaqueRight - minOpaqueLeft)
                            : static_cast<float>(layout.widthPx);
  const float rightPad =
      std::clamp(opaqueW * 0.30f, std::min(opaqueW, 24.0f * dpiScale), 96.0f * dpiScale);
  const float caretLocalRight =
      static_cast<float>(std::max<int32_t>(state.caretRect.right, state.caretRect.left + 1) -
                         targetLeft);
  const float avoidX0 = 0.0f;
  const float avoidX1 =
      std::clamp(std::max(static_cast<float>(anchorLeftPx), caretLocalRight) + rightPad, 1.0f,
                 static_cast<float>(layout.widthPx));

  float localMinTop = static_cast<float>(layout.heightPx);
  float localMaxBot = 0.0f;
  bool hasLocalOpaque = false;
  accumulateOpaqueInBand(avoidX0, avoidX1, localMinTop, localMaxBot, hasLocalOpaque);

  const int avoidTopPx =
      hasLocalOpaque ? std::max(globalTopPx,
                                static_cast<int>(std::floor(std::max(0.0f, localMinTop))))
                     : globalTopPx;
  const int avoidBotPadPx =
      hasLocalOpaque
          ? std::max(globalBotPadPx,
                     static_cast<int>(std::floor(
                         std::max(0.0f, static_cast<float>(layout.heightPx) - localMaxBot))))
          : globalBotPadPx;

  layout.windowRect = computePopupWindowRectAnchoredLocal(
      state.caretRect, layout.widthPx, layout.heightPx, anchorLeftPx, globalTopPx, globalBotPadPx,
      avoidTopPx, avoidBotPadPx, workArea, style.skin.metrics, dpiScale);

  return layout;
}

}  // namespace

LONG computePopupWindowLeft(const ipc::WireRect& caret,
                            int widthPx,
                            int anchorLeftPx,
                            const RECT& workArea,
                            const zg::CandidateLookMetrics& metrics,
                            float scale) {
  const int w = std::max(1, widthPx);
  const int aLeft = std::clamp(anchorLeftPx, 0, std::max(0, w - 1));
  const LONG margin = static_cast<LONG>(std::lround(metrics.floatMarginDp * scale));
  const LONG workLeft = workArea.left;
  const LONG workRight = std::max(workLeft + w, workArea.right);
  const LONG maxLeft = std::max(workLeft, workRight - w);
  const LONG minLeft = (aLeft > 0) ? workLeft : std::min(workLeft + margin, maxLeft);
  const LONG effMaxLeft = std::max(minLeft, workRight - margin - w);
  return std::clamp(static_cast<LONG>(caret.left) - aLeft, minLeft, effMaxLeft);
}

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
                                         float scale) {
  const int w = std::max(1, widthPx);
  const int h = std::max(1, heightPx);
  const int gTop = std::clamp(globalTopPx, 0, std::max(0, h - 1));
  const int gBotPad = std::clamp(globalBottomPadPx, 0, std::max(0, h - gTop - 1));
  const int aTop = std::clamp(avoidTopPx, gTop, std::max(gTop, h - 1));
  const int aBotPad = std::clamp(avoidBottomPadPx, gBotPad, std::max(gBotPad, h - 1));

  const LONG margin = static_cast<LONG>(std::lround(metrics.floatMarginDp * scale));
  const LONG gap = static_cast<LONG>(std::lround(metrics.floatGapDp * scale));

  const LONG workTop = workArea.top;
  const LONG workBottom = std::max(workTop + h, workArea.bottom);
  const LONG maxTop = std::max(workTop, workBottom - h);
  const LONG minTop = (gTop > 0) ? workTop : std::min(workTop + margin, maxTop);
  const LONG effMaxTop = (gBotPad > 0) ? maxTop : std::max(minTop, workBottom - margin - h);

  // Align the local caret-zone opaque top edge below the caret, while keeping global
  // artwork within workArea bounds (top >= minTop, bottom - gBotPad <= workBottom - margin).
  const LONG belowTop = std::max(minTop, static_cast<LONG>(caret.bottom) + gap - aTop);
  const LONG aboveTop = static_cast<LONG>(caret.top) - gap - (h - aBotPad);
  LONG top = belowTop;
  if (belowTop + h - gBotPad > workBottom - margin) {
    if (aboveTop + gTop >= workTop + margin) {
      top = aboveTop;
    } else {
      top = workBottom - margin - h + gBotPad;
    }
  }
  top = std::clamp(top, minTop, effMaxTop);

  const LONG left =
      computePopupWindowLeft(caret, w, anchorLeftPx, workArea, metrics, scale);

  return RECT{left, top, left + w, top + h};
}

RECT computePopupWindowRectAnchored(const ipc::WireRect& caret,
                                    int widthPx,
                                    int heightPx,
                                    int anchorLeftPx,
                                    int anchorTopPx,
                                    int anchorBottomPadPx,
                                    const RECT& workArea,
                                    const zg::CandidateLookMetrics& metrics,
                                    float scale) {
  return computePopupWindowRectAnchoredLocal(caret, widthPx, heightPx, anchorLeftPx, anchorTopPx,
                                              anchorBottomPadPx, anchorTopPx, anchorBottomPadPx,
                                              workArea, metrics, scale);
}

RECT computePopupWindowRect(const ipc::WireRect& caret,
                            int widthPx,
                            int heightPx,
                            const RECT& workArea,
                            const zg::CandidateLookMetrics& metrics,
                            float scale) {
  return computePopupWindowRectAnchored(caret, widthPx, heightPx, 0, 0, 0, workArea, metrics,
                                        scale);
}

std::string tailFitPreedit(std::string_view preeditUtf8,
                           float maxWidthPx,
                           const ITextMeasurer& measurer) {
  if (preeditUtf8.empty() || maxWidthPx <= 0.0f) {
    return {};
  }
  if (measurer.measureWidth(preeditUtf8, PopupFontRole::Preedit) <= maxWidthPx) {
    return std::string(preeditUtf8);
  }
  const float ellipsisW = measurer.measureWidth(kEllipsisUtf8, PopupFontRole::Preedit);
  const float room = maxWidthPx - ellipsisW;
  if (room <= 0.0f) {
    return std::string(kEllipsisUtf8);
  }
  // Collect UTF-8 codepoint start offsets and binary search for the longest fitting tail.
  std::vector<size_t> offsets;
  offsets.reserve(preeditUtf8.size() + 1);
  for (size_t i = 0; i < preeditUtf8.size(); ++i) {
    if ((static_cast<unsigned char>(preeditUtf8[i]) & 0xC0u) != 0x80u) {
      offsets.push_back(i);
    }
  }
  offsets.push_back(preeditUtf8.size());

  size_t lo = 0;
  size_t hi = offsets.size() - 1;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (measurer.measureWidth(preeditUtf8.substr(offsets[mid]), PopupFontRole::Preedit) <= room) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  std::string out(kEllipsisUtf8);
  out.append(preeditUtf8.substr(offsets[lo]));
  return out;
}

std::string formatCandidateNumber(int oneBasedIndex, std::string_view format) {
  if (format == "none") {
    return {};
  }
  std::string num = std::to_string(oneBasedIndex);
  if (format == "dot") {
    num.push_back('.');
  } else if (format == "comma") {
    num.append("\xE3\x80\x81");  // 、
  }
  return num;
}

RectF computeCoverImageDrawRect(const RectF& panelRect,
                                float srcWidth,
                                float srcHeight,
                                float imageScale,
                                float imageOffsetX,
                                float imageOffsetY) {
  const float panelW = panelRect.width();
  const float panelH = panelRect.height();
  if (panelW <= 0.0f || panelH <= 0.0f || srcWidth <= 0.0f || srcHeight <= 0.0f) {
    return panelRect;
  }
  const float safeScale =
      (std::isfinite(imageScale) && imageScale > 0.0f) ? std::clamp(imageScale, 0.2f, 5.0f) : 1.0f;
  const float safeOffX = std::isfinite(imageOffsetX) ? std::clamp(imageOffsetX, -5.0f, 5.0f) : 0.0f;
  const float safeOffY = std::isfinite(imageOffsetY) ? std::clamp(imageOffsetY, -5.0f, 5.0f) : 0.0f;
  const float baseScale = std::max(panelW / srcWidth, panelH / srcHeight);
  const float effScale = baseScale * safeScale;
  const float drawW = srcWidth * effScale;
  const float drawH = srcHeight * effScale;
  const float drawX = panelRect.left + (panelW - drawW) * 0.5f + safeOffX * drawW;
  const float drawY = panelRect.top + (panelH - drawH) * 0.5f + safeOffY * drawH;
  return RectF{drawX, drawY, drawX + drawW, drawY + drawH};
}

PopupLayout computePopupLayout(const PopupState& state,
                               const zg::SkinTokens& skin,
                               UINT dpi,
                               const RECT& workArea,
                               const ITextMeasurer& measurer,
                               PopupHitTarget hovered,
                               PopupHitTarget pressed) {
  PopupStyleContext ctx;
  ctx.skin = skin;
  ctx.config = SkinConfig{};
  ctx.package = nullptr;
  ctx.imageSizes = nullptr;
  return computeM3Layout(state, ctx, dpi, workArea, measurer, hovered, pressed);
}

bool resolvePopupIsVertical(const SkinConfig& cfg, const SkinPackage* pkg) {
  bool isVertical = (cfg.orientation == "vertical");
  if (pkg == nullptr || !pkg->hasAnyCandidateImage()) {
    return isVertical;
  }
  const CombinedScheme& h1 = pkg->horizontalCombined;
  const SplitScheme& h2 = pkg->horizontalSplit;
  const CombinedScheme& v1 = pkg->verticalCombined;
  const SplitScheme& v2 = pkg->verticalSplit;
  if (isVertical && !v1.hasImage() && !v2.hasCandidateImage()) {
    if (!(h1.hasImage() && h1.imageMode == ImageFitMode::Cover) &&
        (h1.hasImage() || h2.hasCandidateImage())) {
      isVertical = false;
    }
  } else if (!isVertical && !h1.hasImage() && !h2.hasCandidateImage()) {
    if (!(v1.hasImage() && v1.imageMode == ImageFitMode::Cover) &&
        (v1.hasImage() || v2.hasCandidateImage())) {
      isVertical = true;
    }
  }
  return isVertical;
}

PopupLayout computePopupLayoutStyled(const PopupState& state,
                                     const PopupStyleContext& style,
                                     UINT dpi,
                                     const RECT& workArea,
                                     const ITextMeasurer& measurer,
                                     PopupHitTarget hovered,
                                     PopupHitTarget pressed) {
  if (style.package != nullptr && style.package->hasAnyCandidateImage()) {
    return computeImageSkinnedLayout(state, style, dpi, workArea, measurer, hovered, pressed);
  }
  return computeM3Layout(state, style, dpi, workArea, measurer, hovered, pressed);
}

PopupHitTarget hitTestPopup(const PopupLayout& layout, float xPx, float yPx) {
  if (layout.showPageArrows && layout.prevRect.contains(xPx, yPx)) {
    return {PopupHitKind::Prev, -1};
  }
  if (layout.showPageArrows && layout.nextRect.contains(xPx, yPx)) {
    return {PopupHitKind::Next, -1};
  }
  if (layout.showLangControl && layout.langRect.contains(xPx, yPx)) {
    return {PopupHitKind::Language, -1};
  }
  for (const auto& slot : layout.slots) {
    if (slot.bounds.contains(xPx, yPx)) {
      return {PopupHitKind::Slot, slot.index};
    }
  }
  return {};
}

}  // namespace zg::server
