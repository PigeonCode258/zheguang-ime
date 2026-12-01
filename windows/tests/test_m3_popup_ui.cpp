// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "animated_bitmap.h"
#include "d2d_popup_layout.h"
#include "d2d_status_bar.h"
#include "skin_settings.h"

#define ZG_CHECK(expr)                                                     \
  do {                                                                     \
    if (!(expr)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
      throw std::runtime_error(#expr);                                     \
    }                                                                      \
  } while (0)

using namespace zg::server;

namespace {

size_t utf8CodepointsCount(std::string_view s) {
  size_t count = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0u) != 0x80u) {
      ++count;
    }
  }
  return count;
}

bool isValidUtf8(std::string_view s) {
  size_t i = 0;
  while (i < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    size_t len = 1;
    if ((c & 0x80u) == 0u) {
      len = 1;
    } else if ((c & 0xE0u) == 0xC0u) {
      len = 2;
    } else if ((c & 0xF0u) == 0xE0u) {
      len = 3;
    } else if ((c & 0xF8u) == 0xF0u) {
      len = 4;
    } else {
      return false;
    }
    if (i + len > s.size()) {
      return false;
    }
    for (size_t j = 1; j < len; ++j) {
      if ((static_cast<unsigned char>(s[i + j]) & 0xC0u) != 0x80u) {
        return false;
      }
    }
    i += len;
  }
  return true;
}

class MockMeasurer final : public ITextMeasurer {
 public:
  explicit MockMeasurer(float scale = 1.0f) : scale_(scale) {}

  float measureWidth(std::string_view utf8, PopupFontRole role) const override {
    if (utf8.empty()) {
      return 0.0f;
    }
    float perChar = 9.0f;
    switch (role) {
      case PopupFontRole::Preedit:
        perChar = 8.0f;
        break;
      case PopupFontRole::CandidateNormal:
      case PopupFontRole::CandidateBold:
        // Approximate 17sp CJK vs ASCII
        perChar = (static_cast<unsigned char>(utf8[0]) >= 0x80u) ? 17.0f : 10.0f;
        break;
      case PopupFontRole::Number:
        perChar = 7.0f;
        break;
      case PopupFontRole::Comment:
        perChar = 6.0f;
        break;
      case PopupFontRole::Control:
        perChar = 15.0f;
        break;
    }
    return static_cast<float>(utf8CodepointsCount(utf8)) * perChar * scale_;
  }

 private:
  float scale_ = 1.0f;
};

struct TempFileGuard {
  std::filesystem::path path;
  ~TempFileGuard() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

void testSkinConfigParsingAndFallbacks() {
  const SkinConfig empty = parseSkinConfigContent("");
  ZG_CHECK(empty.mode == "system");
  ZG_CHECK(empty.preset == "default");
  ZG_CHECK(empty.seed == zg::PaletteSeeds::DEFAULT_SEED);
  ZG_CHECK(!empty.followAccent);
  ZG_CHECK(!empty.firstPillOnly);

  const std::string validConf =
      "# comment\n"
      "schema=zheguang_pinyin\n"
      "skin_mode = DARK\n"
      "skin_preset = QingCi\n"
      "skin_seed = #26A69A\n"
      "skin_follow_accent = true\n"
      "skin_first_pill_only = true\n";
  const SkinConfig parsed = parseSkinConfigContent(validConf);
  ZG_CHECK(parsed.mode == "dark");
  ZG_CHECK(parsed.preset == "qingci");
  ZG_CHECK(parsed.seed == 0xFF26A69Au);
  ZG_CHECK(parsed.followAccent);
  ZG_CHECK(parsed.firstPillOnly);

  const std::string badConf =
      "skin_mode=invalid_mode\n"
      "skin_preset=does_not_exist\n"
      "skin_seed=not_hex\n"
      "skin_follow_accent=yes\n"
      "skin_first_pill_only=not_a_bool\n";
  const SkinConfig fallback = parseSkinConfigContent(badConf);
  ZG_CHECK(fallback.mode == "system");
  ZG_CHECK(fallback.preset == "default");
  ZG_CHECK(fallback.seed == zg::PaletteSeeds::DEFAULT_SEED);
  ZG_CHECK(fallback.followAccent);
  ZG_CHECK(!fallback.firstPillOnly);

  uint32_t c = 0;
  ZG_CHECK(parseSkinSeed("0x7A40EC", c) && c == 0xFF7A40ECu);
  ZG_CHECK(parseSkinSeed("0X12345678", c) && c == 0xFF345678u);
  ZG_CHECK(!parseSkinSeed("0x123", c));
  ZG_CHECK(!parseSkinSeed("ZZZZZZ", c));
}

void testSkinFileLoad() {
  wchar_t tmpDir[MAX_PATH]{};
  GetTempPathW(MAX_PATH, tmpDir);
  TempFileGuard guard{std::filesystem::path(tmpDir) /
                      (L"zg_m3_skin_" + std::to_wstring(GetCurrentProcessId()) + L".conf")};
  {
    std::ofstream f(guard.path, std::ios::binary);
    f << "skin_mode=light\r\nskin_preset=moye\r\nskin_follow_accent=1\r\n";
  }
  const SkinConfig cfg = loadSkinConfigFromFile(guard.path.string());
  ZG_CHECK(cfg.mode == "light");
  ZG_CHECK(cfg.preset == "moye");
  ZG_CHECK(cfg.followAccent);
}

void testAbgrAccentAndEffectiveSkins() {
  // Windows DWM AccentColor 0xFFF48542 (ABGR) == Google Blue 0xFF4285F4 (ARGB)
  ZG_CHECK(abgrToOpaqueArgb(0xFFF48542u) == 0xFF4285F4u);
  ZG_CHECK(abgrToOpaqueArgb(0xFF7A40ECu) == 0xFFEC407Au);

  // Preset qingci light & dark exact backdrops
  SkinConfig qingciCfg;
  qingciCfg.preset = "qingci";
  qingciCfg.mode = "light";
  const zg::SkinTokens qLight = resolveEffectiveSkin(qingciCfg, WindowsThemeState{true, 0, false});
  ZG_CHECK(qLight.effectiveBackdrop == 0xFFE1F1EFu);

  qingciCfg.mode = "dark";
  const zg::SkinTokens qDark = resolveEffectiveSkin(qingciCfg, WindowsThemeState{false, 0, false});
  ZG_CHECK(qDark.effectiveBackdrop == 0xFF111E1Cu);

  // System theme + accent transition (mirrors T1-F09-06)
  SkinConfig sysCfg;
  sysCfg.mode = "system";
  sysCfg.preset = "default";
  sysCfg.followAccent = true;
  const WindowsThemeState winLight{false, abgrToOpaqueArgb(0xFFF48542u), true};
  const WindowsThemeState winDark{true, abgrToOpaqueArgb(0xFF7A40ECu), true};
  const zg::SkinTokens sLight = resolveEffectiveSkin(sysCfg, winLight);
  const zg::SkinTokens sDark = resolveEffectiveSkin(sysCfg, winDark);
  ZG_CHECK(zg::ColorContrast::relativeLuminance(sLight.effectiveBackdrop) > 0.5f);
  ZG_CHECK(zg::ColorContrast::relativeLuminance(sDark.effectiveBackdrop) < 0.2f);
  ZG_CHECK(zg::ColorContrast::contrastRatio(sLight.effectiveBackdrop, sDark.effectiveBackdrop) >=
           4.0f);
}

void testPlacementAndEdgeFlipping() {
  const zg::CandidateLookMetrics metrics;
  const RECT workArea{0, 0, 1920, 1040};

  // Below caret (T1-F08-01)
  const RECT rBelow =
      computePopupWindowRect({200, 200, 202, 220}, 320, 64, workArea, metrics, 1.0f);
  ZG_CHECK(rBelow.left == 200);
  ZG_CHECK(rBelow.top == 226);
  ZG_CHECK(rBelow.bottom == 290);

  // Flip above near bottom-right edge (T2-F08-01)
  const RECT rFlip =
      computePopupWindowRect({1880, 1030, 1882, 1050}, 320, 64, workArea, metrics, 1.0f);
  ZG_CHECK(rFlip.bottom <= 1030);
  ZG_CHECK(rFlip.right <= 1920 - 8);
  ZG_CHECK(rFlip.top >= 8);

  // Caret at (0,0) clamped inside workArea (T2-F08-02)
  const RECT rOrigin =
      computePopupWindowRect({0, 0, 2, 20}, 320, 64, workArea, metrics, 1.0f);
  ZG_CHECK(rOrigin.left >= 0 && rOrigin.top >= 0);
  ZG_CHECK(rOrigin.left == 8 && rOrigin.top == 26);

  // Caret shift moves popup right & down (T2-F08-04)
  const RECT rShift1 =
      computePopupWindowRect({100, 100, 102, 120}, 320, 64, workArea, metrics, 1.0f);
  const RECT rShift2 =
      computePopupWindowRect({400, 350, 402, 370}, 320, 64, workArea, metrics, 1.0f);
  ZG_CHECK(rShift2.left > rShift1.left && rShift2.top > rShift1.top);
}

void testLayoutDpiControlsContrastAndTailFit() {
  PopupState ps;
  ps.visible = true;
  ps.sessionId = 42;
  ps.caretRect = {200, 200, 202, 220};
  ps.preedit = "ni hao";
  ps.hasPrevPage = false;
  ps.hasNextPage = true;
  ps.asciiMode = false;
  ps.candidates = {
      {"你好", "", false},
      {"你", "", false},
      {"拟好", "", false},
      {"泥", "", false},
  };

  const RECT workArea{0, 0, 1920, 1040};
  const zg::SkinTokens skin = zg::SkinTokens::fromPreset("default", false);

  // 96 / 144 / 192 DPI scaling check (T1-F08-01, T1-F08-02)
  for (UINT dpi : {96u, 144u, 192u}) {
    const float scale = static_cast<float>(dpi) / 96.0f;
    MockMeasurer measurer(scale);
    const PopupLayout lo = computePopupLayout(ps, skin, dpi, workArea, measurer);
    const float heightDp = static_cast<float>(lo.heightPx) / scale;
    ZG_CHECK(heightDp >= 50.0f && heightDp <= 72.0f);
    ZG_CHECK(std::fabs(static_cast<float>(lo.heightPx) - 64.0f * scale) <= 1.0f);
    ZG_CHECK(lo.slots.size() == 4);

    // Controls at 96 DPI match T1-F08-04 coordinates (w-82, w-58, w-18 at 0.72*h)
    if (dpi == 96u) {
      const float yClick = static_cast<float>(lo.heightPx) * 0.72f;
      const PopupHitTarget hLang = hitTestPopup(lo, static_cast<float>(lo.widthPx - 18), yClick);
      const PopupHitTarget hNext = hitTestPopup(lo, static_cast<float>(lo.widthPx - 58), yClick);
      const PopupHitTarget hPrev = hitTestPopup(lo, static_cast<float>(lo.widthPx - 82), yClick);
      ZG_CHECK(hLang.kind == PopupHitKind::Language);
      ZG_CHECK(hNext.kind == PopupHitKind::Next);
      ZG_CHECK(hPrev.kind == PopupHitKind::Prev);

      // Candidate #1 and #2 click targets (T2-F07-05, T1-F07-05, T1-F08-03)
      const PopupHitTarget hSlot0 = hitTestPopup(lo, 45.0f, yClick);
      const PopupHitTarget hSlot1 = hitTestPopup(lo, 95.0f, yClick);
      ZG_CHECK(hSlot0.kind == PopupHitKind::Slot && hSlot0.slotIndex == 0);
      ZG_CHECK(hSlot1.kind == PopupHitKind::Slot && hSlot1.slotIndex == 1);
    }
  }

  // With show_pinyin comments, slot bounds expand cleanly to fit commentRect
  PopupState pinyinPs = ps;
  pinyinPs.showPinyin = true;
  pinyinPs.candidates = {{"你好", "ni hao", false}, {"你", "ni", false}};
  MockMeasurer m96(1.0f);
  const PopupLayout pinyinLo = computePopupLayout(pinyinPs, skin, 96, workArea, m96);
  ZG_CHECK(pinyinLo.slots.size() == 2);
  ZG_CHECK(pinyinLo.slots[0].commentRect.width() > 0.0f);
  ZG_CHECK(hitTestPopup(pinyinLo, pinyinLo.slots[1].bounds.centerX(),
                        pinyinLo.slots[1].bounds.centerY()) ==
           (PopupHitTarget{PopupHitKind::Slot, 1}));

  // Long preedit (>560dp) capped <= 560dp and valid UTF-8 tail-fit (T2-F08-03)
  PopupState longPs = ps;
  longPs.preedit = "nihaoshijiewozhendehenxihuannimenzhongguorenminnihaoshijiewozhendehenxihuan";
  const PopupLayout longLo = computePopupLayout(longPs, skin, 96, workArea, m96);
  ZG_CHECK(longLo.widthPx <= 560);
  ZG_CHECK(longLo.fittedPreedit.size() >= 3);
  ZG_CHECK(longLo.fittedPreedit.rfind("\xE2\x80\xA6", 0) == 0);
  ZG_CHECK(isValidUtf8(longLo.fittedPreedit));

  // Built-in M3 horizontal with 9 wide candidates renders ALL 9 slots (does not silently drop at 560dp)
  PopupState ninePs = ps;
  ninePs.preedit = "zhongguo";
  ninePs.candidates = {
      {"中国移动", "", false}, {"中国联通", "", false}, {"中国电信", "", false},
      {"中国人民", "", false}, {"中国银行", "", false}, {"中国邮政", "", false},
      {"中国铁路", "", false}, {"中国石油", "", false}, {"中国石化", "", false},
  };
  const PopupLayout nineLo = computePopupLayout(ninePs, skin, 96, workArea, m96);
  ZG_CHECK(!nineLo.vertical);
  ZG_CHECK(nineLo.slots.size() == 9);
  ZG_CHECK(nineLo.widthPx > 560);
  ZG_CHECK(nineLo.widthPx <= workArea.right - workArea.left);

  // UTF-8 multi-byte tail-fitting does not split Chinese characters
  const std::string mixedUtf8 = "你好世界测试超长中文编码abcdefg";
  const std::string fitted = tailFitPreedit(mixedUtf8, 80.0f, m96);
  ZG_CHECK(isValidUtf8(fitted));
  ZG_CHECK(fitted.rfind("\xE2\x80\xA6", 0) == 0);

  // Pill contrast >= 3:1 across neon dark & latte light (T2-F09-04)
  for (const auto& [preset, isDark] :
       std::vector<std::pair<const char*, bool>>{{"neon", true}, {"latte", false}, {"qingci", false}, {"moye", true}}) {
    const zg::SkinTokens presetSkin = zg::SkinTokens::fromPreset(preset, isDark);
    const PopupLayout plo = computePopupLayout(
        ps, presetSkin, 96, workArea, m96, {PopupHitKind::Slot, 1}, {});
    for (const auto& slot : plo.slots) {
      const uint32_t effPill =
          zg::ColorContrast::composite(slot.pillFillArgb, plo.backdropArgb);
      const float ratio = zg::ColorContrast::contrastRatio(effPill, slot.textArgb);
      ZG_CHECK(ratio >= 3.0f);
      // Concentric corner geometry: inner pill radius < outer board radius, aligned with controls.
      ZG_CHECK(slot.pillRadiusPx < plo.boardRadiusPx);
      ZG_CHECK(std::fabs(slot.pillRadiusPx - plo.controlRadiusPx) <= 0.1f);
      ZG_CHECK(std::fabs(slot.pillRect.height() - plo.langRect.height()) <= 0.5f);
    }
  }

  // First-pill-only option: slot 0 draws pill, resting non-first slots have transparent fill,
  // hovered/pressed non-first slots still get hover pill feedback, and contrast stays >= 3:1.
  for (const auto& [preset, isDark] :
       std::vector<std::pair<const char*, bool>>{{"default", false}, {"neon", true}, {"latte", false}, {"qingci", true}}) {
    SkinConfig fpCfg;
    fpCfg.preset = preset;
    fpCfg.mode = isDark ? "dark" : "light";
    fpCfg.firstPillOnly = true;
    const zg::SkinTokens fpSkin = resolveEffectiveSkin(fpCfg, WindowsThemeState{isDark, 0, false});
    ZG_CHECK(fpSkin.metrics.candidateFirstPillOnly);

    const PopupLayout restLo = computePopupLayout(ps, fpSkin, 96, workArea, m96);
    ZG_CHECK(restLo.slots.size() == 4);
    ZG_CHECK(((restLo.slots[0].pillFillArgb >> 24) & 0xFFu) > 0u);
    for (size_t i = 1; i < restLo.slots.size(); ++i) {
      ZG_CHECK(restLo.slots[i].pillFillArgb == 0u);
      const float ratio =
          zg::ColorContrast::contrastRatio(restLo.backdropArgb, restLo.slots[i].textArgb);
      ZG_CHECK(ratio >= 3.0f);
    }

    const PopupLayout hoverLo =
        computePopupLayout(ps, fpSkin, 96, workArea, m96, {PopupHitKind::Slot, 2}, {});
    ZG_CHECK(((hoverLo.slots[0].pillFillArgb >> 24) & 0xFFu) > 0u);
    ZG_CHECK(hoverLo.slots[1].pillFillArgb == 0u);
    ZG_CHECK(((hoverLo.slots[2].pillFillArgb >> 24) & 0xFFu) > 0u);
    ZG_CHECK(hoverLo.slots[3].pillFillArgb == 0u);
  }

  // Embedded preedit mode: empty popup preedit collapses to single-row candidate bar
  PopupState embeddedPs = ps;
  embeddedPs.preedit.clear();
  const PopupLayout embLo = computePopupLayout(embeddedPs, skin, 96, workArea, m96);
  ZG_CHECK(embLo.fittedPreedit.empty());
  ZG_CHECK(embLo.preeditRect.height() == 0.0f);
  ZG_CHECK(std::fabs(static_cast<float>(embLo.heightPx) - 42.0f) <= 1.0f);
  ZG_CHECK(embLo.slots.size() == 4);
  ZG_CHECK(hitTestPopup(embLo, embLo.slots[0].bounds.centerX(), embLo.slots[0].bounds.centerY()) ==
           (PopupHitTarget{PopupHitKind::Slot, 0}));
  ZG_CHECK(hitTestPopup(embLo, embLo.langRect.centerX(), embLo.langRect.centerY()).kind ==
           PopupHitKind::Language);
}

void testSkinPackageAndStyledLayouts() {
  // 1. Parse skin.json matching Sogou converted format (H1/H2/V1/V2 + StatusBar)
  const char* sampleJson = R"json({
    "schemaVersion": 1,
    "id": "demo-ssf",
    "name": "示例SSF皮肤",
    "author": "tester",
    "sourceFormat": "ssf",
    "display": {
      "fontSize": 15,
      "fontCh": "微软雅黑",
      "fontEn": "微软雅黑",
      "pinyinColor": "#FF400080",
      "firstCandidateColor": "#FF400080",
      "candidateColor": "#FFFFFFFF",
      "commentColor": "#FF400080",
      "numberFormat": "dot",
      "showPageArrows": true
    },
    "horizontalCombined": {
      "image": "skin1.png",
      "horizontalSlice": { "mode": "tile", "start": 147, "end": 244 },
      "verticalSlice": { "mode": "stretch", "start": 3, "end": 11 },
      "pinyinMargin": { "top": 128, "bottom": 3, "left": 75, "right": 180 },
      "candidateMargin": { "top": 16, "bottom": 3, "left": 73, "right": 180 }
    },
    "horizontalSplit": {
      "pinyinImage": "skin2_1.png",
      "pinyinHorizontalSlice": { "mode": "stretch", "start": 101, "end": 180 },
      "pinyinVerticalSlice": { "mode": "stretch", "start": 8, "end": 0 },
      "pinyinMargin": { "top": 108, "bottom": 4, "left": 50, "right": 130 },
      "candidateImage": "skin1_2.png",
      "candidateHorizontalSlice": { "mode": "stretch", "start": 120, "end": 212 },
      "candidateVerticalSlice": { "mode": "stretch", "start": 1, "end": 1 },
      "candidateMargin": { "top": 124, "bottom": 3, "left": 51, "right": 150 },
      "windowGap": 6
    },
    "verticalCombined": {
      "image": "skin2.png",
      "horizontalSlice": { "mode": "tile", "start": 133, "end": 180 },
      "verticalSlice": { "mode": "tile", "start": 186, "end": 67 },
      "pinyinMargin": { "top": 103, "bottom": 3, "left": 64, "right": 140 },
      "candidateMargin": { "top": 22, "bottom": 26, "left": 64, "right": 140 }
    },
    "statusBar": {
      "image": "bar.png",
      "buttons": [
        { "role": "cn_en", "x": 0, "y": 112, "images": ["cn3.png", "en3.png"] }
      ]
    }
  })json";

  const auto pkgOpt = parseSkinPackageJson(sampleJson);
  ZG_CHECK(pkgOpt.has_value());
  const auto& pkg = *pkgOpt;
  ZG_CHECK(pkg.id == "demo-ssf");
  ZG_CHECK(pkg.display.fontSize == 15);
  ZG_CHECK(pkg.display.pinyinColor == 0xFF400080u);
  ZG_CHECK(pkg.display.candidateColor == 0xFFFFFFFFu);
  ZG_CHECK(pkg.horizontalCombined.horizontalSlice.mode == SliceMode::Tile);
  ZG_CHECK(pkg.horizontalCombined.horizontalSlice.start == 147);
  ZG_CHECK(pkg.verticalCombined.verticalSlice.mode == SliceMode::Tile);
  ZG_CHECK(pkg.statusBar.hasContent());
  ZG_CHECK(pkg.statusBar.buttons.size() == 1);

  std::unordered_map<std::string, ImageSize> sizes;
  sizes["skin1.png"] = {414, 217};
  sizes["skin2.png"] = {321, 261};
  sizes["skin2_1.png"] = {359, 164};
  sizes["skin1_2.png"] = {422, 181};

  PopupState ps;
  ps.visible = true;
  ps.caretRect = {200, 200, 202, 220};
  ps.preedit = "ni'hao";
  ps.hasNextPage = true;
  ps.candidates = {
      {"你好", "", false},
      {"你哈", "", false},
      {"拟好", "", false},
      {"泥嚎", "", false},
      {"逆号", "", false},
  };
  const RECT workArea{0, 0, 1920, 1040};
  MockMeasurer m96(1.0f);

  // 2. M3 Vertical layout
  PopupStyleContext m3Vert;
  m3Vert.skin = zg::SkinTokens::fromPreset("default", false);
  m3Vert.config.orientation = "vertical";
  const PopupLayout mvLo = computePopupLayoutStyled(ps, m3Vert, 96, workArea, m96);
  ZG_CHECK(mvLo.vertical);
  ZG_CHECK(!mvLo.imageSkinned);
  ZG_CHECK(mvLo.slots.size() == 5);
  ZG_CHECK(mvLo.slots[1].bounds.top > mvLo.slots[0].bounds.bottom);
  ZG_CHECK(hitTestPopup(mvLo, mvLo.slots[3].bounds.centerX(), mvLo.slots[3].bounds.centerY()) ==
           (PopupHitTarget{PopupHitKind::Slot, 3}));

  // 3. Image-Skinned H1 (horizontal combined)
  PopupStyleContext h1Ctx;
  h1Ctx.skin = zg::SkinTokens::fromPreset("default", false);
  h1Ctx.config.package = "demo-ssf";
  h1Ctx.config.orientation = "horizontal";
  h1Ctx.config.windowMode = "combined";
  h1Ctx.package = &pkg;
  h1Ctx.imageSizes = &sizes;
  const PopupLayout h1Lo = computePopupLayoutStyled(ps, h1Ctx, 96, workArea, m96);
  ZG_CHECK(h1Lo.imageSkinned);
  ZG_CHECK(!h1Lo.vertical);
  ZG_CHECK(h1Lo.imagePanels.size() == 1);
  ZG_CHECK(h1Lo.imagePanels[0].image == "skin1.png");
  ZG_CHECK(h1Lo.imagePanels[0].hSlice.mode == SliceMode::Tile);
  ZG_CHECK(h1Lo.widthPx >= 414);
  ZG_CHECK(h1Lo.heightPx == 217);
  ZG_CHECK(std::fabs(h1Lo.preeditRect.left - 75.0f) < 0.5f);
  ZG_CHECK(std::fabs(h1Lo.preeditRect.top - 128.0f) < 0.5f);
  ZG_CHECK(h1Lo.preeditArgb == 0xFF400080u);
  ZG_CHECK(h1Lo.slots.size() == 5);
  ZG_CHECK(h1Lo.slots[0].numberLabel == "1.");
  ZG_CHECK(h1Lo.slots[0].textArgb == 0xFF400080u);
  ZG_CHECK(h1Lo.slots[1].textArgb == 0xFFFFFFFFu);

  // 4. Image-Skinned V1 (vertical combined) expands height for 5 candidates
  PopupStyleContext v1Ctx = h1Ctx;
  v1Ctx.config.orientation = "vertical";
  const PopupLayout v1Lo = computePopupLayoutStyled(ps, v1Ctx, 96, workArea, m96);
  ZG_CHECK(v1Lo.imageSkinned && v1Lo.vertical);
  ZG_CHECK(v1Lo.imagePanels.size() == 1);
  ZG_CHECK(v1Lo.imagePanels[0].image == "skin2.png");
  ZG_CHECK(v1Lo.heightPx >= 261);
  ZG_CHECK(v1Lo.slots.size() == 5);
  ZG_CHECK(v1Lo.slots[4].bounds.top > v1Lo.slots[0].bounds.bottom);

  // 5. Image-Skinned H2 candidate-only when preedit is empty (embed_preedit=true)
  PopupState embPs = ps;
  embPs.preedit.clear();
  const PopupLayout h2CandLo = computePopupLayoutStyled(embPs, h1Ctx, 96, workArea, m96);
  ZG_CHECK(h2CandLo.imagePanels.size() == 1);
  ZG_CHECK(h2CandLo.imagePanels[0].image == "skin1_2.png");

  // 6. Image-Skinned Dual Split (H2 pinyin_pic + zhongwen_pic)
  PopupStyleContext splitCtx = h1Ctx;
  splitCtx.config.windowMode = "split";
  const PopupLayout spLo = computePopupLayoutStyled(ps, splitCtx, 96, workArea, m96);
  ZG_CHECK(spLo.imagePanels.size() == 2);
  ZG_CHECK(spLo.imagePanels[0].image == "skin2_1.png");
  ZG_CHECK(spLo.imagePanels[1].image == "skin1_2.png");
  ZG_CHECK(spLo.imagePanels[1].rect.top >= spLo.imagePanels[0].rect.bottom + 5.0f);

  // 7. Opaque bounding-box anchoring guarantees ZERO opaque art/sticker overlap with caret box
  // both when placed below the caret AND when flipped above near the screen bottom.
  {
    auto opaqueSizes = sizes;
    // Simulate 战双帕弥什 skin1.png (414x217) whose opaque character art spans y=[8..204], x=[5..399]
    opaqueSizes["skin1.png"] = ImageSize{414, 217, 5, 8, 399, 204};
    PopupStyleContext artCtx = h1Ctx;
    artCtx.imageSizes = &opaqueSizes;

    // Mid-screen: sits strictly below caret.bottom (220); opaque top (windowRect.top + 8) > 220!
    PopupState midPs = ps;
    midPs.caretRect = {400, 200, 402, 220};
    const PopupLayout midLo = computePopupLayoutStyled(midPs, artCtx, 96, workArea, m96);
    const LONG opaqueTopMid = midLo.windowRect.top + 8;
    const LONG opaqueLeftMid = midLo.windowRect.left + 5;
    ZG_CHECK(opaqueTopMid > midPs.caretRect.bottom);
    ZG_CHECK(opaqueTopMid <= midPs.caretRect.bottom + 12);
    ZG_CHECK(opaqueLeftMid == midPs.caretRect.left);

    // Near bottom of screen: flips above caret.top (920); opaque bottom (windowRect.top + 204) < 920!
    PopupState botPs = ps;
    botPs.caretRect = {400, 920, 402, 940};
    const PopupLayout botLo = computePopupLayoutStyled(botPs, artCtx, 96, workArea, m96);
    const LONG opaqueBottomBot = botLo.windowRect.top + 204;
    ZG_CHECK(opaqueBottomBot < botPs.caretRect.top);
    ZG_CHECK(botLo.windowRect.top >= workArea.top);
  }

  // 7b. Right-anchored animated overlay (e.g. 踩奶喵喵 oh_custom01.png 146x150 top_right)
  // sits flush at right edge and reserves space so candidates/arrows never collide with it.
  // Caret avoidance checks ONLY the local horizontal band around the caret/typed text:
  // when left-aligned, the popup hugs skin1's left opaque top (26) rather than dropping 20px
  // for the far-right cat ears (6); when shifted left near the right screen edge, the cat ears
  // enter the caret zone and ARE avoided.
  {
    SkinPackage catPkg = pkg;
    catPkg.horizontalCombined.candidateMargin = MarginBox{0, 3, 32, 20};
    catPkg.horizontalCombined.pinyinMargin = MarginBox{62, 4, 32, 20};
    catPkg.horizontalCombined.overlays = {
        OverlaySpec{"oh_custom01.png", "top_right", 0, 0, true},
    };
    std::unordered_map<std::string, ImageSize> catSizes;
    catSizes["skin1.png"] = ImageSize{350, 150, 3, 26, 336, 145};
    catSizes["oh_custom01.png"] = ImageSize{146, 150, 4, 6, 137, 145};

    PopupStyleContext catCtx = h1Ctx;
    catCtx.package = &catPkg;
    catCtx.imageSizes = &catSizes;
    const PopupLayout catLo = computePopupLayoutStyled(ps, catCtx, 96, workArea, m96);
    ZG_CHECK(catLo.overlays.size() == 1);
    ZG_CHECK(std::fabs(catLo.overlays[0].rect.right - static_cast<float>(catLo.widthPx)) < 0.5f);
    ZG_CHECK(std::fabs(catLo.overlays[0].rect.left - static_cast<float>(catLo.widthPx - 146)) < 0.5f);
    ZG_CHECK(std::fabs(catLo.overlays[0].rect.top - 0.0f) < 0.5f);
    // Candidates and page arrows must stay strictly to the left of the cat overlay!
    ZG_CHECK(catLo.nextRect.right <= catLo.overlays[0].rect.left - 10.0f);
    ZG_CHECK(!catLo.slots.empty());
    ZG_CHECK(catLo.slots.back().bounds.right <= catLo.overlays[0].rect.left);
    // Left-aligned caret: aligns to skin1's opaque top (26), NOT pushed down by far-right cat ears (6).
    ZG_CHECK(catLo.windowRect.top + 26 > ps.caretRect.bottom);
    ZG_CHECK(catLo.windowRect.top + 26 <= ps.caretRect.bottom + 12);
    ZG_CHECK(catLo.windowRect.top + 6 < ps.caretRect.bottom);

    // Near right edge of screen: popup shifts left so the caret sits above the cat overlay ->
    // cat ears (y=6) ARE in the caret avoidance band and stay strictly below caret.bottom!
    PopupState rightEdgePs = ps;
    rightEdgePs.caretRect = {1850, 200, 1852, 220};
    const PopupLayout catRightLo = computePopupLayoutStyled(rightEdgePs, catCtx, 96, workArea, m96);
    ZG_CHECK(catRightLo.windowRect.top + 6 > rightEdgePs.caretRect.bottom);
  }

  // 7c. Per-column opaque profile avoidance (e.g. 输入法艾玛.ssf / asymmetrical skin art):
  // - Left-aligned caret avoids only left/caret-zone art (flower y=52), ignoring tall right-side character (y=1).
  // - Caret near top of screen keeps tall right-side character inside workArea.top (>= 0).
  // - Caret near right screen edge shifts popup left and DOES avoid the tall right-side character.
  // - Skin with tall LEFT-side character DOES drop even for a left-aligned caret.
  // - Bottom-hanging right decoration avoids excessive upward gap when flipping above near screen bottom.
  {
    // Build a synthetic Ema-like 448x150 BGRA skin buffer and verify computeOpaqueProfile().
    const int ew = 448;
    const int eh = 150;
    std::vector<uint8_t> emaPx(static_cast<size_t>(ew * eh * 4), 0u);
    auto fillBox = [&](int x0, int y0, int x1, int y1, uint8_t a) {
      for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
          const size_t off = static_cast<size_t>((y * ew + x) * 4);
          emaPx[off + 0] = 255;
          emaPx[off + 1] = 255;
          emaPx[off + 2] = 255;
          emaPx[off + 3] = a;
        }
      }
    };
    fillBox(2, 52, 40, 145, 255);    // top-left corner flower
    fillBox(40, 64, 340, 145, 255);  // main text box
    fillBox(340, 1, 447, 147, 255);  // tall character art on the right

    int oL = 0, oT = 0, oR = 0, oB = 0;
    std::vector<int16_t> colTop, colBot;
    computeOpaqueProfile(emaPx.data(), ew, eh, oL, oT, oR, oB, colTop, colBot);
    ZG_CHECK(oL == 2 && oT == 1 && oR == 447 && oB == 147);
    ZG_CHECK(static_cast<int>(colTop.size()) == ew);
    ZG_CHECK(colTop[0] >= eh && colBot[0] == 0);
    ZG_CHECK(colTop[10] == 52 && colBot[10] == 145);
    ZG_CHECK(colTop[200] == 64 && colBot[200] == 145);
    ZG_CHECK(colTop[400] == 1 && colBot[400] == 147);

    SkinPackage emaAsymPkg = pkg;
    emaAsymPkg.display.fontSize = 16;
    emaAsymPkg.horizontalCombined.image = "ema_asym.png";
    emaAsymPkg.horizontalCombined.horizontalSlice = SliceAxis{SliceMode::Tile, 109, 261};
    emaAsymPkg.horizontalCombined.verticalSlice = SliceAxis{SliceMode::Stretch, 95, 52};
    emaAsymPkg.horizontalCombined.pinyinMargin = MarginBox{76, 5, 24, 135};
    emaAsymPkg.horizontalCombined.candidateMargin = MarginBox{5, 0, 22, 135};
    emaAsymPkg.horizontalSplit.candidateImage.clear();

    std::unordered_map<std::string, ImageSize> asymSizes;
    asymSizes["ema_asym.png"] = ImageSize{ew, eh, oL, oT, oR, oB, 70, 138, colTop, colBot};

    PopupStyleContext asymCtx = h1Ctx;
    asymCtx.package = &emaAsymPkg;
    asymCtx.imageSizes = &asymSizes;

    // 7c-1: Left-aligned caret with 9 wide candidates (stretched middle band):
    // hugs left flower (y=52) instead of dropping 51px for far-right character (y=1).
    PopupState widePs = ps;
    widePs.caretRect = {200, 200, 202, 220};
    widePs.candidates = {
        {"你好", "", false}, {"中国移动", "", false}, {"中国联通", "", false},
        {"中国电信", "", false}, {"中国人民", "", false}, {"中国银行", "", false},
        {"中国邮政", "", false}, {"中国铁路", "", false}, {"中国石油", "", false},
    };
    const PopupLayout emaLeftLo = computePopupLayoutStyled(widePs, asymCtx, 96, workArea, m96);
    ZG_CHECK(emaLeftLo.widthPx > ew);
    ZG_CHECK(emaLeftLo.windowRect.top + 52 > widePs.caretRect.bottom);
    ZG_CHECK(emaLeftLo.windowRect.top + 52 <= widePs.caretRect.bottom + 12);
    ZG_CHECK(emaLeftLo.windowRect.top + 1 < widePs.caretRect.bottom);

    // 7c-2: Caret near top of screen: tall right character stays >= workArea.top (no clipping).
    PopupState topEdgePs = widePs;
    topEdgePs.caretRect = {100, 5, 102, 25};
    const PopupLayout emaTopLo = computePopupLayoutStyled(topEdgePs, asymCtx, 96, workArea, m96);
    ZG_CHECK(emaTopLo.windowRect.top >= workArea.top);
    ZG_CHECK(emaTopLo.windowRect.top + 52 > topEdgePs.caretRect.bottom);

    // 7c-3: Caret near right screen edge: popup shifts left -> right-side character avoids caret.
    PopupState rightEdgePs = ps;
    rightEdgePs.caretRect = {1850, 200, 1852, 220};
    const PopupLayout emaRightLo = computePopupLayoutStyled(rightEdgePs, asymCtx, 96, workArea, m96);
    ZG_CHECK(emaRightLo.windowRect.top + 1 > rightEdgePs.caretRect.bottom);

    // 7c-4: Left-side tall character skin: left-aligned caret MUST avoid left character (y=2).
    std::vector<int16_t> leftArtTop(static_cast<size_t>(ew), 64);
    std::vector<int16_t> leftArtBot(static_cast<size_t>(ew), 145);
    for (int x = 0; x < 5; ++x) {
      leftArtTop[static_cast<size_t>(x)] = static_cast<int16_t>(eh);
      leftArtBot[static_cast<size_t>(x)] = 0;
    }
    for (int x = 5; x < 110; ++x) {
      leftArtTop[static_cast<size_t>(x)] = 2;
    }
    for (int x = 444; x < ew; ++x) {
      leftArtTop[static_cast<size_t>(x)] = static_cast<int16_t>(eh);
      leftArtBot[static_cast<size_t>(x)] = 0;
    }
    asymSizes["ema_asym.png"] =
        ImageSize{ew, eh, 5, 2, 444, 145, 70, 138, leftArtTop, leftArtBot};
    const PopupLayout leftArtLo = computePopupLayoutStyled(widePs, asymCtx, 96, workArea, m96);
    ZG_CHECK(leftArtLo.windowRect.top + 2 > widePs.caretRect.bottom);

    // 7c-5: Bottom-hanging right decoration when flipping above near screen bottom:
    // left-aligned caret stays snug to left bottom edge (125), while right-edge caret clears
    // the hanging right decoration (149) above caret.top.
    std::vector<int16_t> botHangTop(static_cast<size_t>(ew), 12);
    std::vector<int16_t> botHangBot(static_cast<size_t>(ew), 125);
    for (int x = 350; x < 445; ++x) {
      botHangBot[static_cast<size_t>(x)] = 149;
    }
    asymSizes["ema_asym.png"] =
        ImageSize{ew, eh, 4, 12, 445, 149, 18, 118, botHangTop, botHangBot};
    SkinPackage hangPkg = emaAsymPkg;
    hangPkg.horizontalCombined.pinyinMargin = MarginBox{24, 5, 24, 135};
    hangPkg.horizontalCombined.candidateMargin = MarginBox{5, 28, 22, 135};
    asymCtx.package = &hangPkg;

    PopupState botLeftPs = ps;
    botLeftPs.caretRect = {200, 990, 202, 1010};
    const PopupLayout hangLeftLo = computePopupLayoutStyled(botLeftPs, asymCtx, 96, workArea, m96);
    ZG_CHECK(hangLeftLo.windowRect.top + 125 < botLeftPs.caretRect.top);
    ZG_CHECK(hangLeftLo.windowRect.top + 125 >= botLeftPs.caretRect.top - 12);
    ZG_CHECK(hangLeftLo.windowRect.top + 149 > botLeftPs.caretRect.top);

    PopupState botRightPs = ps;
    botRightPs.caretRect = {1850, 990, 1852, 1010};
    const PopupLayout hangRightLo = computePopupLayoutStyled(botRightPs, asymCtx, 96, workArea, m96);
    ZG_CHECK(hangRightLo.windowRect.top + 149 < botRightPs.caretRect.top);
  }

  // 8. APNG multi-frame header detection (vs static PNG)
  const uint8_t staticPng[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,  // sig
      0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',      // IHDR
      0, 0, 0, 1, 0, 0, 0, 1, 8, 6, 0, 0, 0,
      0, 0, 0, 0,                                       // crc
      0x00, 0x00, 0x00, 0x00, 'I', 'D', 'A', 'T', 0, 0, 0, 0,
  };
  ZG_CHECK(inspectApngFrameCount(staticPng, sizeof(staticPng)) == 0u);

  const uint8_t apngHeader[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,  // sig
      0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',      // IHDR
      0, 0, 0, 1, 0, 0, 0, 1, 8, 6, 0, 0, 0,
      0, 0, 0, 0,                                       // crc
      0x00, 0x00, 0x00, 0x08, 'a', 'c', 'T', 'L',      // acTL: 12 frames, loop 0
      0x00, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x00,
      0, 0, 0, 0,                                       // crc
  };
  ZG_CHECK(inspectApngFrameCount(apngHeader, sizeof(apngHeader)) == 12u);

  // 9. Frame inner vertical bounds detection (excludes outer transparent margins, side art, borders)
  {
    const int w = 120;
    const int h = 100;
    std::vector<uint8_t> pbgra(static_cast<size_t>(w * h * 4), 0u);
    auto setPx = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
      const size_t off = static_cast<size_t>((y * w + x) * 4);
      pbgra[off + 0] = b;
      pbgra[off + 1] = g;
      pbgra[off + 2] = r;
      pbgra[off + 3] = a;
    };
    for (int y = 20; y < 92; ++y) {
      for (int x = 10; x < 85; ++x) {
        if (y < 26 || y >= 86) {
          setPx(x, y, 220, 110, 150, 255);  // border
        } else {
          setPx(x, y, 255, 255, 255, 255);  // white interior
        }
      }
    }
    // Tall illustration on right side outside hSlice [30..70)
    for (int y = 0; y < 100; ++y) {
      for (int x = 85; x < 120; ++x) {
        setPx(x, y, 40, 50, 90, 255);
      }
    }
    int innerTop = 0;
    int innerBot = 0;
    detectFrameInnerVerticalBounds(pbgra.data(), w, h, 30, 50, innerTop, innerBot);
    ZG_CHECK(innerTop == 26);
    ZG_CHECK(innerBot == 86);
  }

  // 10. Adaptive horizontal & vertical frame fitting (e.g. 输入法艾玛.ssf fontSize=24 & enlarged 36)
  {
    SkinPackage emmaPkg = pkg;
    emmaPkg.display.fontSize = 24;
    emmaPkg.horizontalCombined.image = "emma_h1.png";
    emmaPkg.horizontalCombined.horizontalSlice = SliceAxis{SliceMode::Tile, 109, 261};
    emmaPkg.horizontalCombined.verticalSlice = SliceAxis{SliceMode::Stretch, 95, 52};
    emmaPkg.horizontalCombined.pinyinMargin = MarginBox{76, 5, 24, 78};
    emmaPkg.horizontalCombined.candidateMargin = MarginBox{5, 0, 22, 135};
    emmaPkg.horizontalCombined.separator = SeparatorSpec{true, "", 0xFFD8D8D8u, 1, 22, 196};
    emmaPkg.horizontalSplit.candidateImage.clear();
    emmaPkg.verticalCombined.image = "emma_v1.png";
    emmaPkg.verticalCombined.horizontalSlice = SliceAxis{SliceMode::Tile, 98, 153};
    emmaPkg.verticalCombined.verticalSlice = SliceAxis{SliceMode::Tile, 47, 172};
    emmaPkg.verticalCombined.pinyinMargin = MarginBox{28, 3, 23, 150};
    emmaPkg.verticalCombined.candidateMargin = MarginBox{5, 18, 22, 150};

    std::unordered_map<std::string, ImageSize> emmaSizes;
    emmaSizes["emma_h1.png"] = ImageSize{448, 150, 2, 1, 447, 147, 70, 138};
    emmaSizes["emma_v1.png"] = ImageSize{329, 250, 7, 7, 326, 247, 21, 230};

    PopupStyleContext emmaCtx = h1Ctx;
    emmaCtx.package = &emmaPkg;
    emmaCtx.imageSizes = &emmaSizes;
    emmaCtx.config.fontSize = 0;  // skin default 24

    // 10a. Default font_size=24: frame scales minimally on overflow so text stays strictly inside [70..138]*artScale
    const PopupLayout e24 = computePopupLayoutStyled(ps, emmaCtx, 96, workArea, m96);
    ZG_CHECK(e24.imagePanels.size() == 1);
    const float sc24 = e24.imagePanels[0].artScale;
    ZG_CHECK(sc24 > 1.0f);
    ZG_CHECK(e24.heightPx > 150);
    ZG_CHECK(e24.preeditRect.top >= 70.0f * sc24);
    ZG_CHECK(!e24.slots.empty());
    ZG_CHECK(e24.slots[0].textRect.bottom <= 138.0f * sc24 + 0.5f);
    // Preedit right edge must respect candidateMargin.right (135 * artScale) to clear right-side art!
    ZG_CHECK(e24.preeditRect.right <= static_cast<float>(e24.widthPx) - 135.0f * sc24 + 0.5f);

    // 10b. Enlarged user font_size=36: grows smoothly without overflowing scaled frame
    PopupStyleContext emmaBig = emmaCtx;
    emmaBig.config.fontSize = 36;
    const PopupLayout e36 = computePopupLayoutStyled(ps, emmaBig, 96, workArea, m96);
    const float sc36 = e36.imagePanels[0].artScale;
    ZG_CHECK(sc36 > sc24);
    ZG_CHECK(e36.preeditRect.top >= 70.0f * sc36);
    ZG_CHECK(e36.slots[0].textRect.bottom <= 138.0f * sc36 + 0.5f);

    // 10c. Manual font sizes (14..22) stay decoupled from frame artScale == 1.0 and band-center inside [70..138]
    for (int fs : {14, 16, 20, 22}) {
      PopupStyleContext emmaSized = emmaCtx;
      emmaSized.config.fontSize = fs;
      const PopupLayout eSized = computePopupLayoutStyled(ps, emmaSized, 96, workArea, m96);
      ZG_CHECK(std::fabs(eSized.imagePanels[0].artScale - 1.0f) < 0.01f);
      ZG_CHECK(eSized.heightPx == 150);
      ZG_CHECK(eSized.preeditRect.top >= 70.0f);
      ZG_CHECK(eSized.preeditRect.top < eSized.slots[0].textRect.top);
      ZG_CHECK(eSized.slots[0].textRect.bottom <= 138.0f + 0.5f);
    }

    // 10c-50. Minimum overall scalePct = 50% scales frame to half height (75px) & lower bound clamps at 50%
    {
      PopupStyleContext emma50 = emmaCtx;
      emma50.config.fontSize = 14;
      emma50.config.scalePct = 50;
      const PopupLayout e50 = computePopupLayoutStyled(ps, emma50, 96, workArea, m96);
      ZG_CHECK(std::fabs(e50.imagePanels[0].artScale - 0.50f) < 0.01f);
      ZG_CHECK(e50.heightPx == 75);
      const SkinConfig clampedLow = parseSkinConfigContent("skin_scale_pct=30\n");
      ZG_CHECK(clampedLow.scalePct == 50);
    }

    PopupStyleContext emmaSmall = emmaCtx;
    emmaSmall.config.fontSize = 16;

    // 10d. Embedded preedit on combined-only skin hides separator and centers candidates inside frame
    PopupState embEmma = ps;
    embEmma.preedit.clear();
    const PopupLayout eEmb = computePopupLayoutStyled(embEmma, emmaSmall, 96, workArea, m96);
    ZG_CHECK(!eEmb.separator.enabled);
    ZG_CHECK(eEmb.slots[0].textRect.top >= 70.0f);
    ZG_CHECK(eEmb.slots[0].textRect.bottom <= 138.0f);

    // 10e. Vertical V1 with 9 candidates keeps bottom candidate strictly above bottom border wall (20px)
    PopupState ps9 = ps;
    ps9.candidates = {
        {"你好", "", false}, {"你哈", "", false}, {"拟好", "", false},
        {"泥嚎", "", false}, {"逆号", "", false}, {"尼", "", false},
        {"泥", "", false},   {"逆", "", false},   {"腻", "", false},
    };
    PopupStyleContext emmaV = emmaCtx;
    emmaV.config.orientation = "vertical";
    const PopupLayout eV1 = computePopupLayoutStyled(ps9, emmaV, 96, workArea, m96);
    ZG_CHECK(eV1.vertical);
    ZG_CHECK(std::fabs(eV1.imagePanels[0].artScale - 1.0f) < 0.01f);
    ZG_CHECK(eV1.slots.size() == 9);
    const float v1InnerBot = static_cast<float>(eV1.heightPx) - static_cast<float>(250 - 230);
    ZG_CHECK(eV1.slots.back().textRect.bottom <= v1InnerBot);
  }

  // 11. Built-in M3 layouts expand row & pill heights cleanly when user enlarges fontSize (no clipping)
  {
    struct TallMeasurer final : ITextMeasurer {
      float lineH = 48.0f;
      float measureWidth(std::string_view utf8, PopupFontRole) const override {
        return static_cast<float>(utf8.size()) * 12.0f;
      }
      float measureLineHeight(PopupFontRole role) const override {
        return (role == PopupFontRole::Preedit) ? (lineH * 0.85f) : lineH;
      }
    } tallM;

    PopupStyleContext m3Big;
    m3Big.skin = zg::SkinTokens::fromPreset("default", false);
    m3Big.config.fontSize = 36;
    const PopupLayout hBig = computePopupLayoutStyled(ps, m3Big, 96, workArea, tallM);
    ZG_CHECK(!hBig.imageSkinned && !hBig.vertical);
    ZG_CHECK(hBig.preeditRect.height() >= 40.0f);
    ZG_CHECK(!hBig.slots.empty());
    ZG_CHECK(hBig.slots[0].pillRect.height() >= 48.0f);
    ZG_CHECK(hBig.heightPx > 100);

    m3Big.config.orientation = "vertical";
    const PopupLayout vBig = computePopupLayoutStyled(ps, m3Big, 96, workArea, tallM);
    ZG_CHECK(vBig.vertical);
    ZG_CHECK(vBig.slots.size() == 5);
    ZG_CHECK(vBig.slots[0].pillRect.height() >= 48.0f);
    ZG_CHECK(vBig.slots[4].bounds.bottom <= static_cast<float>(vBig.heightPx));
  }

  // 12. Cover mode (free backdrop photo) + NineSlice interactive offset/scale + JSON parsing
  {
    const std::string coverJson = R"json({
      "schemaVersion": 1,
      "id": "custom-cover",
      "name": "自定义封面",
      "sourceFormat": "custom",
      "display": {
        "fontSize": 16,
        "boardRadius": 14,
        "borderWidth": 1.0,
        "backgroundColor": "#FFEBEDF9",
        "borderColor": "#66C3C6D5"
      },
      "horizontalCombined": {
        "image": "bg_h1.jpg",
        "imageMode": "cover",
        "imageScale": 1.35,
        "imageOffsetX": 0.12,
        "imageOffsetY": -0.08,
        "imageOpacity": 0.85,
        "pinyinMargin": { "top": 8, "bottom": 4, "left": 12, "right": 12 },
        "candidateMargin": { "top": 4, "bottom": 8, "left": 12, "right": 12 }
      }
    })json";
    const auto optPkg = parseSkinPackageJson(coverJson);
    ZG_CHECK(optPkg.has_value());
    ZG_CHECK(optPkg->horizontalCombined.imageMode == ImageFitMode::Cover);
    ZG_CHECK(std::fabs(optPkg->horizontalCombined.imageScale - 1.35f) < 1e-4f);
    ZG_CHECK(std::fabs(optPkg->horizontalCombined.imageOffsetX - 0.12f) < 1e-4f);
    ZG_CHECK(std::fabs(optPkg->horizontalCombined.imageOffsetY - (-0.08f)) < 1e-4f);
    ZG_CHECK(std::fabs(optPkg->horizontalCombined.imageOpacity - 0.85f) < 1e-4f);
    ZG_CHECK(optPkg->verticalCombined.imageMode == ImageFitMode::NineSlice);

    // 1920x1080 wallpaper in Cover mode must stay compact (content-sized), NOT 1920x1080!
    std::unordered_map<std::string, ImageSize> coverSizes;
    coverSizes["bg_h1.jpg"] = ImageSize{1920, 1080, 0, 0, 1920, 1080, 0, 0};
    PopupStyleContext ctx;
    ctx.skin = zg::SkinTokens::fromPreset("default", false);
    ctx.package = &(*optPkg);
    ctx.imageSizes = &coverSizes;
    const PopupLayout covH = computePopupLayoutStyled(ps, ctx, 96, workArea, m96);
    ZG_CHECK(covH.imageSkinned && !covH.vertical);
    ZG_CHECK(covH.widthPx < 700 && covH.heightPx < 120);
    ZG_CHECK(covH.imagePanels.size() == 1);
    ZG_CHECK(covH.imagePanels[0].fitMode == ImageFitMode::Cover);
    ZG_CHECK(std::fabs(covH.imagePanels[0].imageScale - 1.35f) < 1e-4f);

    // Cover H1 also renders seamlessly in vertical orientation when V1 has no image
    ctx.config.orientation = "vertical";
    const PopupLayout covV = computePopupLayoutStyled(ps, ctx, 96, workArea, m96);
    ZG_CHECK(covV.imageSkinned && covV.vertical);
    ZG_CHECK(covV.widthPx < 500 && covV.heightPx < 300);

    // Verify cover draw rect math (scale=1.0, offset=0 covers panel cleanly; offset shifts by offset * drawDim)
    const RectF pr{0.0f, 0.0f, 400.0f, 80.0f};
    const RectF dr0 = computeCoverImageDrawRect(pr, 1600.0f, 900.0f, 1.0f, 0.0f, 0.0f);
    ZG_CHECK(std::fabs(dr0.width() - 400.0f) < 0.01f);
    ZG_CHECK(std::fabs(dr0.height() - 225.0f) < 0.01f);
    ZG_CHECK(std::fabs(dr0.left - 0.0f) < 0.01f);
    const RectF dr1 = computeCoverImageDrawRect(pr, 1600.0f, 900.0f, 1.0f, 0.1f, -0.2f);
    ZG_CHECK(std::fabs((dr1.left - dr0.left) - 40.0f) < 0.01f);
    ZG_CHECK(std::fabs((dr1.top - dr0.top) - (-45.0f)) < 0.01f);

    // NineSlice with non-zero drag offset expands canvas cleanly without clipping negative coords
    SkinPackage nsPkg = *optPkg;
    nsPkg.horizontalCombined.imageMode = ImageFitMode::NineSlice;
    nsPkg.horizontalCombined.imageScale = 1.0f;
    nsPkg.horizontalCombined.imageOffsetX = -0.1f;
    nsPkg.horizontalCombined.imageOffsetY = 0.1f;
    coverSizes["bg_h1.jpg"] = ImageSize{360, 96, 0, 0, 360, 96, 12, 84};
    PopupStyleContext nsCtx;
    nsCtx.skin = zg::SkinTokens::fromPreset("default", false);
    nsCtx.package = &nsPkg;
    nsCtx.imageSizes = &coverSizes;
    const PopupLayout nsLo = computePopupLayoutStyled(ps, nsCtx, 96, workArea, m96);
    ZG_CHECK(nsLo.imagePanels.size() == 1);
    ZG_CHECK(nsLo.imagePanels[0].rect.left >= 0.0f);
    ZG_CHECK(nsLo.imagePanels[0].rect.top >= 0.0f);
    ZG_CHECK(nsLo.imagePanels[0].rect.right <= static_cast<float>(nsLo.widthPx) + 0.5f);
    ZG_CHECK(nsLo.imagePanels[0].rect.bottom <= static_cast<float>(nsLo.heightPx) + 0.5f);
  }

  // 12. Highlighted candidate index (M3 horizontal/vertical, image-skinned horizontal/vertical) & resolvePopupIsVertical
  {
    PopupState hlPs = ps;
    hlPs.highlightedIndex = 1;

    // M3 Horizontal
    PopupStyleContext m3H;
    m3H.skin = zg::SkinTokens::fromPreset("default", false);
    m3H.config.orientation = "horizontal";
    const PopupLayout m3HLo = computePopupLayoutStyled(hlPs, m3H, 96, workArea, m96);
    ZG_CHECK(m3HLo.slots.size() >= 2);
    ZG_CHECK(!m3HLo.slots[0].isBold && !m3HLo.slots[0].strong);
    ZG_CHECK(m3HLo.slots[1].isBold && m3HLo.slots[1].strong);

    // M3 Vertical
    PopupStyleContext m3V = m3H;
    m3V.config.orientation = "vertical";
    const PopupLayout m3VLo = computePopupLayoutStyled(hlPs, m3V, 96, workArea, m96);
    ZG_CHECK(m3VLo.slots.size() >= 2);
    ZG_CHECK(!m3VLo.slots[0].isBold && !m3VLo.slots[0].strong);
    ZG_CHECK(m3VLo.slots[1].isBold && m3VLo.slots[1].strong);

    // Image-Skinned Horizontal & Vertical
    SkinPackage hlPkg = pkg;
    hlPkg.horizontalCombined.highlightImage = "hi.png";
    hlPkg.verticalCombined.highlightImage = "hi_v.png";
    hlPkg.display.firstBold = true;

    PopupStyleContext imgH = h1Ctx;
    imgH.package = &hlPkg;
    imgH.config.orientation = "horizontal";
    const PopupLayout imgHLo = computePopupLayoutStyled(hlPs, imgH, 96, workArea, m96);
    ZG_CHECK(imgHLo.slots.size() >= 2);
    ZG_CHECK(!imgHLo.slots[0].strong && imgHLo.slots[0].highlightImage.empty());
    ZG_CHECK(imgHLo.slots[1].strong && imgHLo.slots[1].isBold &&
             imgHLo.slots[1].highlightImage == "hi.png");

    PopupStyleContext imgV = imgH;
    imgV.config.orientation = "vertical";
    const PopupLayout imgVLo = computePopupLayoutStyled(hlPs, imgV, 96, workArea, m96);
    ZG_CHECK(imgVLo.vertical);
    ZG_CHECK(imgVLo.slots.size() >= 2);
    ZG_CHECK(!imgVLo.slots[0].strong && imgVLo.slots[0].highlightImage.empty());
    ZG_CHECK(imgVLo.slots[1].strong && imgVLo.slots[1].isBold &&
             imgVLo.slots[1].highlightImage == "hi_v.png");

    // resolvePopupIsVertical fallback: horizontal-only package falls back to horizontal when vertical requested
    SkinPackage hOnlyPkg = pkg;
    hOnlyPkg.verticalCombined = {};
    hOnlyPkg.verticalSplit = {};
    SkinConfig vCfg;
    vCfg.orientation = "vertical";
    ZG_CHECK(resolvePopupIsVertical(vCfg, nullptr) == true);
    ZG_CHECK(resolvePopupIsVertical(vCfg, &hOnlyPkg) == false);
  }
}

void testFloatingStatusBarClickToggle() {
  wchar_t tmpDir[MAX_PATH]{};
  GetTempPathW(MAX_PATH, tmpDir);
  const std::filesystem::path homeDir =
      std::filesystem::path(tmpDir) /
      (L"zg_sb_click_" + std::to_wstring(GetCurrentProcessId()));
  std::error_code ec;
  std::filesystem::remove_all(homeDir, ec);
  std::filesystem::create_directories(homeDir / L"config", ec);
  {
    std::ofstream f(homeDir / L"config" / L"settings.conf", std::ios::binary);
    f << "skin_statusbar_mode=always\n";
  }

  wchar_t prevHome[1024]{};
  const DWORD prevLen = GetEnvironmentVariableW(L"ZHEGUANG_HOME", prevHome, 1024);
  SetEnvironmentVariableW(L"ZHEGUANG_HOME", homeDir.c_str());

  const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  struct Cleanup {
    std::filesystem::path dir;
    std::wstring prev;
    bool hadPrev = false;
    bool comInit = false;
    ~Cleanup() {
      if (comInit) CoUninitialize();
      SetEnvironmentVariableW(L"ZHEGUANG_HOME", hadPrev ? prev.c_str() : nullptr);
      std::error_code ec2;
      std::filesystem::remove_all(dir, ec2);
    }
  } cleanup{homeDir, prevLen > 0 ? std::wstring(prevHome, prevLen) : std::wstring(),
            prevLen > 0, SUCCEEDED(comHr)};

  struct MockActions final : public IStatusBarActions {
    D2dStatusBarWindow* sb = nullptr;
    StatusBarUiState st{};
    int asciiClicks = 0;
    int punctClicks = 0;
    int tradClicks = 0;
    int fullClicks = 0;
    int appearanceClicks = 0;
    int settingsClicks = 0;
    int hideClicks = 0;
    int posSaves = 0;

    void onStatusBarToggleAscii() override {
      ++asciiClicks;
      st.asciiMode = !st.asciiMode;
      if (sb) sb->updateState(st);
    }
    void onStatusBarTogglePunct() override {
      ++punctClicks;
      st.chinesePunct = !st.chinesePunct;
      if (sb) sb->updateState(st);
    }
    void onStatusBarToggleTraditional() override {
      ++tradClicks;
      st.traditional = !st.traditional;
      if (sb) sb->updateState(st);
    }
    void onStatusBarToggleFullShape() override {
      ++fullClicks;
      st.fullShape = !st.fullShape;
      if (sb) sb->updateState(st);
    }
    void onStatusBarOpenAppearance() override { ++appearanceClicks; }
    void onStatusBarOpenSettings() override { ++settingsClicks; }
    void onStatusBarHide() override { ++hideClicks; }
    void onStatusBarPositionChanged(int, int) override { ++posSaves; }
  };

  MockActions actions;
  D2dStatusBarWindow sb(actions, GetModuleHandleW(nullptr));
  actions.sb = &sb;
  sb.updateState(actions.st);
  ZG_CHECK(sb.isVisible());
  ZG_CHECK(sb.hwnd() != nullptr);
  ZG_CHECK(sb.buttonCount() == 5);

  auto findBtn = [&](const std::string& role) -> RectF {
    for (size_t i = 0; i < sb.buttonCount(); ++i) {
      if (sb.buttonRole(i) == role) {
        return sb.buttonRect(i);
      }
    }
    ZG_CHECK(false);
    return {};
  };
  auto clickAt = [&](float x, float y) {
    const LPARAM lp = MAKELPARAM(static_cast<int>(std::lround(x)),
                                 static_cast<int>(std::lround(y)));
    SendMessageW(sb.hwnd(), WM_MOUSEMOVE, 0, lp);
    SendMessageW(sb.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, lp);
    SendMessageW(sb.hwnd(), WM_LBUTTONUP, 0, lp);
  };

  // Click cn_en twice -> toggles asciiMode false -> true -> false
  const RectF cnBtn = findBtn("cn_en");
  clickAt(cnBtn.centerX(), cnBtn.centerY());
  ZG_CHECK(actions.asciiClicks == 1 && sb.uiState().asciiMode == true);
  clickAt(cnBtn.centerX(), cnBtn.centerY());
  ZG_CHECK(actions.asciiClicks == 2 && sb.uiState().asciiMode == false);

  // Click biaodian twice -> toggles chinesePunct true -> false -> true
  const RectF punctBtn = findBtn("biaodian");
  clickAt(punctBtn.centerX(), punctBtn.centerY());
  ZG_CHECK(actions.punctClicks == 1 && sb.uiState().chinesePunct == false);
  clickAt(punctBtn.centerX(), punctBtn.centerY());
  ZG_CHECK(actions.punctClicks == 2 && sb.uiState().chinesePunct == true);

  // Click fan_jian twice -> toggles traditional false -> true -> false
  const RectF tradBtn = findBtn("fan_jian");
  clickAt(tradBtn.centerX(), tradBtn.centerY());
  ZG_CHECK(actions.tradClicks == 1 && sb.uiState().traditional == true);
  clickAt(tradBtn.centerX(), tradBtn.centerY());
  ZG_CHECK(actions.tradClicks == 2 && sb.uiState().traditional == false);

  // Click quan_ban twice -> toggles fullShape false -> true -> false
  const RectF fullBtn = findBtn("quan_ban");
  clickAt(fullBtn.centerX(), fullBtn.centerY());
  ZG_CHECK(actions.fullClicks == 1 && sb.uiState().fullShape == true);
  clickAt(fullBtn.centerX(), fullBtn.centerY());
  ZG_CHECK(actions.fullClicks == 2 && sb.uiState().fullShape == false);

  // Click skinmanager -> opens appearance settings
  const RectF skinBtn = findBtn("skinmanager");
  clickAt(skinBtn.centerX(), skinBtn.centerY());
  ZG_CHECK(actions.appearanceClicks == 1);

  // Press on button, release outside button -> canceled (no toggle)
  const LPARAM downLp = MAKELPARAM(static_cast<int>(std::lround(cnBtn.centerX())),
                                   static_cast<int>(std::lround(cnBtn.centerY())));
  const LPARAM outLp = MAKELPARAM(2, 2);
  SendMessageW(sb.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, downLp);
  SendMessageW(sb.hwnd(), WM_MOUSEMOVE, MK_LBUTTON, outLp);
  SendMessageW(sb.hwnd(), WM_LBUTTONUP, 0, outLp);
  ZG_CHECK(actions.asciiClicks == 2 && sb.uiState().asciiMode == false);

  // Press & release on non-button drag grip -> saves position
  SendMessageW(sb.hwnd(), WM_LBUTTONDOWN, MK_LBUTTON, outLp);
  SendMessageW(sb.hwnd(), WM_LBUTTONUP, 0, outLp);
  ZG_CHECK(actions.posSaves == 1);

  sb.hide();
}

void testFloatingStatusBarFullscreenAutoHide() {
  // 1. Pure window geometry & style classification
  {
    const RECT mon{0, 0, 1920, 1080};
    const RECT workWithTaskbar{0, 0, 1920, 1040};
    const RECT workAutoHide{0, 0, 1920, 1080};

    FullscreenWindowInfo base{};
    base.monitorRect = mon;
    base.monitorWorkRect = workWithTaskbar;
    base.windowRect = mon;
    base.style = WS_POPUP | WS_VISIBLE;
    base.visible = true;

    // Borderless fullscreen on normal monitor -> true
    ZG_CHECK(isWindowFullscreenCover(base));

    // Maximized window respecting visible taskbar -> false
    FullscreenWindowInfo maximized = base;
    maximized.windowRect = workWithTaskbar;
    maximized.style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    ZG_CHECK(!isWindowFullscreenCover(maximized));

    // Auto-hide taskbar / secondary monitor without taskbar: maximized with WS_CAPTION -> false
    FullscreenWindowInfo autoHideMaximized = maximized;
    autoHideMaximized.monitorWorkRect = workAutoHide;
    autoHideMaximized.windowRect = mon;
    ZG_CHECK(!isWindowFullscreenCover(autoHideMaximized));

    // Auto-hide taskbar / secondary monitor without taskbar: borderless fullscreen -> true
    FullscreenWindowInfo autoHideFullscreen = base;
    autoHideFullscreen.monitorWorkRect = workAutoHide;
    ZG_CHECK(isWindowFullscreenCover(autoHideFullscreen));

    // UWP fullscreen with WS_CAPTION on visible taskbar monitor -> true
    FullscreenWindowInfo uwpFullscreen = base;
    uwpFullscreen.style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    ZG_CHECK(isWindowFullscreenCover(uwpFullscreen));

    // Exclusions: shell/desktop, self, cloaked, iconic, invisible, WS_EX_NOACTIVATE, click-through
    FullscreenWindowInfo shell = base;
    shell.isShellOrDesktop = true;
    ZG_CHECK(!isWindowFullscreenCover(shell));

    FullscreenWindowInfo self = base;
    self.isSelf = true;
    ZG_CHECK(!isWindowFullscreenCover(self));

    FullscreenWindowInfo cloaked = base;
    cloaked.cloaked = true;
    ZG_CHECK(!isWindowFullscreenCover(cloaked));

    FullscreenWindowInfo iconic = base;
    iconic.iconic = true;
    ZG_CHECK(!isWindowFullscreenCover(iconic));

    FullscreenWindowInfo invisible = base;
    invisible.visible = false;
    ZG_CHECK(!isWindowFullscreenCover(invisible));

    FullscreenWindowInfo noActivate = base;
    noActivate.exStyle = WS_EX_NOACTIVATE;
    ZG_CHECK(!isWindowFullscreenCover(noActivate));

    FullscreenWindowInfo clickThrough = base;
    clickThrough.exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT;
    ZG_CHECK(!isWindowFullscreenCover(clickThrough));

    // Spanned multi-monitor fullscreen covers this monitor -> true
    FullscreenWindowInfo spanned = base;
    spanned.windowRect = RECT{-1920, 0, 1920, 1080};
    ZG_CHECK(isWindowFullscreenCover(spanned));

    // Window on another monitor -> false
    FullscreenWindowInfo otherMon = base;
    otherMon.windowRect = RECT{1920, 0, 3840, 1080};
    ZG_CHECK(!isWindowFullscreenCover(otherMon));
  }

  // 2. Notification state + per-monitor decision matrix
  {
    ZG_CHECK(shouldHideStatusBarForFullscreen(
        FullscreenNotificationState::PresentationMode, false, false, false, false));
    ZG_CHECK(shouldHideStatusBarForFullscreen(
        FullscreenNotificationState::D3dFullscreen, true, true, false, false));
    ZG_CHECK(shouldHideStatusBarForFullscreen(
        FullscreenNotificationState::D3dFullscreen, false, false, false, false));
    // D3D fullscreen on monitor 1 while foreground is on monitor 2 -> keep monitor 2 status bar
    ZG_CHECK(!shouldHideStatusBarForFullscreen(
        FullscreenNotificationState::D3dFullscreen, true, false, false, false));
    // QUNS_BUSY hides when foreground covers monitor (UWP fullscreen even with auto-hide taskbar),
    // but ignores stale QUNS_BUSY after Alt+Tab to a normal window.
    ZG_CHECK(shouldHideStatusBarForFullscreen(
        FullscreenNotificationState::Busy, true, true, true, false));
    ZG_CHECK(!shouldHideStatusBarForFullscreen(
        FullscreenNotificationState::Busy, true, true, false, false));
    ZG_CHECK(shouldHideStatusBarForFullscreen(
        FullscreenNotificationState::Normal, true, true, false, true));
    ZG_CHECK(!shouldHideStatusBarForFullscreen(
        FullscreenNotificationState::Normal, true, true, false, false));
  }

  // 3. D2dStatusBarWindow hide & restore state machine
  {
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    const std::filesystem::path homeDir =
        std::filesystem::path(tmpDir) /
        (L"zg_sb_fs_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(homeDir, ec);
    std::filesystem::create_directories(homeDir / L"config", ec);
    {
      std::ofstream f(homeDir / L"config" / L"settings.conf", std::ios::binary);
      f << "skin_statusbar_mode=always\n";
    }

    wchar_t prevHome[1024]{};
    const DWORD prevLen = GetEnvironmentVariableW(L"ZHEGUANG_HOME", prevHome, 1024);
    SetEnvironmentVariableW(L"ZHEGUANG_HOME", homeDir.c_str());

    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct Cleanup {
      std::filesystem::path dir;
      std::wstring prev;
      bool hadPrev = false;
      bool comInit = false;
      ~Cleanup() {
        if (comInit) CoUninitialize();
        SetEnvironmentVariableW(L"ZHEGUANG_HOME", hadPrev ? prev.c_str() : nullptr);
        std::error_code ec2;
        std::filesystem::remove_all(dir, ec2);
      }
    } cleanup{homeDir, prevLen > 0 ? std::wstring(prevHome, prevLen) : std::wstring(),
              prevLen > 0, SUCCEEDED(comHr)};

    struct MockActions final : public IStatusBarActions {
      void onStatusBarToggleAscii() override {}
      void onStatusBarTogglePunct() override {}
      void onStatusBarToggleTraditional() override {}
      void onStatusBarToggleFullShape() override {}
      void onStatusBarOpenAppearance() override {}
      void onStatusBarOpenSettings() override {}
      void onStatusBarHide() override {}
      void onStatusBarPositionChanged(int, int) override {}
    } actions;

    bool fakeFullscreen = false;
    int probeCount = 0;
    D2dStatusBarWindow sb(actions, GetModuleHandleW(nullptr));
    sb.setFullscreenDetectorForTest([&](HMONITOR) {
      ++probeCount;
      return fakeFullscreen;
    });

    auto hasWsVisible = [](HWND hwnd) {
      return hwnd != nullptr && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE) != 0;
    };
    const bool desktopVisible = IsWindowVisible(GetDesktopWindow()) != FALSE;

    StatusBarUiState st{};
    sb.updateState(st);
    ZG_CHECK(sb.isVisible());
    ZG_CHECK(!sb.isHiddenForFullscreen());
    ZG_CHECK(hasWsVisible(sb.hwnd()));
    if (desktopVisible) {
      ZG_CHECK(IsWindowVisible(sb.hwnd()));
    }

    // Entering fullscreen hides the floating status bar immediately
    fakeFullscreen = true;
    sb.refreshFullscreenState();
    ZG_CHECK(!sb.isVisible());
    ZG_CHECK(sb.isHiddenForFullscreen());
    ZG_CHECK(!hasWsVisible(sb.hwnd()));
    ZG_CHECK(!IsWindowVisible(sb.hwnd()));

    // State/skin updates while in fullscreen stay hidden and keep updated uiState
    st.asciiMode = true;
    sb.updateState(st);
    ZG_CHECK(!sb.isVisible());
    ZG_CHECK(sb.isHiddenForFullscreen());
    ZG_CHECK(!hasWsVisible(sb.hwnd()));
    ZG_CHECK(sb.uiState().asciiMode == true);
    sb.onSkinSettingsChanged();
    ZG_CHECK(!sb.isVisible());
    ZG_CHECK(sb.isHiddenForFullscreen());
    ZG_CHECK(!hasWsVisible(sb.hwnd()));

    // Exiting fullscreen restores the status bar with the latest state
    fakeFullscreen = false;
    sb.refreshFullscreenState();
    ZG_CHECK(sb.isVisible());
    ZG_CHECK(!sb.isHiddenForFullscreen());
    ZG_CHECK(hasWsVisible(sb.hwnd()));
    if (desktopVisible) {
      ZG_CHECK(IsWindowVisible(sb.hwnd()));
    }
    ZG_CHECK(sb.uiState().asciiMode == true);

    // Config mode "off" stays hidden regardless of fullscreen transitions
    {
      std::ofstream f(homeDir / L"config" / L"settings.conf", std::ios::binary | std::ios::trunc);
      f << "skin_statusbar_mode=off\n";
    }
    fakeFullscreen = true;
    sb.onSkinSettingsChanged();
    ZG_CHECK(!sb.isVisible());
    ZG_CHECK(!sb.isHiddenForFullscreen());
    fakeFullscreen = false;
    sb.refreshFullscreenState();
    ZG_CHECK(!sb.isVisible());
    ZG_CHECK(!sb.isHiddenForFullscreen());

    // Switching away from ZheGuang IME (imeActive=false) hides the bar even in "always" mode
    // and keeps it hidden across fullscreen refreshes and skin updates until imeActive becomes true.
    {
      std::ofstream f(homeDir / L"config" / L"settings.conf", std::ios::binary | std::ios::trunc);
      f << "skin_statusbar_mode=always\n";
    }
    st.imeActive = true;
    sb.onSkinSettingsChanged();
    sb.updateState(st);
    ZG_CHECK(sb.isVisible());

    st.imeActive = false;
    const int probesBeforeInactive = probeCount;
    sb.updateState(st);
    ZG_CHECK(!sb.isVisible());
    sb.refreshFullscreenState();
    ZG_CHECK(!sb.isVisible());
    sb.onSkinSettingsChanged();
    ZG_CHECK(!sb.isVisible());
    // When IME is inactive, fullscreen detection must NOT run on updateState/refresh/skin reload.
    ZG_CHECK(probeCount == probesBeforeInactive);

    st.imeActive = true;
    sb.updateState(st);
    ZG_CHECK(sb.isVisible());
    ZG_CHECK(probeCount > probesBeforeInactive);

    sb.hide();
  }

  // 3b. Async background fullscreen probe smoke test (no test override: exercises worker thread,
  // coalesced probing, kWmFullscreenResult delivery, and clean thread join on destruction).
  {
    struct DummyActions final : public IStatusBarActions {
      void onStatusBarToggleAscii() override {}
      void onStatusBarTogglePunct() override {}
      void onStatusBarToggleTraditional() override {}
      void onStatusBarToggleFullShape() override {}
      void onStatusBarOpenAppearance() override {}
      void onStatusBarOpenSettings() override {}
      void onStatusBarHide() override {}
      void onStatusBarPositionChanged(int, int) override {}
    } actions;

    D2dStatusBarWindow asyncSb(actions, GetModuleHandleW(nullptr));
    StatusBarUiState st{};
    st.imeActive = true;
    asyncSb.updateState(st);
    asyncSb.refreshFullscreenState();
    const ULONGLONG t0 = GetTickCount64();
    MSG msg{};
    while (GetTickCount64() - t0 < 80) {
      while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
      }
      Sleep(5);
    }
    asyncSb.setImeActive(false);
    ZG_CHECK(!asyncSb.isVisible());
  }

  // 4. Real Win32 HWND smoke test for isMonitorCoveredByFullscreenApp
  // Session 0 (headless SSH/CI) has an invisible desktop window station where
  // IsWindowVisible() returns FALSE for every HWND, so run this check on interactive desktops.
  if (IsWindowVisible(GetDesktopWindow()) != FALSE) {
    struct DpiCtxGuard {
      DPI_AWARENESS_CONTEXT prev = nullptr;
      DpiCtxGuard()
          : prev(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
      ~DpiCtxGuard() {
        if (prev != nullptr) {
          SetThreadDpiAwarenessContext(prev);
        }
      }
    } dpiGuard;

    HMONITOR primaryMon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    ZG_CHECK(primaryMon != nullptr && GetMonitorInfoW(primaryMon, &mi));

    constexpr const wchar_t* kFsTestClass = L"ZgFullscreenSmokeTestWnd";
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    if (!GetClassInfoExW(inst, kFsTestClass, &wc)) {
      wc.cbSize = sizeof(wc);
      wc.lpfnWndProc = DefWindowProcW;
      wc.hInstance = inst;
      wc.lpszClassName = kFsTestClass;
      RegisterClassExW(&wc);
    }

    struct WndGuard {
      HWND hwnd = nullptr;
      ~WndGuard() {
        if (hwnd != nullptr) DestroyWindow(hwnd);
      }
    } guard;

    const int w = mi.rcMonitor.right - mi.rcMonitor.left;
    const int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    // Use WS_EX_TOPMOST (without WS_EX_NOACTIVATE) so the test window sits above
    // any active Session-1 foreground window without stealing focus.
    guard.hwnd = CreateWindowExW(WS_EX_TOPMOST, kFsTestClass, L"", WS_POPUP,
                                 mi.rcMonitor.left, mi.rcMonitor.top, w, h,
                                 nullptr, nullptr, inst, nullptr);
    ZG_CHECK(guard.hwnd != nullptr);
    SetWindowPos(guard.hwnd, HWND_TOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, w, h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);

    ZG_CHECK(isMonitorCoveredByFullscreenApp(primaryMon, /*selfPid=*/0));
    ZG_CHECK(!isMonitorCoveredByFullscreenApp(primaryMon, GetCurrentProcessId()));

    DestroyWindow(guard.hwnd);
    guard.hwnd = nullptr;
    ZG_CHECK(!isMonitorCoveredByFullscreenApp(primaryMon, /*selfPid=*/0));
  }
}

}  // namespace

int main() {
  try {
    testSkinConfigParsingAndFallbacks();
    testSkinFileLoad();
    testAbgrAccentAndEffectiveSkins();
    testPlacementAndEdgeFlipping();
    testLayoutDpiControlsContrastAndTailFit();
    testSkinPackageAndStyledLayouts();
    testFloatingStatusBarClickToggle();
    testFloatingStatusBarFullscreenAutoHide();
    std::printf("test_m3_popup_ui: all checks passed\n");
    return 0;
  } catch (const std::exception&) {
    return 1;
  }
}
