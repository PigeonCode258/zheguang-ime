// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "core/paths.h"
#include "core/typing_stats.h"
#include "ipc_protocol.h"
#include "popup_presenter.h"
#include "server_engine.h"

#define ZG_CHECK(expr)                                                            \
  do {                                                                            \
    if (!(expr)) {                                                                \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);        \
      throw std::runtime_error(#expr);                                            \
    }                                                                             \
  } while (0)

using namespace zg::ipc;
using namespace zg::server;

namespace {

struct TestEnvGuard {
  std::filesystem::path root;
  std::wstring prevHome;
  bool hadPrev = false;

  TestEnvGuard() {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    root = std::filesystem::path(tmp) /
           (L"zg_srv_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
            std::to_wstring(GetTickCount64()));
    std::filesystem::create_directories(root / "shared");
    std::filesystem::create_directories(root / "data");
    std::filesystem::create_directories(root / "user");
    std::filesystem::create_directories(root / "config");

    // Copy Rime shared assets & data tables
    const std::filesystem::path assetsSrc = zg::utf8Path(ZG_TEST_SHARED_DIR);
    if (std::filesystem::exists(assetsSrc)) {
      std::filesystem::copy(assetsSrc, root / "shared",
                            std::filesystem::copy_options::recursive |
                                std::filesystem::copy_options::overwrite_existing);
    }
    const auto copyTable = [&](const char* dir, const char* file) {
      const std::filesystem::path src = zg::utf8Path(dir) / file;
      if (std::filesystem::exists(src)) {
        std::filesystem::copy_file(src, root / "data" / file,
                                   std::filesystem::copy_options::overwrite_existing);
      }
    };
    copyTable(ZG_TEST_CORE_DATA_DIR, "han_t2s.tsv.gz");
    copyTable(ZG_TEST_CORE_DATA_DIR, "han_s2t.tsv.gz");
    copyTable(ZG_TEST_CORE_DATA_DIR, "symbol_names.tsv");
    copyTable(ZG_TEST_ENGINE_DATA_DIR, "rare_chars.tsv.gz");
    copyTable(ZG_TEST_ENGINE_DATA_DIR, "common_chars.txt");

    DWORD len = GetEnvironmentVariableW(L"ZHEGUANG_HOME", nullptr, 0);
    if (len > 0) {
      hadPrev = true;
      prevHome.resize(len);
      GetEnvironmentVariableW(L"ZHEGUANG_HOME", prevHome.data(), len);
    }
    SetEnvironmentVariableW(L"ZHEGUANG_HOME", root.wstring().c_str());
  }

  ~TestEnvGuard() {
    if (hadPrev) {
      SetEnvironmentVariableW(L"ZHEGUANG_HOME", prevHome.c_str());
    } else {
      SetEnvironmentVariableW(L"ZHEGUANG_HOME", nullptr);
    }
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
  }
};

class RecordingPopup final : public IPopupPresenter {
 public:
  void update(const PopupState& s) override {
    lastState = s;
    visible = s.visible;
    updateCount++;
  }
  void hide() override {
    visible = false;
    hideCount++;
  }
  void onSkinSettingsChanged() override { skinChangedCount++; }

  PopupState lastState{};
  bool visible = false;
  int updateCount = 0;
  int hideCount = 0;
  int skinChangedCount = 0;
};

uint64_t sendHello(ServerEngine& eng, uint64_t connId, uint64_t notifyHwnd = 0, uint32_t notifyMsg = 0) {
  HelloRequest req{GetCurrentProcessId(), 64, 0, notifyHwnd, notifyMsg};
  const auto p = encodeHelloRequest(req);
  MsgHeader hdr{kMagic, kProtocolVersion, OP_HELLO, kFlagNone, 0};
  const auto frame = eng.handleRequest(connId, hdr, p.data(), p.size());
  ZG_CHECK(frame.size() >= 4 + sizeof(MsgHeader) + 8);
  MsgHeader rh{};
  const uint8_t* rp = nullptr;
  size_t rlen = 0;
  ZG_CHECK(decodeBodyHeader(frame.data() + 4, frame.size() - 4, rh, rp, rlen));
  ZG_CHECK(rh.flags == kFlagNone);
  HelloResponse hr{};
  ZG_CHECK(decodeHelloResponse(rp, rlen, hr));
  ZG_CHECK(hr.sessionId != 0);
  return hr.sessionId;
}

KeyEventResponse sendKey(ServerEngine& eng, uint64_t connId, uint64_t sid,
                         uint16_t ch, uint16_t vk, uint16_t mods = 0,
                         const std::string& before = "", const std::string& after = "",
                         bool expectError = false) {
  WireKeyEvent ev;
  ev.charCode = ch;
  ev.vkCode = vk;
  ev.mods = mods;
  ev.surroundingBeforeUTF8 = before;
  ev.surroundingAfterUTF8 = after;
  const auto p = encodeKeyEvent(ev);
  MsgHeader hdr{kMagic, kProtocolVersion, OP_KEY_EVENT, kFlagNone, sid};
  const auto frame = eng.handleRequest(connId, hdr, p.data(), p.size());
  ZG_CHECK(!frame.empty());
  MsgHeader rh{};
  const uint8_t* rp = nullptr;
  size_t rlen = 0;
  ZG_CHECK(decodeBodyHeader(frame.data() + 4, frame.size() - 4, rh, rp, rlen));
  if (expectError) {
    ZG_CHECK(rh.flags == kFlagError);
    return {};
  }
  ZG_CHECK(rh.flags == kFlagNone);
  KeyEventResponse resp{};
  ZG_CHECK(decodeKeyEventResponse(rp, rlen, resp));
  return resp;
}

FocusResponse sendFocus(ServerEngine& eng, uint64_t connId, uint64_t sid, uint8_t focused) {
  FocusRequest req{focused, {}};
  const auto p = encodeFocusRequest(req);
  MsgHeader hdr{kMagic, kProtocolVersion, OP_FOCUS, kFlagNone, sid};
  const auto frame = eng.handleRequest(connId, hdr, p.data(), p.size());
  ZG_CHECK(!frame.empty());
  MsgHeader rh{};
  const uint8_t* rp = nullptr;
  size_t rlen = 0;
  ZG_CHECK(decodeBodyHeader(frame.data() + 4, frame.size() - 4, rh, rp, rlen));
  ZG_CHECK(rh.flags == kFlagNone);
  FocusResponse resp{};
  ZG_CHECK(decodeFocusResponse(rp, rlen, resp));
  return resp;
}

ToggleOptionResponse sendToggleOption(ServerEngine& eng, uint64_t connId, uint64_t sid,
                                      const std::string& optionName, uint8_t value) {
  ToggleOptionRequest req{optionName, value};
  const auto p = encodeToggleOptionRequest(req);
  MsgHeader hdr{kMagic, kProtocolVersion, OP_TOGGLE_OPTION, kFlagNone, sid};
  const auto frame = eng.handleRequest(connId, hdr, p.data(), p.size());
  ZG_CHECK(!frame.empty());
  MsgHeader rh{};
  const uint8_t* rp = nullptr;
  size_t rlen = 0;
  ZG_CHECK(decodeBodyHeader(frame.data() + 4, frame.size() - 4, rh, rp, rlen));
  ZG_CHECK(rh.flags == kFlagNone);
  ToggleOptionResponse resp{};
  ZG_CHECK(decodeToggleOptionResponse(rp, rlen, resp));
  return resp;
}

void sendEnd(ServerEngine& eng, uint64_t connId, uint64_t sid) {
  MsgHeader hdr{kMagic, kProtocolVersion, OP_END_SESSION, kFlagNone, sid};
  const auto frame = eng.handleRequest(connId, hdr, nullptr, 0);
  ZG_CHECK(!frame.empty());
}

void waitDeployIdle(ServerEngine& eng) {
  for (int i = 0; i < 100 && eng.isDeployRunning(); ++i) {
    Sleep(50);
  }
  ZG_CHECK(!eng.isDeployRunning());
}

}  // namespace

int runTests() {
  TestEnvGuard env;
  ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                       "schema=zheguang_pinyin\n"
                       "skin_mode=dark\n"
                       "skin_preset=qingci\n"));

  ServerEngine eng;
  auto popupHolder = std::make_unique<RecordingPopup>();
  RecordingPopup* popup = popupHolder.get();
  eng.setPopupPresenter(std::move(popupHolder));
  ZG_CHECK(eng.initialize());
  ZG_CHECK(eng.deploySyncNow(false));

  // 1. Multi-session isolation, embed_preedit=false (default: popup preedit) & basic commit
  {
    const uint64_t s1 = sendHello(eng, 1);
    const uint64_t s2 = sendHello(eng, 2);
    ZG_CHECK(s1 != s2);

    // Note: vkCode intentionally matches charCode ('n' = VK_DECIMAL) to verify charCode priority
    for (char c : std::string("nihao")) {
      auto r = sendKey(eng, 1, s1, static_cast<uint16_t>(c), static_cast<uint16_t>(c));
      ZG_CHECK(r.eaten == 1 && r.showPopup == 1);
      ZG_CHECK(r.preeditUTF8.empty());
    }
    ZG_CHECK(popup->visible && popup->lastState.preedit == "ni'hao");

    auto r2 = sendKey(eng, 2, s2, 'w', 'w');
    ZG_CHECK(r2.eaten == 1 && r2.preeditUTF8.empty());
    ZG_CHECK(popup->visible && popup->lastState.preedit.find("w") != std::string::npos);
    ZG_CHECK(popup->lastState.preedit.find("ni") == std::string::npos);

    auto commit1 = sendKey(eng, 1, s1, 0, VK_SPACE);
    ZG_CHECK(commit1.commitTextUTF8 == "你好");

    // Unknown sessionId returns kFlagError cleanly
    sendKey(eng, 1, 0xDEADBEEFULL, 'n', 'n', 0, "", "", true);

    sendEnd(eng, 1, s1);
    sendEnd(eng, 2, s2);
  }

  // 1b. embed_preedit=true routes preedit to TSF textbox and hides popup preedit row
  {
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "embed_preedit=true\n"
                         "skin_mode=dark\n"
                         "skin_preset=qingci\n"));
    const uint64_t sEmb = sendHello(eng, 10);
    auto r = sendKey(eng, 10, sEmb, 'w', 'w');
    ZG_CHECK(r.eaten == 1 && r.showPopup == 1);
    ZG_CHECK(r.preeditUTF8.find("w") != std::string::npos);
    ZG_CHECK(popup->visible && popup->lastState.preedit.empty());
    sendKey(eng, 10, sEmb, 0, VK_ESCAPE);
    sendEnd(eng, 10, sEmb);

    // Restore default embed_preedit=false
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "skin_mode=dark\n"
                         "skin_preset=qingci\n"));
  }

  // 2. Shift tap, default Ctrl+Shift+F pass-through, menu traditional toggle (preserving skin_*), & literals
  {
    const uint64_t s = sendHello(eng, 3);
    // Shift down -> not eaten, Shift up quickly -> toggles ascii_mode
    auto sd = sendKey(eng, 3, s, 0, VK_SHIFT, kModShift);
    ZG_CHECK(sd.eaten == 0);
    auto su = sendKey(eng, 3, s, 0, VK_SHIFT, kModKeyUp);
    ZG_CHECK(su.eaten == 1 && su.asciiMode == 1);

    // Shift tap back to Chinese
    auto st = sendKey(eng, 3, s, 0, 0, kModShiftTap);
    ZG_CHECK(st.eaten == 1 && st.asciiMode == 0);

    // By default (traditional_shortcut=none), Ctrl+Shift+F MUST NOT be eaten!
    auto csf = sendKey(eng, 3, s, 0, 'F', kModCtrl | kModShift);
    ZG_CHECK(csf.eaten == 0 && csf.traditional == 0);

    // Tray menu toggle -> traditional=1 & preserves skin_preset=qingci
    eng.toggleTraditionalFromMenu();
    const std::string savedConf = zg::readFile(zg::settingsFilePath());
    ZG_CHECK(savedConf.find("skin_preset=qingci") != std::string::npos);
    ZG_CHECK(savedConf.find("traditional=true") != std::string::npos);

    // Default capital_english_compose=true: leading Shift+A enters capitalized English word mode
    auto leadUpper = sendKey(eng, 3, s, 'A', 'A', kModShift);
    ZG_CHECK(leadUpper.eaten == 1 && popup->visible && popup->lastState.preedit == "A");
    for (char c : std::string("pple")) sendKey(eng, 3, s, c, c);
    ZG_CHECK(popup->visible && popup->lastState.preedit == "Apple");
    ZG_CHECK(!popup->lastState.candidates.empty() &&
             popup->lastState.candidates.front().text == "Apple");
    auto spApple = sendKey(eng, 3, s, 0, VK_SPACE);
    ZG_CHECK(spApple.commitTextUTF8 == "Apple" && !popup->visible);

    // Learned OOV word in English word mode reappears on next prefix
    sendKey(eng, 3, s, 'Z', 'Z', kModShift);
    for (char c : std::string("he")) sendKey(eng, 3, s, c, c);
    sendKey(eng, 3, s, 'G', 'G', kModShift);
    for (char c : std::string("uang")) sendKey(eng, 3, s, c, c);
    auto retZg = sendKey(eng, 3, s, 0, VK_RETURN);
    ZG_CHECK(retZg.commitTextUTF8 == "ZheGuang" && !popup->visible);
    sendKey(eng, 3, s, 'Z', 'Z', kModShift);
    for (char c : std::string("he")) sendKey(eng, 3, s, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty() &&
             popup->lastState.candidates.front().text == "ZheGuang");
    auto escZg = sendKey(eng, 3, s, 0, VK_ESCAPE);
    ZG_CHECK(escZg.eaten == 1 && !popup->visible);

    // CapsLock A still passes straight through even when capital_english_compose=true
    auto capsUpper = sendKey(eng, 3, s, 'A', 'A', kModCapsLock);
    ZG_CHECK(capsUpper.eaten == 0 && capsUpper.preeditUTF8.empty() && !popup->visible);

    // Interleaved uppercase literal + LIFO backspace
    for (char c : std::string("ni")) sendKey(eng, 3, s, c, c);
    auto lit = sendKey(eng, 3, s, 'A', 'A', kModShift);
    ZG_CHECK(lit.eaten == 1 && lit.preeditUTF8.empty());
    ZG_CHECK(popup->visible && popup->lastState.preedit.find("A") != std::string::npos);
    // Backspace deletes 'A', re-type 'A' and finish "nihao"
    auto bs = sendKey(eng, 3, s, 0, VK_BACK);
    ZG_CHECK(bs.eaten == 1 && popup->lastState.preedit.find("A") == std::string::npos);
    sendKey(eng, 3, s, 'A', 'A', kModShift);
    for (char c : std::string("hao")) sendKey(eng, 3, s, c, c);
    auto sp = sendKey(eng, 3, s, 0, VK_SPACE);
    ZG_CHECK(sp.commitTextUTF8 == "你A好");

    // Toggle back to simplified via tray menu
    eng.toggleTraditionalFromMenu();
    sendEnd(eng, 3, s);

    // With capital_english_compose=false, leading Shift+A passes straight through
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "capital_english_compose=false\n"
                         "skin_preset=qingci\n"));
    eng.onIdleTick();
    const uint64_t sOff = sendHello(eng, 31);
    auto leadOff = sendKey(eng, 31, sOff, 'A', 'A', kModShift);
    ZG_CHECK(leadOff.eaten == 0 && leadOff.preeditUTF8.empty() && !popup->visible);
    sendEnd(eng, 31, sOff);
  }

  // 3. Punctuation: auto-pair, digit guard, closing-punct skip, invalid UTF-8
  {
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "auto_pair=true\n"
                         "skin_mode=dark\n"
                         "skin_preset=qingci\n"));
    const uint64_t s = sendHello(eng, 4);
    auto pOpen = sendKey(eng, 4, s, '(', '9', kModShift);
    ZG_CHECK(pOpen.commitTextUTF8 == "（）" && pOpen.cursorBackSteps == 1);

    auto pDigit = sendKey(eng, 4, s, '.', VK_OEM_PERIOD, 0, "11", "");
    ZG_CHECK(pDigit.commitTextUTF8 == "." && pDigit.cursorBackSteps == 0);

    // Backspace after smart ASCII '.' restores normal Chinese '。'
    auto pBs1 = sendKey(eng, 4, s, 0, VK_BACK, 0, "11.", "");
    ZG_CHECK(pBs1.eaten == 0);
    auto pAfterBs1 = sendKey(eng, 4, s, '.', VK_OEM_PERIOD, 0, "11", "");
    ZG_CHECK(pAfterBs1.commitTextUTF8 == "。");

    // English word before '.' / ',' -> ASCII '.' / ','; Backspace restores Chinese '。' / '，'
    auto pWww = sendKey(eng, 4, s, '.', VK_OEM_PERIOD, 0, "www", "");
    ZG_CHECK(pWww.commitTextUTF8 == ".");
    sendKey(eng, 4, s, 0, VK_BACK, 0, "www.", "");
    auto pWwwAfterBs = sendKey(eng, 4, s, '.', VK_OEM_PERIOD, 0, "www", "");
    ZG_CHECK(pWwwAfterBs.commitTextUTF8 == "。");

    auto pEnComma = sendKey(eng, 4, s, ',', VK_OEM_COMMA, 0, "hello", "");
    ZG_CHECK(pEnComma.commitTextUTF8 == ",");
    sendKey(eng, 4, s, 0, VK_BACK, 0, "hello,", "");
    auto pEnCommaAfterBs = sendKey(eng, 4, s, ',', VK_OEM_COMMA, 0, "hello", "");
    ZG_CHECK(pEnCommaAfterBs.commitTextUTF8 == "，");

    // Typing a new digit after Backspace re-enables smart ASCII punctuation
    sendKey(eng, 4, s, 0, VK_BACK, 0, "11", "");
    sendKey(eng, 4, s, '2', '2', 0, "1", "");
    auto pReenabled = sendKey(eng, 4, s, '.', VK_OEM_PERIOD, 0, "12", "");
    ZG_CHECK(pReenabled.commitTextUTF8 == ".");

    // Composing typo Backspace does NOT suppress smart punct; works even without surroundingText
    for (char c : std::string("wwwx")) sendKey(eng, 4, s, c, c);
    sendKey(eng, 4, s, 0, VK_BACK);  // deletes 'x' inside composition
    auto pRawWww = sendKey(eng, 4, s, 0, VK_RETURN);
    ZG_CHECK(pRawWww.commitTextUTF8 == "www");
    auto pFallbackDot = sendKey(eng, 4, s, '.', VK_OEM_PERIOD, 0, "", "");
    ZG_CHECK(pFallbackDot.commitTextUTF8 == ".");
    sendKey(eng, 4, s, 0, VK_BACK, 0, "", "");
    auto pFallbackAfterBs = sendKey(eng, 4, s, '.', VK_OEM_PERIOD, 0, "", "");
    ZG_CHECK(pFallbackAfterBs.commitTextUTF8 == "。");

    // Composing Chinese word right after stale surrounding digits commits Chinese '。'
    sendKey(eng, 4, s, 'n', 'n');
    sendKey(eng, 4, s, 'i', 'i');
    auto pNiDot = sendKey(eng, 4, s, '.', VK_OEM_PERIOD, 0, "123", "");
    ZG_CHECK(pNiDot.commitTextUTF8 == "你。");

    // Auto-pair closing skip still wins for ')' and '\'' after English letters
    auto pSkip = sendKey(eng, 4, s, ')', 0, 0, "abc", "）");
    ZG_CHECK(pSkip.eaten == 1 && pSkip.commitTextUTF8.empty() && pSkip.cursorBackSteps == -1);
    auto pSkipQuote = sendKey(eng, 4, s, '\'', VK_OEM_7, 0, "abc", "’");
    ZG_CHECK(pSkipQuote.eaten == 1 && pSkipQuote.commitTextUTF8.empty() && pSkipQuote.cursorBackSteps == -1);
    auto pApostrophe = sendKey(eng, 4, s, '\'', VK_OEM_7, 0, "don", "");
    ZG_CHECK(pApostrophe.commitTextUTF8 == "'");

    const std::string bad4k(4096, '\xFF');
    auto pInvalid = sendKey(eng, 4, s, 'n', 'n', 0, bad4k, "");
    ZG_CHECK(pInvalid.eaten == 1);
    sendEnd(eng, 4, s);
  }

  // 4. Hot-reload schema to Xiaohe DP & active-session fuzzy enable -> disable (.custom.yaml delete)
  {
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_flypy\n"
                         "fuzzy_enabled=false\n"
                         "skin_mode=dark\n"
                         "skin_preset=qingci\n"));
    const uint64_t s = sendHello(eng, 5);
    for (char c : std::string("nihc")) sendKey(eng, 5, s, c, c);
    auto sp = sendKey(eng, 5, s, 0, VK_SPACE);
    ZG_CHECK(sp.commitTextUTF8 == "你好");
    sendEnd(eng, 5, s);

    // Switch back to full pinyin with fuzzy disabled; check "zongguo" -> "总过" WITHOUT committing
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "fuzzy_enabled=false\n"
                         "correction=false\n"));
    const uint64_t sFuz = sendHello(eng, 5);
    for (char c : std::string("zongguo")) sendKey(eng, 5, sFuz, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text == "总过");
    sendKey(eng, 5, sFuz, 0, VK_ESCAPE);

    // Compose "ni" and turn on fuzzy zh_z -> deploy MUST defer!
    sendKey(eng, 5, sFuz, 'n', 'n');
    sendKey(eng, 5, sFuz, 'i', 'i');
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "fuzzy_enabled=true\n"
                         "fuzzy_rules=zh_z\n"
                         "correction=false\n"));
    eng.onIdleTick();
    Sleep(1050);
    eng.onIdleTick();
    ZG_CHECK(!eng.isDeployRunning());
    auto rH = sendKey(eng, 5, sFuz, 'h', 'h');
    ZG_CHECK(rH.eaten == 1 && popup->visible &&
             (popup->lastState.preedit.find("ni'h") != std::string::npos ||
              popup->lastState.preedit.find("ni h") != std::string::npos ||
              popup->lastState.preedit.find("nih") != std::string::npos));

    // Clear composition and let idle deploy run
    sendKey(eng, 5, sFuz, 0, VK_ESCAPE);
    Sleep(1050);
    eng.onIdleTick();
    waitDeployIdle(eng);

    const std::filesystem::path customYaml =
        zg::utf8Path(zg::userDir() + "/zheguang_pinyin.custom.yaml");
    ZG_CHECK(std::filesystem::exists(customYaml));

    // Check "zongguo" -> "中国" on active session WITHOUT committing yet (VK_ESCAPE)
    for (char c : std::string("zongguo")) sendKey(eng, 5, sFuz, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text == "中国");
    sendKey(eng, 5, sFuz, 0, VK_ESCAPE);

    // Disable fuzzy while sFuz remains open -> .custom.yaml deleted & active session reverts to "总过"
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "fuzzy_enabled=false\n"
                         "correction=false\n"));
    Sleep(1050);
    eng.onIdleTick();
    waitDeployIdle(eng);
    ZG_CHECK(!std::filesystem::exists(customYaml));

    for (char c : std::string("zongguo")) sendKey(eng, 5, sFuz, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text == "总过");
    auto zgDisableCommit = sendKey(eng, 5, sFuz, 0, VK_SPACE);
    ZG_CHECK(zgDisableCommit.commitTextUTF8 == "总过");

    const uint64_t sFresh = sendHello(eng, 5);
    for (char c : std::string("zongguo")) sendKey(eng, 5, sFresh, c, c);
    auto zgFreshCommit = sendKey(eng, 5, sFresh, 0, VK_SPACE);
    ZG_CHECK(zgFreshCommit.commitTextUTF8 == "总过");

    sendEnd(eng, 5, sFresh);
    sendEnd(eng, 5, sFuz);
  }

  // 4b. ascii_mode & traditional preservation across background deploy, deploySyncNow,
  //     schemaChanged, and IPC during active deployRunning_
  {
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "fuzzy_enabled=false\n"
                         "traditional=false\n"));
    const uint64_t sEn = sendHello(eng, 7);
    const uint64_t sZh = sendHello(eng, 7);
    auto st = sendKey(eng, 7, sEn, 0, 0, kModShiftTap);
    ZG_CHECK(st.eaten == 1 && st.asciiMode == 1);

    // Trigger background deploy and exercise OP_HELLO, OP_FOCUS, OP_KEY_EVENT immediately
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "fuzzy_enabled=true\n"
                         "fuzzy_rules=zh_z\n"
                         "traditional=false\n"));
    Sleep(1050);
    eng.onIdleTick();

    const uint64_t sDuring = sendHello(eng, 7);
    auto foc = sendFocus(eng, 7, sDuring, 1);
    ZG_CHECK(foc.ack == 1);
    if (eng.isDeployRunning()) {
      // Idle tick & composingAnywhere() must return immediately without blocking on RimeEngine mutex.
      ZG_CHECK(!eng.composingAnywhere());
      eng.onIdleTick();
    }
    auto rEnDuring = sendKey(eng, 7, sEn, 'a', 'a');
    ZG_CHECK(rEnDuring.eaten == 0 && rEnDuring.asciiMode == 1 && rEnDuring.preeditUTF8.empty());
    auto rDuring = sendKey(eng, 7, sDuring, 'n', 'n');
    ZG_CHECK(rDuring.eaten == 1 && rDuring.asciiMode == 0 &&
             popup->visible && popup->lastState.preedit.find("n") != std::string::npos);
    sendKey(eng, 7, sDuring, 0, VK_ESCAPE);
    sendEnd(eng, 7, sDuring);
    waitDeployIdle(eng);

    // After background deploy finishes: sEn stays English, sZh stays Chinese, fresh sNew starts Chinese
    auto rEnAfter = sendKey(eng, 7, sEn, 'a', 'a');
    ZG_CHECK(rEnAfter.eaten == 0 && rEnAfter.asciiMode == 1 && rEnAfter.preeditUTF8.empty());
    auto rZhAfter = sendKey(eng, 7, sZh, 'n', 'n');
    ZG_CHECK(rZhAfter.eaten == 1 && rZhAfter.asciiMode == 0 &&
             popup->visible && popup->lastState.preedit.find("n") != std::string::npos);
    sendKey(eng, 7, sZh, 0, VK_ESCAPE);

    const uint64_t sNew = sendHello(eng, 7);
    auto rNew = sendKey(eng, 7, sNew, 'n', 'n');
    ZG_CHECK(rNew.eaten == 1 && rNew.asciiMode == 0);
    sendKey(eng, 7, sNew, 0, VK_ESCAPE);
    sendEnd(eng, 7, sNew);

    // schemaChanged preserves sEn ascii_mode == 1
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_flypy\n"
                         "fuzzy_enabled=false\n"
                         "traditional=false\n"));
    Sleep(1050);
    eng.onIdleTick();
    waitDeployIdle(eng);
    auto rEnSchema = sendKey(eng, 7, sEn, 'a', 'a');
    ZG_CHECK(rEnSchema.eaten == 0 && rEnSchema.asciiMode == 1);

    // Per-session traditional toggled via OP_TOGGLE_OPTION survives deploySyncNow alongside asciiMode
    auto tog = sendToggleOption(eng, 7, sEn, "traditional", 1);
    ZG_CHECK(tog.asciiMode == 1 && tog.traditional == 1);
    ZG_CHECK(eng.deploySyncNow(false));
    auto rEnSync = sendKey(eng, 7, sEn, 'a', 'a');
    ZG_CHECK(rEnSync.eaten == 0 && rEnSync.asciiMode == 1 && rEnSync.traditional == 1);

    sendEnd(eng, 7, sEn);
    sendEnd(eng, 7, sZh);
  }

  // 4c. Single-syllable "shi" fetchLimit paging past index 40 (pages 4, 5, 6 distinct candidates)
  {
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "fuzzy_enabled=false\n"
                         "traditional=false\n"));
    Sleep(1050);
    eng.onIdleTick();
    waitDeployIdle(eng);

    const uint64_t s = sendHello(eng, 8);
    for (char c : std::string("shi")) sendKey(eng, 8, s, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.hasNextPage);

    std::set<std::string> seen;
    for (const auto& c : popup->lastState.candidates) {
      seen.insert(c.text);
    }
    for (int page = 1; page <= 6; ++page) {
      auto pg = sendKey(eng, 8, s, '=', VK_OEM_PLUS);
      ZG_CHECK(pg.eaten == 1 && pg.showPopup == 1);
      ZG_CHECK(popup->visible && popup->lastState.page == page);
      ZG_CHECK(!popup->lastState.candidates.empty());
      size_t newlySeen = 0;
      for (const auto& c : popup->lastState.candidates) {
        if (seen.insert(c.text).second) {
          ++newlySeen;
        }
      }
      ZG_CHECK(newlySeen > 0);
    }
    ZG_CHECK(seen.size() >= 55);
    sendKey(eng, 8, s, 0, VK_ESCAPE);
    sendEnd(eng, 8, s);
  }

  // 4d. Mid-composition custom traditional_shortcut & OP_TOGGLE_OPTION on "zhognguo" refreshes correction & commits "中國"
  {
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "fuzzy_enabled=false\n"
                         "traditional=false\n"
                         "traditional_shortcut=Ctrl+Alt+T\n"
                         "skin_mode=dark\n"
                         "skin_preset=qingci\n"));
    const uint64_t s = sendHello(eng, 9);
    for (char c : std::string("zhognguo")) sendKey(eng, 9, s, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text == "中国");

    // Ctrl+Shift+F is still NOT eaten when custom shortcut is Ctrl+Alt+T
    auto csf = sendKey(eng, 9, s, 0, 'F', kModCtrl | kModShift);
    ZG_CHECK(csf.eaten == 0 && csf.traditional == 0);

    // Custom shortcut Ctrl+Alt+T toggles traditional mid-composition
    auto tr = sendKey(eng, 9, s, 0, 'T', kModCtrl | kModAlt);
    ZG_CHECK(tr.eaten == 1 && tr.traditional == 1 && tr.showPopup == 1);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text == "中國");

    // OP_TOGGLE_OPTION mid-composition also refreshes popup & probe cache
    auto togOff = sendToggleOption(eng, 9, s, "traditional", 0);
    ZG_CHECK(togOff.traditional == 0);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text == "中国");

    auto togOn = sendToggleOption(eng, 9, s, "traditional", 1);
    ZG_CHECK(togOn.traditional == 1);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text == "中國");

    auto commitTrad = sendKey(eng, 9, s, 0, VK_SPACE);
    ZG_CHECK(commitTrad.commitTextUTF8 == "中國");

    sendKey(eng, 9, s, 0, 'T', kModCtrl | kModAlt);
    sendEnd(eng, 9, s);
  }

  // 5. Popup click + reverse commit + destroyed notify HWND safety
  {
    const uint64_t s = sendHello(eng, 6, 0x12345678ULL, WM_APP + 77);
    for (char c : std::string("nihao")) sendKey(eng, 6, s, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    eng.selectCandidateFromPopup(s, 0);
    MsgHeader pollHdr{kMagic, kProtocolVersion, OP_POLL_PENDING_COMMIT, kFlagNone, s};
    const auto frame = eng.handleRequest(6, pollHdr, nullptr, 0);
    MsgHeader rh{};
    const uint8_t* rp = nullptr;
    size_t rlen = 0;
    ZG_CHECK(decodeBodyHeader(frame.data() + 4, frame.size() - 4, rh, rp, rlen));
    PollPendingCommitResponse pr{};
    ZG_CHECK(decodePollPendingCommitResponse(rp, rlen, pr));
    ZG_CHECK(pr.commitTextUTF8 == "你好");

    // Abrupt disconnect cleanup
    eng.onConnectionDisconnected(6);
    ZG_CHECK(eng.sessionCount() == 0);
  }

  // 5b. Linux input behavior parity: BackspaceDemote, Ctrl+Delete, page_size guard, full_shape
  {
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "page_size=5\n"
                         "delete_candidate_shortcut=both\n"
                         "full_shape=false\n"));
    const uint64_t s = sendHello(eng, 10);

    // (a) page_size=5: digit '6' must be swallowed without selecting off-page candidate
    for (char c : std::string("shi")) sendKey(eng, 10, s, c, c);
    ZG_CHECK(popup->visible && popup->lastState.candidates.size() == 5);
    auto r6 = sendKey(eng, 10, s, '6', '6');
    ZG_CHECK(r6.eaten == 1 && r6.commitTextUTF8.empty() && popup->visible);
    sendKey(eng, 10, s, 0, VK_ESCAPE);

    // (b) BackspaceDemote: commit slot 0 ("你好"), backspace twice, retype "nihao" -> "你好" demoted
    for (char c : std::string("nihao")) sendKey(eng, 10, s, c, c);
    auto cTop = sendKey(eng, 10, s, 0, VK_SPACE);
    ZG_CHECK(cTop.commitTextUTF8 == "你好");
    sendKey(eng, 10, s, 0, VK_BACK);
    sendKey(eng, 10, s, 0, VK_BACK);
    for (char c : std::string("nihao")) sendKey(eng, 10, s, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text != "你好");
    sendKey(eng, 10, s, 0, VK_ESCAPE);

    // (c) Ctrl+Delete blocks current top candidate and refreshes immediately
    for (char c : std::string("ceshi")) sendKey(eng, 10, s, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    const std::string topBefore = popup->lastState.candidates.front().text;
    auto delResp = sendKey(eng, 10, s, 0, VK_DELETE, kModCtrl);
    ZG_CHECK(delResp.eaten == 1 && popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text != topBefore);
    sendKey(eng, 10, s, 0, VK_ESCAPE);

    // (d) full_shape=true converts space/digits to full-width
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "full_shape=true\n"));
    eng.onIdleTick();
    auto fwDigit = sendKey(eng, 10, s, '1', '1');
    ZG_CHECK(fwDigit.eaten == 1 && fwDigit.commitTextUTF8 == "\xEF\xBC\x91");  // １
    auto fwSpace = sendKey(eng, 10, s, ' ', VK_SPACE);
    ZG_CHECK(fwSpace.eaten == 1 && fwSpace.commitTextUTF8 == "\xE3\x80\x80");  // 全角空格

    sendEnd(eng, 10, s);
  }

  // 6. Verify TypingStats flushed to disk
  {
    const zg::TypingStatsRepository repo(zg::typingStatsDir());
    const auto st = repo.read(zg::TypingStatsSession::defaultToday());
    ZG_CHECK(st.committed > 0 && st.keystrokes > 0 && st.commits > 0);
  }

  // 7. Verify show_tray_icon hot-reload callback & preservation across menu toggles
  {
    std::vector<bool> trayEvents;
    eng.setTrayVisibilityCallback([&trayEvents](bool visible) {
      trayEvents.push_back(visible);
    });
    ZG_CHECK(eng.showTrayIcon() == true);

    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "show_tray_icon=false\n"));
    eng.onIdleTick();
    ZG_CHECK(eng.showTrayIcon() == false);
    ZG_CHECK(trayEvents.size() == 1 && trayEvents.back() == false);

    // Menu toggle preserves show_tray_icon=false
    eng.toggleTraditionalFromMenu();
    ZG_CHECK(eng.showTrayIcon() == false);
    const std::string saved = zg::readFile(zg::settingsFilePath());
    ZG_CHECK(saved.find("show_tray_icon=false") != std::string::npos);

    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "show_tray_icon=true\n"));
    eng.onIdleTick();
    ZG_CHECK(eng.showTrayIcon() == true);
    ZG_CHECK(trayEvents.size() == 2 && trayEvents.back() == true);
    eng.setTrayVisibilityCallback({});
  }

  // 8. Verify switch_behavior on OP_RESET (commit_raw / commit_composing / commit_preview / clear)
  {
    const auto sendReset = [&](uint64_t connId, uint64_t sid) -> std::string {
      const auto f = encodeFrame(OP_RESET, kFlagNone, sid, {});
      MsgHeader h{};
      const uint8_t* pl = nullptr;
      size_t plLen = 0;
      ZG_CHECK(decodeBodyHeader(f.data() + 4, f.size() - 4, h, pl, plLen));
      const auto rf = eng.handleRequest(connId, h, pl, plLen);
      ZG_CHECK(!rf.empty());
      MsgHeader rh{};
      const uint8_t* rpl = nullptr;
      size_t rplLen = 0;
      ZG_CHECK(decodeBodyHeader(rf.data() + 4, rf.size() - 4, rh, rpl, rplLen));
      ResetResponse rr{};
      ZG_CHECK(decodeResetResponse(rpl, rplLen, rr));
      return rr.commitOrClearUTF8;
    };

    const uint64_t s = sendHello(eng, 11);

    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "switch_behavior=commit_raw\n"));
    eng.onIdleTick();
    for (char c : std::string("nihao")) sendKey(eng, 11, s, c, c);
    ZG_CHECK(sendReset(11, s) == "nihao");

    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "switch_behavior=commit_composing\n"));
    eng.onIdleTick();
    for (char c : std::string("nihao")) sendKey(eng, 11, s, c, c);
    const std::string compOut = sendReset(11, s);
    ZG_CHECK(compOut == "ni'hao");

    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "switch_behavior=commit_preview\n"));
    eng.onIdleTick();
    for (char c : std::string("nihao")) sendKey(eng, 11, s, c, c);
    ZG_CHECK(sendReset(11, s) == "你好");

    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "switch_behavior=clear\n"));
    eng.onIdleTick();
    for (char c : std::string("nihao")) sendKey(eng, 11, s, c, c);
    ZG_CHECK(sendReset(11, s).empty());

    sendEnd(eng, 11, s);
  }

  // 9. Status bar click toggles work even with zero active sessions & carry into new sessions
  {
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "chinese_punct=true\n"
                         "traditional=false\n"
                         "full_shape=false\n"));
    eng.onIdleTick();

    TrayMenuState latestSb{};
    int sbUpdates = 0;
    eng.setStatusBarCallbacks(
        [&](const TrayMenuState& st) {
          latestSb = st;
          ++sbUpdates;
        },
        {});
    ZG_CHECK(sbUpdates >= 1);
    ZG_CHECK(latestSb.asciiMode == false);
    ZG_CHECK(latestSb.chinesePunct == true);
    ZG_CHECK(latestSb.traditional == false);
    ZG_CHECK(latestSb.fullShape == false);

    // Toggle all 4 status bar modes with ZERO active TSF sessions
    eng.switchInputModeFromMenu(/*asciiMode=*/true, {});
    ZG_CHECK(eng.trayMenuStateThreadSafe().asciiMode == true);
    ZG_CHECK(latestSb.asciiMode == true);

    eng.toggleChinesePunctFromMenu();
    ZG_CHECK(latestSb.chinesePunct == false);

    eng.toggleTraditionalFromMenu();
    ZG_CHECK(latestSb.traditional == true);

    eng.toggleFullShapeFromMenu();
    ZG_CHECK(latestSb.fullShape == true);

    // A newly connected session inherits asciiMode=true + full_shape=true toggled on the status bar
    const uint64_t sAfter = sendHello(eng, 12);
    auto rEnFull = sendKey(eng, 12, sAfter, 'a', 'a');
    ZG_CHECK(rEnFull.eaten == 1 && rEnFull.asciiMode == 1 && rEnFull.commitTextUTF8 == "ａ");

    // Toggle full_shape back to half-width -> English letter passes through directly
    eng.toggleFullShapeFromMenu();
    ZG_CHECK(latestSb.fullShape == false);
    auto rEnHalf = sendKey(eng, 12, sAfter, 'a', 'a');
    ZG_CHECK(rEnHalf.eaten == 0 && rEnHalf.asciiMode == 1);

    // Toggle back to Chinese while active -> immediately composes Chinese
    eng.switchInputModeFromMenu(/*asciiMode=*/false, {});
    ZG_CHECK(latestSb.asciiMode == false);
    auto rZh = sendKey(eng, 12, sAfter, 'n', 'n');
    ZG_CHECK(rZh.eaten == 1 && rZh.asciiMode == 0);

    // Toggle to English mid-composition -> commits raw via pendingCommits and hides popup
    eng.switchInputModeFromMenu(/*asciiMode=*/true, {});
    ZG_CHECK(!popup->visible);
    {
      const auto f = encodeFrame(OP_POLL_PENDING_COMMIT, kFlagNone, sAfter, {});
      MsgHeader h{};
      const uint8_t* pl = nullptr;
      size_t plLen = 0;
      ZG_CHECK(decodeBodyHeader(f.data() + 4, f.size() - 4, h, pl, plLen));
      const auto rf = eng.handleRequest(12, h, pl, plLen);
      ZG_CHECK(!rf.empty());
      MsgHeader rh{};
      const uint8_t* rpl = nullptr;
      size_t rplLen = 0;
      ZG_CHECK(decodeBodyHeader(rf.data() + 4, rf.size() - 4, rh, rpl, rplLen));
      PollPendingCommitResponse pr{};
      ZG_CHECK(decodePollPendingCommitResponse(rpl, rplLen, pr));
      ZG_CHECK(pr.commitTextUTF8 == "n");
    }

    // Restore defaults cleanly (fullShape is already false)
    eng.switchInputModeFromMenu(/*asciiMode=*/false, {});
    eng.toggleChinesePunctFromMenu();
    eng.toggleTraditionalFromMenu();
    ZG_CHECK(latestSb.asciiMode == false && latestSb.chinesePunct == true &&
             latestSb.traditional == false && latestSb.fullShape == false);
    sendEnd(eng, 12, sAfter);
    eng.setStatusBarCallbacks({}, {});
  }

  // 10. Custom ascii_mode_shortcut (Shift_L / Ctrl / Ctrl+Space / none)
  {
    const uint64_t s = sendHello(eng, 13);

    // (a) Shift_L: left Shift tap toggles; right Shift tap does not
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "ascii_mode_shortcut=Shift_L\n"));
    eng.onIdleTick();
    auto lTap = sendKey(eng, 13, s, 0, VK_LSHIFT, kModShiftTap);
    ZG_CHECK(lTap.eaten == 1 && lTap.asciiMode == 1);
    auto rTap = sendKey(eng, 13, s, 0, VK_RSHIFT, kModShiftTap);
    ZG_CHECK(rTap.eaten == 0 && rTap.asciiMode == 1);
    auto lTapBack = sendKey(eng, 13, s, 0, VK_LSHIFT, kModShiftTap);
    ZG_CHECK(lTapBack.eaten == 1 && lTapBack.asciiMode == 0);

    // (b) Ctrl: Ctrl tap toggles; Shift tap does not
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "ascii_mode_shortcut=Ctrl\n"));
    eng.onIdleTick();
    auto shTap = sendKey(eng, 13, s, 0, VK_LSHIFT, kModShiftTap);
    ZG_CHECK(shTap.eaten == 0 && shTap.asciiMode == 0);
    auto ctrlTap = sendKey(eng, 13, s, 0, VK_LCONTROL, kModCtrlTap);
    ZG_CHECK(ctrlTap.eaten == 1 && ctrlTap.asciiMode == 1);
    auto ctrlRawDown = sendKey(eng, 13, s, 0, VK_RCONTROL, kModCtrl);
    ZG_CHECK(ctrlRawDown.eaten == 0);
    auto ctrlRawUp = sendKey(eng, 13, s, 0, VK_RCONTROL, kModKeyUp);
    ZG_CHECK(ctrlRawUp.eaten == 1 && ctrlRawUp.asciiMode == 0);

    // (c) Ctrl+Space combo: combo toggles; Shift tap does not
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "ascii_mode_shortcut=Ctrl+Space\n"));
    eng.onIdleTick();
    auto shIgnored = sendKey(eng, 13, s, 0, 0, kModShiftTap);
    ZG_CHECK(shIgnored.eaten == 0 && shIgnored.asciiMode == 0);
    auto csOn = sendKey(eng, 13, s, ' ', VK_SPACE, kModCtrl);
    ZG_CHECK(csOn.eaten == 1 && csOn.asciiMode == 1);
    auto csOff = sendKey(eng, 13, s, ' ', VK_SPACE, kModCtrl);
    ZG_CHECK(csOff.eaten == 1 && csOff.asciiMode == 0);

    // (d) none: neither Shift tap nor Ctrl tap toggles
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "ascii_mode_shortcut=none\n"));
    eng.onIdleTick();
    auto noneShift = sendKey(eng, 13, s, 0, 0, kModShiftTap);
    ZG_CHECK(noneShift.eaten == 0 && noneShift.asciiMode == 0);
    auto noneCtrl = sendKey(eng, 13, s, 0, 0, kModCtrlTap);
    ZG_CHECK(noneCtrl.eaten == 0 && noneCtrl.asciiMode == 0);

    // (e) full_shape_shortcut=Shift+Space & custom delete_candidate_shortcut=Ctrl+Alt+D
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "full_shape=false\n"
                         "full_shape_shortcut=Shift+Space\n"
                         "delete_candidate_shortcut=Ctrl+Alt+D\n"));
    eng.onIdleTick();
    auto fsToggleOn = sendKey(eng, 13, s, ' ', VK_SPACE, kModShift);
    ZG_CHECK(fsToggleOn.eaten == 1);
    auto fsDigit = sendKey(eng, 13, s, '1', '1');
    ZG_CHECK(fsDigit.eaten == 1 && fsDigit.commitTextUTF8 == "\xEF\xBC\x91");
    auto fsToggleOff = sendKey(eng, 13, s, ' ', VK_SPACE, kModShift);
    ZG_CHECK(fsToggleOff.eaten == 1);
    for (char c : std::string("nihao")) sendKey(eng, 13, s, c, c);
    ZG_CHECK(popup->visible && !popup->lastState.candidates.empty());
    const std::string delTopBefore = popup->lastState.candidates.front().text;
    auto customDel = sendKey(eng, 13, s, 'D', 'D', kModCtrl | kModAlt);
    ZG_CHECK(customDel.eaten == 1 && popup->visible && !popup->lastState.candidates.empty());
    ZG_CHECK(popup->lastState.candidates.front().text != delTopBefore);
    sendKey(eng, 13, s, 0, VK_ESCAPE);

    // Restore default Shift
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "ascii_mode_shortcut=Shift\n"
                         "delete_candidate_shortcut=Ctrl+Delete\n"
                         "full_shape_shortcut=none\n"));
    eng.onIdleTick();
    sendEnd(eng, 13, s);
  }

  // 11. Arrow-key candidate selection (Horizontal Left/Right, Vertical Up/Down, cross-page, Space/Punct commit, Ctrl+Delete, paging priority)
  {
    const uint64_t s = sendHello(eng, 14);

    // (a) Horizontal mode: Right/Left moves highlightedIndex across page boundary; Up/Down swallowed; Space commits highlighted
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "skin_orientation=horizontal\n"
                         "page_size=3\n"
                         "page_prev_shortcuts=Minus\n"
                         "page_next_shortcuts=Equal\n"
                         "delete_candidate_shortcut=Ctrl+Delete\n"));
    eng.onIdleTick();
    // Idle arrows pass through
    auto idleLeft = sendKey(eng, 14, s, 0, VK_LEFT);
    ZG_CHECK(idleLeft.eaten == 0);
    for (char c : std::string("ni")) sendKey(eng, 14, s, c, c);
    ZG_CHECK(popup->visible && popup->lastState.candidates.size() == 3);
    ZG_CHECK(popup->lastState.page == 0 && popup->lastState.highlightedIndex == 0);

    // Up/Down swallowed in horizontal mode without moving highlight
    auto hUp = sendKey(eng, 14, s, 0, VK_UP);
    ZG_CHECK(hUp.eaten == 1 && popup->lastState.highlightedIndex == 0);
    auto hDown = sendKey(eng, 14, s, 0, VK_DOWN);
    ZG_CHECK(hDown.eaten == 1 && popup->lastState.highlightedIndex == 0);

    // Move right 3 times: 0->1->2->(page 1, idx 0)
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_RIGHT).eaten == 1);
    ZG_CHECK(popup->lastState.page == 0 && popup->lastState.highlightedIndex == 1);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_RIGHT).eaten == 1);
    ZG_CHECK(popup->lastState.page == 0 && popup->lastState.highlightedIndex == 2);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_RIGHT).eaten == 1);
    ZG_CHECK(popup->lastState.page == 1 && popup->lastState.highlightedIndex == 0);
    const std::string page1First = popup->lastState.candidates[0].text;

    // Move left back to page 0 last item, then right back to page 1 item 0 and Space commits it
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_LEFT).eaten == 1);
    ZG_CHECK(popup->lastState.page == 0 && popup->lastState.highlightedIndex == 2);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_RIGHT).eaten == 1);
    ZG_CHECK(popup->lastState.page == 1 && popup->lastState.highlightedIndex == 0);
    auto spaceCommit = sendKey(eng, 14, s, ' ', VK_SPACE);
    ZG_CHECK(spaceCommit.eaten == 1 && spaceCommit.commitTextUTF8 == page1First);

    // Punctuation commits highlighted candidate + punctuation
    for (char c : std::string("ni")) sendKey(eng, 14, s, c, c);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_RIGHT).eaten == 1);
    ZG_CHECK(popup->lastState.highlightedIndex == 1);
    const std::string secondCand = popup->lastState.candidates[1].text;
    auto punctCommit = sendKey(eng, 14, s, ',', VK_OEM_COMMA);
    ZG_CHECK(punctCommit.eaten == 1 &&
             punctCommit.commitTextUTF8 == secondCand + "\xEF\xBC\x8C");

    // Ctrl+Delete deletes highlighted multi-char candidate (2+ Hanzi word)
    for (char c : std::string("shijie")) sendKey(eng, 14, s, c, c);
    ZG_CHECK(popup->visible && popup->lastState.candidates.size() >= 2);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_RIGHT).eaten == 1);
    ZG_CHECK(popup->lastState.highlightedIndex == 1);
    const std::string secondWord = popup->lastState.candidates[1].text;
    auto delSecond = sendKey(eng, 14, s, 0, VK_DELETE, kModCtrl);
    ZG_CHECK(delSecond.eaten == 1 && popup->visible && popup->lastState.candidates.size() >= 2);
    ZG_CHECK(popup->lastState.candidates[1].text != secondWord);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_ESCAPE).eaten == 1);

    // (b) Vertical mode: Down/Up moves highlightedIndex; Left/Right swallowed
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "skin_orientation=vertical\n"
                         "page_size=3\n"
                         "page_prev_shortcuts=Minus\n"
                         "page_next_shortcuts=Equal\n"));
    eng.onIdleTick();
    for (char c : std::string("nihao")) sendKey(eng, 14, s, c, c);
    ZG_CHECK(popup->visible && popup->lastState.highlightedIndex == 0);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_LEFT).eaten == 1 && popup->lastState.highlightedIndex == 0);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_RIGHT).eaten == 1 && popup->lastState.highlightedIndex == 0);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_DOWN).eaten == 1 && popup->lastState.highlightedIndex == 1);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_UP).eaten == 1 && popup->lastState.highlightedIndex == 0);
    sendKey(eng, 14, s, 0, VK_ESCAPE);

    // (c) Configured paging shortcuts (Up/Down) take priority over vertical candidate movement
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "skin_orientation=vertical\n"
                         "page_size=3\n"
                         "page_prev_shortcuts=Up\n"
                         "page_next_shortcuts=Down\n"));
    eng.onIdleTick();
    for (char c : std::string("nihao")) sendKey(eng, 14, s, c, c);
    ZG_CHECK(popup->visible && popup->lastState.page == 0);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_DOWN).eaten == 1);
    ZG_CHECK(popup->lastState.page == 1 && popup->lastState.highlightedIndex == 0);
    ZG_CHECK(sendKey(eng, 14, s, 0, VK_UP).eaten == 1);
    ZG_CHECK(popup->lastState.page == 0 && popup->lastState.highlightedIndex == 0);
    sendKey(eng, 14, s, 0, VK_ESCAPE);

    // Restore defaults cleanly
    ZG_CHECK(zg::writeFile(zg::settingsFilePath(),
                         "schema=zheguang_pinyin\n"
                         "skin_orientation=horizontal\n"
                         "page_size=9\n"
                         "page_prev_shortcuts=Minus\n"
                         "page_next_shortcuts=Equal\n"
                         "ascii_mode_shortcut=Shift\n"
                         "delete_candidate_shortcut=Ctrl+Delete\n"
                         "full_shape_shortcut=none\n"));
    eng.onIdleTick();
    sendEnd(eng, 14, s);
  }

  eng.shutdown();
  std::printf("test_server_session: all assertions passed\n");
  return 0;
}

int main() {
  try {
    return runTests();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "test_server_session exception: %s\n", e.what());
    return 1;
  }
}
