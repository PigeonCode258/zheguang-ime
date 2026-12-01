// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

#include "server_engine.h"

#include "win32_compat.h"
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <set>
#include <system_error>

#include "core/auto_sync.h"
#include "core/correction.h"
#include "core/english_learned.h"
#include "core/fuzzy.h"
#include "core/grammar_model.h"
#include "core/han_variant.h"
#include "core/mixed.h"
#include "core/paths.h"
#include "core/pipeline.h"
#include "core/punctuation.h"
#include "core/shortcut.h"
#include "core/syllable.h"
#include "core/text.h"
#include "core/user_words.h"
#include "engine/rime_engine.h"
#include "skin_settings.h"

namespace zg::server {
namespace {

constexpr int64_t kDeployIdleMs = 700;
constexpr int64_t kStatsFlushIdleMs = 1000;
constexpr int64_t kKeySettingsPollMs = 500;
constexpr int64_t kTableCheckIntervalMs = 2000;
constexpr int kGrammarTrimEveryCommits = 12;
constexpr int kGrammarSoftCapMb = 64;
constexpr int64_t kGrammarIdleTrimMs = 15000;
constexpr size_t kProbeCacheMaxEntries = 256;
constexpr uint32_t kSymBackSpace = 0xFF08u;
constexpr uint32_t kSymReturn = 0xFF0Du;

bool isHanWord(const std::string& word) {
  return !word.empty() &&
         zg::hanCount(word) == static_cast<int>(zg::utf8Length(word));
}

std::string pinyinOfComment(const std::string& comment) {
  if (comment.empty() || comment.rfind("纠:", 0) == 0) {
    return {};
  }
  std::string result;
  bool pendingSpace = false;
  for (unsigned char byte : comment) {
    char ch = static_cast<char>(byte);
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
    if (ch >= 'a' && ch <= 'z') {
      if (pendingSpace && !result.empty()) {
        result.push_back(' ');
      }
      pendingSpace = false;
      result.push_back(ch);
    } else if (ch == ' ' || ch == '\t' || ch == '\'') {
      pendingSpace = true;
    } else {
      return {};
    }
  }
  return result;
}

void appendPicked(SessionState& s, const std::string& word, const std::string& pinyin) {
  if (!isHanWord(word) || pinyin.empty()) {
    return;
  }
  s.pickedText += word;
  if (!s.pickedPinyin.empty()) {
    s.pickedPinyin.push_back(' ');
  }
  s.pickedPinyin += pinyin;
}

void clearPicked(SessionState& s) {
  s.pickedText.clear();
  s.pickedPinyin.clear();
}

std::string tailLiteralsOf(const std::string& input,
                           const std::vector<zg::Literal>& literals,
                           bool* splitWord) {
  *splitWord = false;
  if (literals.empty()) {
    return {};
  }
  const int totalKeys = zg::keyCount(input);
  for (const auto& lit : literals) {
    if (lit.keys < totalKeys) {
      *splitWord = true;
      return {};
    }
  }
  return zg::literalsText(literals);
}

bool isModifierVk(uint16_t vk) {
  switch (vk) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
    case VK_CAPITAL:
    case VK_NUMLOCK:
    case VK_SCROLL:
      return true;
    default:
      return false;
  }
}

bool isDeletableWord(const std::string& simplified) {
  return zg::utf8Length(simplified) >= 2 && zg::hanCount(simplified) > 0;
}

struct CandidateDeleteKind {
  bool actionable = false;
  bool isUserWord = false;
  bool isEnglishLearned = false;
  bool blockable = false;
  std::string target;
};

CandidateDeleteKind classifyCandidateForDelete(const std::string& word) {
  CandidateDeleteKind kind;
  if (word.empty()) {
    return kind;
  }
  kind.target = zg::HanVariant::instance().toSimplified(word);
  kind.isUserWord =
      zg::UserWords::instance().contains(kind.target) ||
      (kind.target != word && zg::UserWords::instance().contains(word));
  kind.isEnglishLearned = zg::EnglishLearned::instance().contains(word);
  kind.blockable = isDeletableWord(kind.target);
  kind.actionable = kind.isUserWord || kind.isEnglishLearned || kind.blockable;
  return kind;
}

std::string joinBlockedWordsCsv(const std::vector<std::string>& words) {
  std::string out;
  for (size_t i = 0; i < words.size(); ++i) {
    if (i > 0) out.push_back(',');
    out += words[i];
  }
  return out;
}

std::string injectedText(int64_t rimeSession, const std::string& word,
                         const std::vector<zg::Literal>& literals) {
  std::string text;
  const zg::RimeSnapshot snapshot = zg::RimeEngine::instance().snapshot(rimeSession, 0);
  for (const std::string& ch : zg::utf8Split(snapshot.preedit)) {
    if (zg::isHan(zg::utf8Codepoint(ch))) {
      text += ch;
    }
  }
  return text + word + zg::literalsText(literals);
}

int32_t utf16UnitsAfterCodepoints(const std::string& utf8, size_t codepointCursor) {
  const auto cps = zg::utf8Split(utf8);
  int32_t units = 0;
  for (size_t i = codepointCursor; i < cps.size(); ++i) {
    const uint32_t cp = zg::utf8Codepoint(cps[i]);
    units += (cp > 0xFFFFu) ? 2 : 1;
  }
  return units;
}

bool snapshotHasHan(const std::string& preedit) {
  for (const std::string& ch : zg::utf8Split(preedit)) {
    if (zg::isHan(zg::utf8Codepoint(ch))) {
      return true;
    }
  }
  return false;
}

bool fileWriteTime64(const std::filesystem::path& path, uint64_t& outWriteTime) {
#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
    return false;
  }
  if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
    return false;
  }
  outWriteTime = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
                 static_cast<uint64_t>(data.ftLastWriteTime.dwLowDateTime);
  return true;
#else
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) {
    return false;
  }
#ifdef __APPLE__
  outWriteTime = static_cast<uint64_t>(st.st_mtimespec.tv_sec) * 1000000000ULL +
                 static_cast<uint64_t>(st.st_mtimespec.tv_nsec);
#else
  outWriteTime = static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
                 static_cast<uint64_t>(st.st_mtim.tv_nsec);
#endif
  return true;
#endif
}

bool needsStartupDeploy(const std::string& sharedDir,
                        const std::string& userDir,
                        const std::string& targetSchema) {
  const std::filesystem::path uRoot = zg::utf8Path(userDir);
  const std::filesystem::path sRoot = zg::utf8Path(sharedDir);
  const std::filesystem::path buildDir = uRoot / "build";

  const std::string schema = targetSchema.empty() ? std::string("zheguang_pinyin") : targetSchema;
  const std::filesystem::path requiredBuildFiles[] = {
      buildDir / "default.yaml",
      buildDir / "zheguang_pinyin_26.table.bin",
      buildDir / zg::utf8Path(schema + ".prism.bin"),
      buildDir / zg::utf8Path(schema + ".schema.yaml"),
  };
  uint64_t oldestBuild = ~0ull;
  for (const auto& p : requiredBuildFiles) {
    uint64_t t = 0;
    if (!fileWriteTime64(p, t)) {
      return true;
    }
    if (t < oldestBuild) {
      oldestBuild = t;
    }
  }

  uint64_t deployRefTime = oldestBuild;
  uint64_t stampTime = 0;
  if (fileWriteTime64(buildDir / ".zg_deploy_stamp", stampTime)) {
    deployRefTime = stampTime;
  }

  static const char* const kSharedInputs[] = {
      "default.yaml",
      "default.custom.yaml",
      "essay.txt",
      "zh-moqi.gram",
      "zheguang_pinyin_26.dict.yaml",
      "zheguang_pinyin.schema.yaml",
      "zheguang_flypy.schema.yaml",
      "zheguang_ziranma.schema.yaml",
      "zheguang_microsoft.schema.yaml",
  };
  for (const char* name : kSharedInputs) {
    uint64_t t = 0;
    if (fileWriteTime64(sRoot / name, t) && t > deployRefTime) {
      return true;
    }
  }

  static const char* const kUserInputs[] = {
      "default.custom.yaml",
      "custom_phrase.txt",
      "zheguang_synced.txt",
      "quick_phrase.txt",
      "mixed_en.txt",
      "mixed_pinyin.txt",
      "mixed_flypy.txt",
      "mixed_ziranma.txt",
      "mixed_microsoft.txt",
      "zheguang_pinyin.custom.yaml",
      "zheguang_flypy.custom.yaml",
      "zheguang_ziranma.custom.yaml",
      "zheguang_microsoft.custom.yaml",
  };
  for (const char* name : kUserInputs) {
    uint64_t t = 0;
    if (fileWriteTime64(uRoot / name, t) && t > deployRefTime) {
      return true;
    }
  }
  return false;
}

}  // namespace

ServerEngine::ServerEngine()
    : popup_(std::make_unique<NullPopupPresenter>()),
      syncBridge_(std::make_unique<NullSyncBridge>()) {}

ServerEngine::~ServerEngine() { shutdown(); }

void ServerEngine::setPopupPresenter(std::unique_ptr<IPopupPresenter> presenter) {
  popup_ = presenter ? std::move(presenter) : std::make_unique<NullPopupPresenter>();
  popup_->setExternalFrameReadyCallback(
      [this](uint64_t sessionId) { notifyClientPopupFrame(sessionId); });
}

void ServerEngine::setClientNotifyCallback(
    std::function<void(uint64_t sessionId, uint32_t kind, uint32_t param)> cb) {
  clientNotifyCb_ = std::move(cb);
}

void ServerEngine::onConfigFileChanged() {
  maybeReloadSettings(/*forceContentCheck=*/true);
}

void ServerEngine::notifyClient(const SessionState& s, uint32_t kind, uint32_t param) {
#ifdef _WIN32
  if (s.clientNotifyHwnd != 0 && s.clientNotifyMsg != 0) {
    HWND target = reinterpret_cast<HWND>(static_cast<uintptr_t>(s.clientNotifyHwnd));
    if (IsWindow(target)) {
      PostMessageW(target, s.clientNotifyMsg, kind, param);
    }
  }
#endif
  if (clientNotifyCb_) {
    clientNotifyCb_(s.sessionId, kind, param);
  }
}

void ServerEngine::notifyClientPopupFrame(uint64_t sessionId) {
  SessionState* s = sessions_.find(sessionId);
  if (s == nullptr || !s->clientPopup) {
    return;
  }
  notifyClient(*s, zg::ipc::kNotifyPopupFrame, 0);
}

void ServerEngine::setSyncBridge(std::unique_ptr<ISyncBridge> syncBridge) {
  syncBridge_ = syncBridge ? std::move(syncBridge) : std::make_unique<NullSyncBridge>();
}

void ServerEngine::setStatusBarCallbacks(std::function<void(const TrayMenuState&)> onState,
                                         std::function<void()> onSkin) {
  statusBarStateCb_ = std::move(onState);
  statusBarSkinCb_ = std::move(onSkin);
  if (statusBarStateCb_) {
    statusBarStateCb_(trayMenuStateThreadSafe());
  }
}

void ServerEngine::setTrayVisibilityCallback(std::function<void(bool)> onTrayVisible) {
  trayVisibilityCb_ = std::move(onTrayVisible);
}

void ServerEngine::saveSkinKeysFromUi(
    const std::vector<std::pair<std::string, std::string>>& updates) {
  if (updates.empty()) {
    return;
  }
  configWatcher_.saveKeysPreservingExtras(updates, settings_);
  bool statusBarPosOnly = true;
  for (const auto& [k, _] : updates) {
    if (k != "skin_statusbar_x" && k != "skin_statusbar_y") {
      statusBarPosOnly = false;
      break;
    }
  }
  if (!statusBarPosOnly) {
    onSkinSettingChange();
  }
}

int64_t ServerEngine::steadyNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void ServerEngine::updateDoublePinyinFlag() {
  doublePinyinSchema_ = (settings_.schema == "zheguang_flypy" ||
                         settings_.schema == "zheguang_ziranma" ||
                         settings_.schema == "zheguang_microsoft");
}

zg::SchemaPatchResult ServerEngine::applySchemaPatchesOnDisk() const {
  const std::string uDir = zg::userDir();
  const std::set<std::string> effectiveIds =
      settings_.fuzzyEnabled ? zg::normalizeFuzzyIds(settings_.fuzzyRules)
                             : std::set<std::string>{};
  const auto activeGrammar = zg::resolveActiveGrammarPatch(settings_, uDir);
  zg::RimeEngine::instance().setExternalGrammarActive(activeGrammar.has_value());
  return zg::writeSchemaPatches(zg::sharedDir(), uDir, effectiveIds, activeGrammar,
                                settings_.contextReorder);
}

bool ServerEngine::initialize(bool deferStartupWork) {
  if (initialized_) {
    return true;
  }
  if (!zg::ensureDir(zg::userDir()) || !zg::ensureDir(zg::configDir()) ||
      !zg::ensureDir(zg::typingStatsDir())) {
    return false;
  }
  configWatcher_.loadInitial(settings_);
  traditionalAtomic_.store(settings_.traditional, std::memory_order_relaxed);
  updateDoublePinyinFlag();
  publishTrayMenuState();

  const zg::SchemaPatchResult patchRes = applySchemaPatchesOnDisk();

  const std::string dDir = zg::dataDir();
  const std::string sDir = zg::sharedDir();
  const std::string uDir = zg::userDir();
  const std::string targetSchema = settings_.schema;
  const bool targetTrad = settings_.traditional;
  const bool targetEmoji = settings_.emoji;
  const bool startupNeedsDeploy =
      patchRes.anyDeleted || patchRes.anyChanged ||
      needsStartupDeploy(sDir, uDir, targetSchema);

  if (deferStartupWork) {
    lastTablesMs_ = zg::newestChangeMs(zg::rimeTablePaths());
    lastActivityMs_ = 0;
    initialized_ = true;
    deployRunning_.store(true);
    deployThread_ = std::thread([this, dDir, sDir, uDir, targetSchema, targetTrad,
                                 targetEmoji, startupNeedsDeploy]() {
      std::thread pipelineThread([dDir, sDir, targetSchema]() {
        zg::preparePipeline(dDir, sDir);
        zg::UserWords::instance().prepareIndex(targetSchema);
      });

      auto& rime = zg::RimeEngine::instance();
      int64_t warmed = 0;
      if (rime.initialize(sDir, uDir)) {
        if (startupNeedsDeploy) {
          rime.deploy(true);
        }
        warmed = rime.createSession();
        if (warmed != 0) {
          const std::string cur = rime.currentSchema(warmed);
          if (cur != targetSchema) {
            if (!rime.selectSchema(warmed, targetSchema) && cur != "zheguang_pinyin") {
              rime.selectSchema(warmed, "zheguang_pinyin");
            }
          }
          rime.setOption(warmed, "ascii_mode", false);
          rime.setOption(warmed, "traditional", targetTrad);
          rime.setOption(warmed, "emoji", targetEmoji);
          warmRimeSession(warmed);
        }
      }
      pipelineThread.join();
      warmedProbeTrad_.store(targetTrad);
      const int64_t prev = warmedProbeSession_.exchange(warmed);
      if (prev != 0) {
        rime.destroySession(prev);
      }
      deployGeneration_.fetch_add(1);
      deployRunning_.store(false);
    });
    return true;
  }

  // Load pure C++ lookup tables (HanVariant, RareChars, SymbolNames, WordSet, CodeWeights,
  // UserWords + current-schema index) in parallel with librime initialization & session warmup.
  std::thread pipelineThread([dDir, sDir, targetSchema]() {
    zg::preparePipeline(dDir, sDir);
    zg::UserWords::instance().prepareIndex(targetSchema);
  });

  auto& rime = zg::RimeEngine::instance();
  if (!rime.initialize(sDir, uDir)) {
    pipelineThread.join();
    return false;
  }
  if (startupNeedsDeploy) {
    // 随包词库/方案升级或补丁变动时走 fullCheck=true，确保 build/ 下的 schema 与 table.bin 完整重建
    rime.deploy(true);
  }
  probeDeployGen_ = deployGeneration_.load();
  ensureProbeSession(settings_.traditional);
  // Warm up librime's first-query hot path (table/prism/octagram/opencc page-in)
  // before accepting IPC so the user's very first keypress is instantaneous.
  warmRimeSession(probeSession_);
  pipelineThread.join();

  lastTablesMs_ = zg::newestChangeMs(zg::rimeTablePaths());
  lastActivityMs_ = 0;
  initialized_ = true;
  return true;
}

void ServerEngine::shutdown() {
  joinDeployThread();
  const int64_t strayWarmed = warmedProbeSession_.exchange(0);
  if (strayWarmed != 0) {
    zg::RimeEngine::instance().destroySession(strayWarmed);
  }
  if (initialized_) {
    sessions_.forEach([this](SessionState& s) {
      if (s.rimeSession != 0) {
        zg::RimeEngine::instance().destroySession(s.rimeSession);
        s.rimeSession = 0;
      }
    });
    destroyProbeSession();
    flushStats();
    popup_->hide();
    syncBridge_->onShutdown();
    initialized_ = false;
  }
}

void ServerEngine::maybeReloadSettings(bool forceContentCheck) {
  lastSettingsPollMs_ = zg::monotonicMs();
  const std::string prevConfiguredDevice = settings_.deviceName;
  const ConfigDiff diff = configWatcher_.reloadIfChanged(settings_, forceContentCheck);
  if (!diff.changed) {
    return;
  }
  if (prevConfiguredDevice != settings_.deviceName) {
    zg::Settings prevSnap = settings_;
    prevSnap.deviceName = prevConfiguredDevice;
    const std::string prevDevice = zg::effectiveDeviceName(prevSnap);
    const std::string nextDevice = zg::effectiveDeviceName(settings_);
    if (prevDevice != nextDevice) {
      const zg::TypingStatsRepository repo(zg::typingStatsDir());
      repo.renameDevice(prevDevice, nextDevice, zg::persistentDeviceId());
    }
  }
  updateDoublePinyinFlag();

  if (diff.fuzzyChanged || diff.grammarChanged || diff.contextReorderChanged) {
    const zg::SchemaPatchResult patchRes = applySchemaPatchesOnDisk();
    const bool fullCheck =
        patchRes.anyDeleted || patchRes.anyChanged || diff.grammarChanged;
    const bool resetRuntime = diff.grammarChanged;
    if (resetRuntime) {
      commitsSinceGrammarTrim_ = 0;
      idleGrammarTrimmed_ = false;
    }
    const bool alreadyIdle =
        !composingAnywhere() &&
        (resetRuntime || lastActivityMs_ == 0 ||
         (zg::monotonicMs() - lastActivityMs_ >= kDeployIdleMs));
    if (alreadyIdle && !deployRunning_.load()) {
      deployWanted_ = false;
      deployFullCheck_ = false;
      deployResetRuntime_ = false;
      launchBackgroundDeploy(fullCheck, resetRuntime);
    } else {
      requestDeploy(fullCheck, resetRuntime);
    }
  }
  if (diff.schemaChanged) {
    ++configGeneration_;
    destroyProbeSession();
    if (!deployRunning_.load()) {
      adoptWarmedProbeSession();
      ensureProbeSession(settings_.traditional);
      warmRimeSession(probeSession_);
      zg::UserWords::instance().prepareIndex(settings_.schema);
    }
    sessions_.forEach([this](SessionState& s) {
      if (s.rimeSession != 0 &&
          zg::RimeEngine::instance().input(s.rimeSession).empty() &&
          s.literals.empty()) {
        applySchema(s, /*resetAscii=*/false);
        s.page = 0;
        s.highlighted = 0;
      }
    });
  }
  if (diff.correctionChanged) {
    ++configGeneration_;
    probeCache_.clear();
    sessions_.forEach([this](SessionState& s) {
      if (s.rimeSession != 0 &&
          zg::RimeEngine::instance().input(s.rimeSession).empty() &&
          s.literals.empty()) {
        zg::RimeEngine::instance().applyCorrectionProperties(
            s.rimeSession, settings_, doublePinyinSchema_);
        s.appliedConfigGen = configGeneration_;
      }
    });
  }
  if (diff.traditionalChanged) {
    traditionalAtomic_.store(settings_.traditional, std::memory_order_relaxed);
    ++configGeneration_;
    syncProbeSession(settings_.traditional);
    sessions_.forEach([this](SessionState& s) {
      if (s.rimeSession != 0 &&
          zg::RimeEngine::instance().input(s.rimeSession).empty() &&
          s.literals.empty()) {
        zg::RimeEngine::instance().setOption(s.rimeSession, "traditional",
                                             settings_.traditional);
        s.savedTraditional = settings_.traditional;
        s.appliedConfigGen = configGeneration_;
      } else if (s.rimeSession == 0 && s.literals.empty()) {
        s.savedTraditional = settings_.traditional;
        s.appliedConfigGen = configGeneration_;
      }
    });
  }
  if (diff.emojiChanged) {
    ++configGeneration_;
    probeCache_.clear();
    if (probeSession_ != 0) {
      zg::RimeEngine::instance().setOption(probeSession_, "emoji", settings_.emoji);
    }
    sessions_.forEach([this](SessionState& s) {
      if (s.rimeSession != 0 &&
          zg::RimeEngine::instance().input(s.rimeSession).empty() &&
          s.literals.empty()) {
        zg::RimeEngine::instance().setOption(s.rimeSession, "emoji", settings_.emoji);
        s.appliedConfigGen = configGeneration_;
      }
    });
  }
  if (diff.fullShapeChanged) {
    ++configGeneration_;
    sessions_.forEach([this](SessionState& s) {
      if (s.rimeSession != 0 &&
          zg::RimeEngine::instance().input(s.rimeSession).empty() &&
          s.literals.empty()) {
        zg::RimeEngine::instance().setOption(s.rimeSession, "full_shape", settings_.fullShape);
        s.appliedConfigGen = configGeneration_;
      }
    });
  }
  if (diff.embedPreeditChanged) {
    if (SessionState* active = sessions_.find(activeSessionId_)) {
      if (active->focused && hasPopupContent(*active)) {
        bool showPopup = false;
        std::string preedit;
        updateSessionAndPopup(*active, showPopup, preedit, /*reuseAssembled=*/true);
      }
    }
  }
  if (diff.skinChanged) {
    popup_->onSkinSettingsChanged();
    if (statusBarSkinCb_) {
      statusBarSkinCb_();
    }
  }
  if (diff.trayIconChanged && trayVisibilityCb_) {
    trayVisibilityCb_(configWatcher_.showTrayIcon());
  }
  publishTrayMenuState();
}

void ServerEngine::applySchema(SessionState& s, bool resetAscii) {
  auto& rime = zg::RimeEngine::instance();
  if (s.rimeSession == 0) {
    return;
  }
  const bool targetAscii = resetAscii ? false : s.savedAsciiMode;
  const bool targetTrad = s.savedTraditional;
  const std::string currentSchema = rime.currentSchema(s.rimeSession);
  if (currentSchema != settings_.schema) {
    if (!rime.selectSchema(s.rimeSession, settings_.schema) &&
        currentSchema != "zheguang_pinyin") {
      rime.selectSchema(s.rimeSession, "zheguang_pinyin");
    }
  }
  rime.setOption(s.rimeSession, "ascii_mode", targetAscii);
  rime.setOption(s.rimeSession, "traditional", targetTrad);
  rime.setOption(s.rimeSession, "emoji", settings_.emoji);
  rime.setOption(s.rimeSession, "full_shape", settings_.fullShape);
  rime.applyCorrectionProperties(s.rimeSession, settings_, doublePinyinSchema_);
  s.savedAsciiMode = targetAscii;
  s.savedTraditional = targetTrad;
  s.literals.clear();
  s.assembled.clear();
  s.fetchLimit = 0;
  s.spelledInput.clear();
  clearPicked(s);
  s.appliedSchema = settings_.schema;
  s.appliedConfigGen = configGeneration_;
  s.appliedDeployGen = deployGeneration_.load();
}

bool ServerEngine::ensureClientSession(SessionState& s) {
  if (s.rimeSession != 0) {
    return true;
  }
  joinDeployThread();
  adoptWarmedProbeSession();
  s.rimeSession = zg::RimeEngine::instance().createSession();
  if (s.rimeSession == 0) {
    return false;
  }
  applySchema(s, /*resetAscii=*/false);
  return true;
}

void ServerEngine::destroyClientSessionsForDeploy() {
  auto& rime = zg::RimeEngine::instance();
  sessions_.forEach([&](SessionState& s) {
    if (s.rimeSession != 0) {
      s.savedAsciiMode = rime.getOption(s.rimeSession, "ascii_mode");
      s.savedTraditional = rime.getOption(s.rimeSession, "traditional");
      if (!rime.input(s.rimeSession).empty() || !s.literals.empty()) {
        clearCompositionState(s);
      }
      rime.destroySession(s.rimeSession);
      s.rimeSession = 0;
    }
  });
}

void ServerEngine::ensureProbeSession(bool traditional) {
  if (probeSession_ != 0) {
    syncProbeSession(traditional);
    return;
  }
  auto& rime = zg::RimeEngine::instance();
  probeSession_ = rime.createSession();
  if (probeSession_ != 0) {
    const std::string currentSchema = rime.currentSchema(probeSession_);
    if (currentSchema != settings_.schema) {
      if (!rime.selectSchema(probeSession_, settings_.schema) &&
          currentSchema != "zheguang_pinyin") {
        rime.selectSchema(probeSession_, "zheguang_pinyin");
      }
    }
    rime.setOption(probeSession_, "ascii_mode", false);
    rime.setOption(probeSession_, "traditional", traditional);
    rime.setOption(probeSession_, "emoji", settings_.emoji);
    rime.applyCorrectionProperties(probeSession_, settings_, doublePinyinSchema_,
                                 /*probe=*/true);
    probeTraditional_ = traditional;
  }
}

void ServerEngine::syncProbeSession(bool traditional) {
  if (probeSession_ != 0 && probeTraditional_ != traditional) {
    zg::RimeEngine::instance().setOption(probeSession_, "traditional", traditional);
    probeTraditional_ = traditional;
    probeCache_.clear();
  }
}

void ServerEngine::destroyProbeSession() {
  if (probeSession_ != 0) {
    zg::RimeEngine::instance().destroySession(probeSession_);
    probeSession_ = 0;
  }
  probeCache_.clear();
}

zg::Candidates ServerEngine::probeCandidates(const std::string& code, bool traditional) {
  const uint64_t gen = deployGeneration_.load();
  if (probeDeployGen_ != gen) {
    destroyProbeSession();
    probeDeployGen_ = gen;
  }
  ensureProbeSession(traditional);
  if (const auto it = probeCache_.find(code); it != probeCache_.end()) {
    return it->second;
  }
  auto& rime = zg::RimeEngine::instance();
  zg::Candidates result;
  if (probeSession_ != 0) {
    rime.clearComposition(probeSession_);
    for (char ch : code) {
      rime.processKey(probeSession_, static_cast<unsigned char>(ch), 0);
    }
    const auto snapshot = rime.snapshot(probeSession_, 12);
    result.reserve(snapshot.candidates.size());
    for (const auto& item : snapshot.candidates) {
      zg::Candidate candidate;
      candidate.text = item.text;
      candidate.comment = item.comment;
      candidate.index = -1;
      result.push_back(std::move(candidate));
    }
    rime.clearComposition(probeSession_);
  }
  if (probeCache_.size() >= kProbeCacheMaxEntries) {
    probeCache_.clear();
  }
  probeCache_.emplace(code, result);
  return result;
}

bool ServerEngine::readsAsPinyin(const std::string& input) const {
  if (doublePinyinSchema_) {
    return zg::readsDoublePinyin(input, settings_.schema);
  }
  return zg::strictPinyinSplits(zg::asciiLetters(input));
}

zg::AssembleOptions ServerEngine::assembleOptions(const std::string& input) const {
  zg::AssembleOptions options;
  options.doublePinyin = doublePinyinSchema_;
  options.correction = settings_.correction;
  options.neighbor = settings_.neighbor;
  options.transposition = settings_.transposition;
  options.extra = settings_.extra;
  options.omission = settings_.omission;
  options.correctionStrength = settings_.correctionStrength;
  options.rareChars = settings_.rareChars;
  options.mixed = settings_.mixedInput;
  options.mixedPinyinValid = readsAsPinyin(input);
  options.blocked.insert(settings_.blockedWords.begin(), settings_.blockedWords.end());
  return options;
}

bool ServerEngine::hasPopupContent(const SessionState& s) const {
  if (!s.englishWord.empty()) {
    return true;
  }
  if (s.rimeSession == 0) {
    return false;
  }
  const auto& rime = zg::RimeEngine::instance();
  if (!rime.input(s.rimeSession).empty()) {
    return true;
  }
  return !useInlinePreedit(s) && !s.literals.empty();
}

std::string ServerEngine::composingDisplay(const SessionState& s,
                                           const std::string& snapshotPreedit,
                                           const std::string& input,
                                           bool* selectedOut) const {
  if (input.empty()) {
    if (selectedOut != nullptr) {
      *selectedOut = false;
    }
    return zg::literalsText(s.literals);
  }
  const bool selected = snapshotHasHan(snapshotPreedit);
  if (selectedOut != nullptr) {
    *selectedOut = selected;
  }
  const bool latinPreedit =
      !selected && settings_.mixedInput && !readsAsPinyin(input) &&
      !s.assembled.empty() &&
      zg::isLatinText(s.assembled.front().text);
  const std::string formatted = zg::formatPreedit(
      snapshotPreedit, input, doublePinyinSchema_, latinPreedit);
  if (selected) {
    return formatted + zg::literalsText(s.literals);
  }
  return zg::insertLiterals(formatted, s.literals);
}

std::string ServerEngine::currentPreedit(const SessionState& s) const {
  if (!useInlinePreedit(s)) {
    return {};
  }
  if (!s.englishWord.empty()) {
    return s.englishWord;
  }
  if (s.rimeSession == 0) {
    return {};
  }
  auto& rime = zg::RimeEngine::instance();
  const std::string input = rime.input(s.rimeSession);
  if (input.empty()) {
    return s.literals.empty() ? std::string() : zg::literalsText(s.literals);
  }
  const auto snapshot = rime.snapshot(s.rimeSession, 0);
  return composingDisplay(s, snapshot.preedit, input);
}

bool ServerEngine::isVerticalCandidateList() const {
  const bool configuredVertical =
      normalizeSkinOrientation(settings_.extraValue("skin_orientation")) == "vertical";
  return popup_ ? popup_->effectiveVerticalLayout(configuredVertical) : configuredVertical;
}

void ServerEngine::updateSessionAndPopup(SessionState& s, bool& outShowPopup,
                                         std::string& outPreedit,
                                         bool reuseAssembled,
                                         bool expandLookahead) {
  auto& rime = zg::RimeEngine::instance();
  const std::string input = rime.input(s.rimeSession);
  const bool asciiMode = rime.getOption(s.rimeSession, "ascii_mode");
  const bool traditional = rime.getOption(s.rimeSession, "traditional");

  if (!s.englishWord.empty()) {
    const int pageSize = std::max(1, settings_.pageSize);
    if (!reuseAssembled || s.spelledInput != s.englishWord || s.assembled.empty()) {
      s.assembled = zg::englishWordCandidates(
          s.englishWord, std::max(settings_.candidateLimit, 40));
      s.spelledInput = s.englishWord;
    }
    const zg::CandidateCursor clamped = zg::clampCandidateCursor(
        {s.page, s.highlighted}, static_cast<int>(s.assembled.size()), pageSize);
    s.page = clamped.page;
    s.highlighted = clamped.highlighted;
    const bool inlineMode = useInlinePreedit(s);
    outPreedit = inlineMode ? s.englishWord : std::string();
    outShowPopup = true;
    if (!s.uiLess && s.focused) {
      PopupState ps;
      ps.visible = true;
      ps.externalPresent = s.clientPopup;
      ps.sessionId = s.sessionId;
      ps.caretRect = s.caretRect;
      ps.preedit = inlineMode ? std::string() : s.englishWord;
      ps.preeditCaretBytes = static_cast<uint32_t>(ps.preedit.size());
      ps.highlightedIndex = s.highlighted;
      ps.page = s.page;
      const int total = static_cast<int>(s.assembled.size());
      ps.totalPages = (total + pageSize - 1) / pageSize;
      ps.hasPrevPage = s.page > 0;
      ps.hasNextPage = (s.page + 1) * pageSize < total;
      ps.asciiMode = asciiMode;
      ps.traditional = traditional;
      ps.showPinyin = false;
      const int begin = s.page * pageSize;
      const int end = std::min(total, begin + pageSize);
      for (int i = begin; i < end; ++i) {
        PopupCandidateView pv;
        pv.text = s.assembled[static_cast<size_t>(i)].text;
        ps.candidates.push_back(std::move(pv));
      }
      popup_->update(ps);
    } else {
      popup_->hide();
    }
    return;
  }

  if (!input.empty()) {
    const int pageSize = std::max(1, settings_.pageSize);
    const int expected = zg::expectedSyllables(input, doublePinyinSchema_);
    const int candidateFloor = std::max(1, settings_.candidateLimit);
    const int baseLimit =
        (expected == 1) ? std::max(candidateFloor, 200) : candidateFloor;
    if (s.spelledInput != input || s.fetchLimit < baseLimit) {
      s.fetchLimit = baseLimit;
    }
    const int needed = (s.page + 2) * pageSize;
    zg::RimeSnapshot snapshot;

    // Fast path for cursor moves / page flips / focus restoration when assembled candidates
    // already cover the requested page + lookahead (avoids redundant Rime snapshot + probes).
    const bool canReuse = reuseAssembled && s.spelledInput == input &&
                          !s.assembled.empty() &&
                          (!expandLookahead || static_cast<int>(s.assembled.size()) >= needed);
    if (canReuse) {
      snapshot = rime.snapshot(s.rimeSession, 0);
    } else {
      size_t prevCount = 0;
      bool firstLoop = true;
      const std::set<std::string> fuzzyIds =
          settings_.fuzzyEnabled ? settings_.fuzzyRules : std::set<std::string>{};
      const std::string currentSchema = rime.currentSchema(s.rimeSession);
      zg::AssembleOptions options = assembleOptions(input);
      options.schema = currentSchema;
      options.fuzzyRules = fuzzyIds;
      options.demoted = s.demote.activeDemoted();
      bool demotedApplied = false;

      for (;;) {
        snapshot = rime.snapshot(s.rimeSession, s.fetchLimit);
        zg::Candidates raw;
        raw.reserve(snapshot.candidates.size());
        for (const auto& item : snapshot.candidates) {
          zg::Candidate candidate;
          candidate.text = item.text;
          candidate.comment = item.comment;
          candidate.index = item.index;
          raw.push_back(std::move(candidate));
        }
        const std::string activeCode = zg::appendedCode(snapshot.preedit, input);
        options.hasNativeCorrection = snapshot.hasNativeCorrection;
        options.uncommittedInput = activeCode;
        options.priorityWords =
            zg::UserWords::instance().priorityFor(activeCode, currentSchema, fuzzyIds);
        for (auto& pw : options.priorityWords) {
          pw = traditional ? zg::HanVariant::instance().toTraditional(pw)
                           : zg::HanVariant::instance().toSimplified(pw);
        }
        if (settings_.mixedInput) {
          options.learnedEnglish = zg::EnglishLearned::instance().candidates(
              zg::asciiLetters(activeCode));
        } else {
          options.learnedEnglish.clear();
        }
        demotedApplied = false;
        options.demotedApplied = &demotedApplied;
        zg::Candidates nextAssembled = zg::assemble(
            raw, input, options,
            [this, traditional](const std::string& code) {
              return probeCandidates(code, traditional);
            });
        const bool hitLimit = static_cast<int>(snapshot.candidates.size()) >= s.fetchLimit;
        const bool grew = firstLoop || nextAssembled.size() > prevCount;
        prevCount = nextAssembled.size();
        firstLoop = false;
        s.assembled = std::move(nextAssembled);
        if (!hitLimit || static_cast<int>(s.assembled.size()) >= needed) {
          break;
        }
        const int activeExpected = zg::expectedSyllables(activeCode, doublePinyinSchema_);
        const bool hasSingle = std::any_of(
            s.assembled.begin(), s.assembled.end(),
            [](const zg::Candidate& item) {
              return zg::utf8Length(item.text) == 1 && zg::hanCount(item.text) == 1;
            });
        if (!grew && (activeExpected <= 1 || hasSingle || s.fetchLimit >= 4096)) {
          break;
        }
        s.fetchLimit *= 2;
      }

      s.demote.setApplied(demotedApplied);
      s.spelledInput = input;
    }
    const zg::CandidateCursor clamped = zg::clampCandidateCursor(
        {s.page, s.highlighted}, static_cast<int>(s.assembled.size()), pageSize);
    s.page = clamped.page;
    s.highlighted = clamped.highlighted;

    bool selected = false;
    const std::string display = composingDisplay(s, snapshot.preedit, input, &selected);
    if (!selected) {
      clearPicked(s);
    }
    const bool inlineMode = useInlinePreedit(s);
    outPreedit = inlineMode ? display : std::string();
    outShowPopup = true;

    if (!s.uiLess && s.focused) {
      PopupState ps;
      ps.visible = true;
      ps.externalPresent = s.clientPopup;
      ps.sessionId = s.sessionId;
      ps.caretRect = s.caretRect;
      ps.preedit = inlineMode ? std::string() : display;
      ps.preeditCaretBytes = static_cast<uint32_t>(ps.preedit.size());
      ps.highlightedIndex = s.highlighted;
      ps.page = s.page;
      const int total = static_cast<int>(s.assembled.size());
      ps.totalPages = (total + pageSize - 1) / pageSize;
      ps.hasPrevPage = s.page > 0;
      ps.hasNextPage = (s.page + 1) * pageSize < total;
      ps.asciiMode = asciiMode;
      ps.traditional = traditional;
      ps.showPinyin = settings_.showPinyin;

      const int begin = s.page * pageSize;
      const int end = std::min(total, begin + pageSize);
      for (int i = begin; i < end; ++i) {
        const auto& c = s.assembled[static_cast<size_t>(i)];
        PopupCandidateView pv;
        pv.text = c.text;
        if (settings_.showPinyin) {
          pv.comment = c.comment;
        }
        pv.rare = c.rare;
        ps.candidates.push_back(std::move(pv));
      }
      popup_->update(ps);
    } else {
      popup_->hide();
    }
    return;
  }

  if (!s.literals.empty()) {
    const std::string litDisplay = zg::insertLiterals(input, s.literals);
    const bool inlineMode = useInlinePreedit(s);
    s.assembled.clear();
    s.page = 0;
    s.highlighted = 0;
    s.fetchLimit = 0;
    s.spelledInput.clear();
    if (inlineMode) {
      outPreedit = litDisplay;
      outShowPopup = false;
      popup_->hide();
    } else {
      outPreedit.clear();
      outShowPopup = true;
      if (!s.uiLess && s.focused) {
        PopupState ps;
        ps.visible = true;
        ps.externalPresent = s.clientPopup;
        ps.sessionId = s.sessionId;
        ps.caretRect = s.caretRect;
        ps.preedit = litDisplay;
        ps.preeditCaretBytes = static_cast<uint32_t>(litDisplay.size());
        ps.asciiMode = asciiMode;
        ps.traditional = traditional;
        ps.showPinyin = settings_.showPinyin;
        popup_->update(ps);
      } else {
        popup_->hide();
      }
    }
    return;
  }

  s.assembled.clear();
  s.page = 0;
  s.highlighted = 0;
  s.fetchLimit = 0;
  s.spelledInput.clear();
  s.literals.clear();
  clearPicked(s);
  outPreedit.clear();
  outShowPopup = false;
  popup_->hide();
}

std::string ServerEngine::flushCommit(SessionState& s) {
  auto& rime = zg::RimeEngine::instance();
  const std::string code = s.spelledInput;
  const std::string committed = rime.commit(s.rimeSession);
  if (committed.empty()) {
    return {};
  }
  const std::string out =
      zg::splitByLiterals(committed, code, s.literals, doublePinyinSchema_);
  recordCommit(committed, true);
  const std::string litText = zg::literalsText(s.literals);
  if (!litText.empty()) {
    recordCommit(litText, false);
  }
  s.literals.clear();
  return out;
}

void ServerEngine::blockWord(const std::string& word) {
  if (word.empty()) {
    return;
  }
  if (std::find(settings_.blockedWords.begin(), settings_.blockedWords.end(), word) ==
      settings_.blockedWords.end()) {
    settings_.blockedWords.push_back(word);
    configWatcher_.saveKeysPreservingExtras(
        {{"blocked_words", joinBlockedWordsCsv(settings_.blockedWords)}}, settings_);
  }
}

void ServerEngine::reviveBlocked(const std::string& text) {
  if (settings_.blockedWords.empty() || text.empty()) {
    return;
  }
  const std::string target = zg::HanVariant::instance().toSimplified(text);
  if (!isDeletableWord(target)) {
    return;
  }
  auto it = std::find(settings_.blockedWords.begin(), settings_.blockedWords.end(), target);
  if (it != settings_.blockedWords.end()) {
    settings_.blockedWords.erase(it);
    configWatcher_.saveKeysPreservingExtras(
        {{"blocked_words", joinBlockedWordsCsv(settings_.blockedWords)}}, settings_);
  }
}

bool ServerEngine::deleteCandidateSlot(SessionState& s, int localIndex) {
  if (s.rimeSession == 0) {
    return false;
  }
  auto& rime = zg::RimeEngine::instance();
  if ((s.englishWord.empty() && rime.input(s.rimeSession).empty()) ||
      s.assembled.empty()) {
    return false;
  }
  const int pageSize = std::max(1, settings_.pageSize);
  if (localIndex < 0 || localIndex >= pageSize) {
    return false;
  }
  const int slot = s.page * pageSize + localIndex;
  if (slot < 0 || slot >= static_cast<int>(s.assembled.size())) {
    return false;
  }
  const zg::Candidate cand = s.assembled[static_cast<size_t>(slot)];
  const CandidateDeleteKind kind = classifyCandidateForDelete(cand.text);
  if (!kind.actionable) {
    return false;
  }
  if (kind.isEnglishLearned) {
    zg::EnglishLearned::instance().remove(cand.text, /*persist=*/true);
  }
  if (kind.isUserWord) {
    if (kind.blockable) {
      blockWord(kind.target);
    }
    if (cand.index >= 0) {
      rime.deleteCandidate(s.rimeSession, cand.index);
    }
    zg::UserWords::instance().remove(kind.target, /*persist=*/true);
    if (cand.text != kind.target) {
      zg::UserWords::instance().remove(cand.text, /*persist=*/true);
    }
  } else if (kind.blockable) {
    blockWord(kind.target);
  }
  s.fetchLimit = 0;
  return true;
}

std::string ServerEngine::commitFirstCandidate(SessionState& s) {
  const int pageSize = std::max(1, settings_.pageSize);
  if (!s.englishWord.empty()) {
    const int slot = s.assembled.empty()
                         ? 0
                         : std::clamp(s.page * pageSize + s.highlighted, 0,
                                      static_cast<int>(s.assembled.size()) - 1);
    const std::string out =
        !s.assembled.empty() ? s.assembled[static_cast<size_t>(slot)].text
                             : s.englishWord;
    recordCommit(out, true);
    if (zg::EnglishLearned::isPureEnglish(out)) {
      zg::EnglishLearned::instance().learn(out);
    }
    s.demote.onNonTopCommit();
    s.directEnglish.reset();
    s.smartPunct.onTextCommitted(out);
    s.englishWord.clear();
    s.assembled.clear();
    s.page = 0;
    s.highlighted = 0;
    s.fetchLimit = 0;
    s.spelledInput.clear();
    s.literals.clear();
    clearPicked(s);
    popup_->hide();
    return out;
  }
  auto& rime = zg::RimeEngine::instance();
  if (s.assembled.empty()) {
    return {};
  }
  const int slot = std::clamp(s.page * pageSize + s.highlighted, 0,
                              static_cast<int>(s.assembled.size()) - 1);
  const zg::Candidate first = s.assembled[static_cast<size_t>(slot)];
  s.spelledInput = rime.input(s.rimeSession);
  bool splitWord = false;
  const std::string trailing =
      tailLiteralsOf(s.spelledInput, s.literals, &splitWord);
  std::string out;
  if (first.index >= 0) {
    rime.selectCandidate(s.rimeSession, first.index);
    out = flushCommit(s);
    if (s.rimeSession != 0 && !rime.input(s.rimeSession).empty()) {
      rime.commitComposition(s.rimeSession);
      out += flushCommit(s);
      if (!rime.input(s.rimeSession).empty()) {
        rime.clearComposition(s.rimeSession);
      }
    }
  } else {
    out = injectedText(s.rimeSession, first.text, s.literals);
    recordCommit(first.text, true);
    const std::string litText = zg::literalsText(s.literals);
    if (!litText.empty()) {
      recordCommit(litText, false);
    }
    s.literals.clear();
    rime.clearComposition(s.rimeSession);
  }
  reviveBlocked(s.pickedText + first.text);
  if (!splitWord && s.pickedText.empty() &&
      zg::EnglishLearned::isPureEnglish(first.text)) {
    zg::EnglishLearned::instance().learn(first.text);
  }
  s.directEnglish.reset();
  if (slot == 0 && !splitWord && !first.text.empty()) {
    s.demote.onTopCommit(first.text, trailing);
  } else {
    s.demote.onNonTopCommit();
  }
  s.smartPunct.onTextCommitted(out);
  s.assembled.clear();
  s.page = 0;
  s.highlighted = 0;
  s.fetchLimit = 0;
  s.spelledInput.clear();
  s.literals.clear();
  clearPicked(s);
  popup_->hide();
  return out;
}

bool ServerEngine::selectSlot(SessionState& s, int slot, std::string& outCommitted) {
  outCommitted.clear();
  if (slot < 0 || slot >= static_cast<int>(s.assembled.size())) {
    return false;
  }
  if (!s.englishWord.empty()) {
    outCommitted = s.assembled[static_cast<size_t>(slot)].text;
    recordCommit(outCommitted, true);
    if (zg::EnglishLearned::isPureEnglish(outCommitted)) {
      zg::EnglishLearned::instance().learn(outCommitted);
    }
    s.demote.onNonTopCommit();
    s.directEnglish.reset();
    s.smartPunct.onTextCommitted(outCommitted);
    s.englishWord.clear();
    s.assembled.clear();
    s.page = 0;
    s.highlighted = 0;
    s.fetchLimit = 0;
    s.spelledInput.clear();
    s.literals.clear();
    clearPicked(s);
    popup_->hide();
    return true;
  }
  auto& rime = zg::RimeEngine::instance();
  const zg::Candidate candidate = s.assembled[static_cast<size_t>(slot)];
  const std::string selectedPinyin = pinyinOfComment(candidate.comment);
  s.spelledInput = rime.input(s.rimeSession);
  bool splitWord = false;
  const std::string trailing =
      tailLiteralsOf(s.spelledInput, s.literals, &splitWord);
  const std::string currentSchema = rime.currentSchema(s.rimeSession);

  if (candidate.index >= 0) {
    rime.selectCandidate(s.rimeSession, candidate.index);
    outCommitted = flushCommit(s);
  } else {
    outCommitted = injectedText(s.rimeSession, candidate.text, s.literals);
    recordCommit(candidate.text, true);
    const std::string litText = zg::literalsText(s.literals);
    if (!litText.empty()) {
      recordCommit(litText, false);
    }
    s.literals.clear();
    rime.clearComposition(s.rimeSession);
  }

  const auto& hv = zg::HanVariant::instance();
  const std::string learnCandidate = hv.toSimplified(candidate.text);
  if (rime.input(s.rimeSession).empty()) {
    const bool hadPicked = !s.pickedText.empty();
    reviveBlocked(s.pickedText + candidate.text);
    if (hadPicked) {
      if (!selectedPinyin.empty()) {
        std::string composed = hv.toSimplified(s.pickedText + candidate.text);
        std::string composedPinyin = s.pickedPinyin;
        if (!composedPinyin.empty()) {
          composedPinyin.push_back(' ');
        }
        composedPinyin += selectedPinyin;
        zg::UserWords::instance().learnPinyin(composed, composedPinyin, false, true);
      }
      if (isHanWord(learnCandidate) && !selectedPinyin.empty()) {
        zg::UserWords::instance().learnPinyin(learnCandidate, selectedPinyin, slot == 0, true);
      }
      clearPicked(s);
    } else if (isHanWord(learnCandidate) && !selectedPinyin.empty()) {
      if (!zg::UserWords::instance().learnPinyin(learnCandidate, selectedPinyin, slot == 0, true)) {
        zg::UserWords::instance().learn(learnCandidate, s.spelledInput, currentSchema, slot == 0);
      }
    } else {
      zg::UserWords::instance().learn(learnCandidate, s.spelledInput, currentSchema, slot == 0);
    }
    if (!splitWord && !hadPicked &&
        zg::EnglishLearned::isPureEnglish(candidate.text)) {
      zg::EnglishLearned::instance().learn(candidate.text);
    }
    s.directEnglish.reset();
    if (slot == 0 && !splitWord && !candidate.text.empty()) {
      s.demote.onTopCommit(candidate.text, trailing);
    } else {
      s.demote.onNonTopCommit();
    }
    s.assembled.clear();
    s.page = 0;
    s.highlighted = 0;
    s.fetchLimit = 0;
    s.spelledInput.clear();
    s.literals.clear();
    popup_->hide();
  } else {
    if (isHanWord(learnCandidate) && !selectedPinyin.empty()) {
      appendPicked(s, candidate.text, selectedPinyin);
      if (zg::utf8Length(learnCandidate) == 1) {
        zg::UserWords::instance().learnPinyin(learnCandidate, selectedPinyin, slot == 0, true);
      }
    }
    s.page = 0;
    s.highlighted = 0;
    s.fetchLimit = 0;
    bool showPopup = false;
    std::string preedit;
    updateSessionAndPopup(s, showPopup, preedit);
  }
  s.smartPunct.onTextCommitted(outCommitted);
  return true;
}

std::string ServerEngine::commitRaw(SessionState& s) {
  if (!s.englishWord.empty()) {
    const std::string out = s.englishWord;
    if (zg::EnglishLearned::isPureEnglish(out)) {
      zg::EnglishLearned::instance().learn(out);
    }
    recordCommit(out, true);
    s.demote.onNonTopCommit();
    s.directEnglish.reset();
    s.smartPunct.onTextCommitted(out);
    s.englishWord.clear();
    s.literals.clear();
    s.assembled.clear();
    s.page = 0;
    s.highlighted = 0;
    s.fetchLimit = 0;
    s.spelledInput.clear();
    clearPicked(s);
    popup_->hide();
    return out;
  }
  auto& rime = zg::RimeEngine::instance();
  const auto snapshot = rime.snapshot(s.rimeSession, 1);
  const bool hasHan = snapshotHasHan(snapshot.preedit);
  const std::string basis =
      (hasHan && !snapshot.preedit.empty()) ? snapshot.preedit : rime.input(s.rimeSession);
  std::string cleaned;
  for (char ch : basis) {
    if (ch != '\'' && ch != ' ') {
      cleaned.push_back(ch);
    }
  }
  std::string out = flushCommit(s);
  rime.clearComposition(s.rimeSession);
  const std::string rawOut = zg::insertLiterals(cleaned, s.literals);
  if (!hasHan && s.pickedText.empty()) {
    const std::string learned = s.directEnglish.consumeWithRaw(rawOut);
    if (!learned.empty()) {
      zg::EnglishLearned::instance().learn(learned);
    }
  } else {
    s.directEnglish.reset();
  }
  out += rawOut;
  recordCommit(rawOut, false);
  s.demote.onNonTopCommit();
  s.smartPunct.onTextCommitted(out);
  s.literals.clear();
  s.assembled.clear();
  s.page = 0;
  s.highlighted = 0;
  s.fetchLimit = 0;
  s.spelledInput.clear();
  clearPicked(s);
  popup_->hide();
  return out;
}

std::string ServerEngine::commitComposing(SessionState& s) {
  if (!s.englishWord.empty()) {
    return commitRaw(s);
  }
  auto& rime = zg::RimeEngine::instance();
  const std::string input = (s.rimeSession != 0) ? rime.input(s.rimeSession) : std::string();
  const auto snapshot = (s.rimeSession != 0) ? rime.snapshot(s.rimeSession, 1) : zg::RimeSnapshot{};
  const std::string display = composingDisplay(s, snapshot.preedit, input);
  std::string out = (s.rimeSession != 0) ? flushCommit(s) : std::string();
  if (s.rimeSession != 0) {
    rime.clearComposition(s.rimeSession);
  }
  out += display;
  recordCommit(display, false);
  s.demote.onNonTopCommit();
  s.smartPunct.onTextCommitted(out);
  s.literals.clear();
  s.assembled.clear();
  s.page = 0;
  s.highlighted = 0;
  s.fetchLimit = 0;
  s.spelledInput.clear();
  clearPicked(s);
  popup_->hide();
  return out;
}

std::string ServerEngine::commitPreview(SessionState& s) {
  if (!s.assembled.empty()) {
    return commitFirstCandidate(s);
  }
  if (s.rimeSession != 0) {
    auto& rime = zg::RimeEngine::instance();
    const std::string input = rime.input(s.rimeSession);
    if (!input.empty()) {
      const auto snapshot = rime.snapshot(s.rimeSession, 1);
      if (!snapshot.commitPreview.empty()) {
        s.spelledInput = input;
        if (rime.commitComposition(s.rimeSession)) {
          std::string out = flushCommit(s);
          if (rime.input(s.rimeSession).empty()) {
            s.assembled.clear();
            s.page = 0;
            s.highlighted = 0;
            s.fetchLimit = 0;
            s.spelledInput.clear();
            s.literals.clear();
            clearPicked(s);
            popup_->hide();
            return out;
          }
        }
      }
    }
  }
  return commitRaw(s);
}

void ServerEngine::clearCompositionState(SessionState& s) {
  if (s.rimeSession != 0) {
    auto& rime = zg::RimeEngine::instance();
    rime.commit(s.rimeSession);
    rime.clearComposition(s.rimeSession);
  }
  s.demote.clearPending();
  s.directEnglish.reset();
  s.englishWord.clear();
  s.literals.clear();
  s.spelledInput.clear();
  s.assembled.clear();
  s.page = 0;
  s.highlighted = 0;
  s.fetchLimit = 0;
  s.tapModVk = 0;
  clearPicked(s);
}

void ServerEngine::handlePunctuation(SessionState& s, const TranslatedKey& tk,
                                     const zg::ipc::WireKeyEvent& ev,
                                     std::string& outCommit, int32_t& outCursorBackSteps) {
  auto& rime = zg::RimeEngine::instance();
  const bool asciiMode = rime.getOption(s.rimeSession, "ascii_mode");
  const bool composing =
      !s.englishWord.empty() || !rime.input(s.rimeSession).empty();
  bool committedFirst = false;
  std::string justCommitted;
  if (composing || !s.literals.empty()) {
    if (!s.assembled.empty()) {
      justCommitted = commitFirstCandidate(s);
      committedFirst = true;
    } else {
      justCommitted = commitRaw(s);
    }
    outCommit += justCommitted;
  } else {
    const std::string flushed = s.directEnglish.onKeySym(tk.sym);
    if (!flushed.empty()) {
      zg::EnglishLearned::instance().learn(flushed);
    }
  }
  const std::string symbol(1, static_cast<char>(tk.sym));
  if (!asciiMode && settings_.chinesePunct && ev.hasSelection == 0) {
    const std::string jumpTarget =
        (tk.sym == '"')
            ? "\xE2\x80\x9D"
            : (tk.sym == '\'' ? "\xE2\x80\x99" : zg::convertPunctuation(symbol, true));
    if (zg::isClosingPunct(jumpTarget) && zg::startsWith(ev.surroundingAfterUTF8, jumpTarget)) {
      s.smartPunct.onPunctuationCommitted(jumpTarget);
      if (committedFirst) {
        s.demote.appendTrailing(jumpTarget);
      } else {
        s.demote.onNonTopCommit();
      }
      outCursorBackSteps = -1;  // Advance caret forward past matching closing punct
      return;
    }
  }
  // If either surroundingBefore or surroundingAfter is non-empty, the host provided
  // authoritative surrounding text; otherwise fall back to tracked last committed/passed char.
  const bool surroundingValid =
      !ev.surroundingBeforeUTF8.empty() || !ev.surroundingAfterUTF8.empty();
  const bool suppressQuoteHalf =
      (tk.sym == '\'' && !settings_.autoPair && s.closeSingleQuote);
  const bool keepHalf =
      !asciiMode && settings_.chinesePunct && !suppressQuoteHalf &&
      s.smartPunct.shouldKeepHalf(tk.sym, justCommitted, surroundingValid,
                                  ev.surroundingBeforeUTF8);
  if (!asciiMode && !keepHalf && settings_.chinesePunct && ev.hasSelection == 0) {
    if (tk.sym == '.' && outCommit.empty() &&
        (ev.surroundingBeforeUTF8.ends_with("\xE3\x80\x82\xE3\x80\x82") ||
         ev.surroundingBeforeUTF8.ends_with(".\xE3\x80\x82") ||
         ev.surroundingBeforeUTF8.ends_with(".."))) {
      const std::string ellipsis = zg::convertPunctuation("...", true);
      outCommit += ellipsis;
      s.smartPunct.onPunctuationCommitted(ellipsis);
      recordCommit("\xE2\x80\xA6", false);
      s.demote.onNonTopCommit();
      return;
    }
  }
  zg::PunctuationResult output = zg::punctuationOutput(
      symbol, asciiMode || keepHalf, settings_.chinesePunct, settings_.autoPair);
  if (!asciiMode && !keepHalf && settings_.chinesePunct && !settings_.autoPair) {
    if (tk.sym == '"') {
      output.text = s.closeDoubleQuote ? "\xE2\x80\x9D" : "\xE2\x80\x9C";
      s.closeDoubleQuote = !s.closeDoubleQuote;
    } else if (tk.sym == '\'') {
      output.text = s.closeSingleQuote ? "\xE2\x80\x99" : "\xE2\x80\x98";
      s.closeSingleQuote = !s.closeSingleQuote;
    }
  }
  if (settings_.fullShape && !keepHalf) {
    output.text = zg::toFullWidth(output.text);
  }
  outCommit += output.text;
  s.smartPunct.onPunctuationCommitted(output.text);
  recordCommit(output.text, false);
  if (committedFirst) {
    s.demote.appendTrailing(output.text);
  } else {
    s.demote.onNonTopCommit();
  }
  if (output.cursorInside) {
    outCursorBackSteps = utf16UnitsAfterCodepoints(output.text, output.cursor);
  }
}

void ServerEngine::recordKey(const std::string& label, zg::StatsKeyKind kind) {
  if (!settings_.typingTodayEnabled && !settings_.typingAnalysisEnabled) {
    return;
  }
  statsSession_.key(label, steadyNowMs(), kind, settings_.typingTodayEnabled,
                    settings_.typingAnalysisEnabled);
}

void ServerEngine::recordKeySym(uint32_t sym) {
  if (sym == kSymBackSpace) {
    recordKey("⌫", zg::StatsKeyKind::Delete);
  } else if (sym == ' ') {
    recordKey("空格", zg::StatsKeyKind::Other);
  } else if (sym == kSymReturn) {
    recordKey("回车", zg::StatsKeyKind::Other);
  } else if ((sym >= 'a' && sym <= 'z') || (sym >= 'A' && sym <= 'Z')) {
    const char ch = (sym >= 'a' && sym <= 'z')
                        ? static_cast<char>(sym - 'a' + 'A')
                        : static_cast<char>(sym);
    recordKey(std::string(1, ch), zg::StatsKeyKind::Letter);
  } else if (sym >= '0' && sym <= '9') {
    recordKey(std::string(1, static_cast<char>(sym)), zg::StatsKeyKind::Other);
  } else if (sym == ',' || sym == '.') {
    recordKey(std::string(1, static_cast<char>(sym)), zg::StatsKeyKind::Other);
  }
}

void ServerEngine::recordCommit(const std::string& text, bool asWord) {
  if (text.empty()) {
    return;
  }
  auto& rime = zg::RimeEngine::instance();
  if (rime.externalGrammarActive()) {
    ++commitsSinceGrammarTrim_;
    if (commitsSinceGrammarTrim_ >= kGrammarTrimEveryCommits) {
      commitsSinceGrammarTrim_ = 0;
      rime.trimGrammarMemory(/*evictCache=*/false, kGrammarSoftCapMb);
    }
  }
  const bool trackWord = asWord && settings_.typingWordsEnabled;
  if (!trackWord && !settings_.typingTodayEnabled) {
    return;
  }
  statsSession_.commit(text, steadyNowMs(), trackWord, settings_.typingTodayEnabled);
  // Persisted lazily in onIdleTick() (after 1s idle) and immediately on focus-loss /
  // reset / end-session / disconnect / shutdown, keeping the typing hot path disk-free.
}

void ServerEngine::flushStats() {
  if (!statsSession_.hasPending()) {
    return;
  }
  // Pick up any recent device_name change from settings.conf before writing stats so
  // keystrokes typed into the rename box never flush back under the old device name.
  maybeReloadSettings(false);
  const zg::TypingStatsRepository repo(zg::typingStatsDir());
  const std::string deviceName = zg::effectiveDeviceName(settings_);
  const std::string deviceId = zg::persistentDeviceId();
  for (const auto& batch : statsSession_.drain()) {
    repo.merge(batch, deviceName, deviceId);
  }
}

bool ServerEngine::composingAnywhere() const {
  if (deployRunning_.load()) {
    return false;
  }
  bool composing = false;
  const auto& rime = zg::RimeEngine::instance();
  sessions_.forEachConst([&](const SessionState& s) {
    if (s.rimeSession != 0 && (!rime.input(s.rimeSession).empty() || !s.literals.empty())) {
      composing = true;
    }
  });
  return composing;
}

bool ServerEngine::isSessionComposing(uint64_t sessionId) const {
  const SessionState* s = sessions_.find(sessionId);
  if (s == nullptr) {
    return false;
  }
  if (!s->englishWord.empty() || !s->literals.empty()) {
    return true;
  }
  return s->rimeSession != 0 && !zg::RimeEngine::instance().input(s->rimeSession).empty();
}

void ServerEngine::triggerManualDeploy() {
  maybeReloadSettings(true);
  if (!deployRunning_.load() && !deployWanted_) {
    requestDeploy(false);
  }
}

void ServerEngine::requestDeploy(bool fullCheck, bool resetRuntime) {
  deployWanted_ = true;
  if (fullCheck) {
    deployFullCheck_ = true;
  }
  if (resetRuntime) {
    deployResetRuntime_ = true;
  }
}

void ServerEngine::warmRimeSession(int64_t session) {
  if (session == 0) {
    return;
  }
  auto& rime = zg::RimeEngine::instance();
  rime.clearComposition(session);
  rime.processKey(session, 'a', 0);
  (void)rime.snapshot(session, 10);
  rime.clearComposition(session);
  rime.processKey(session, 'n', 0);
  rime.processKey(session, 'i', 0);
  (void)rime.snapshot(session, 10);
  rime.clearComposition(session);
}

void ServerEngine::adoptWarmedProbeSession() {
  if (deployRunning_.load()) {
    return;
  }
  joinDeployThread();
  const int64_t warmed = warmedProbeSession_.exchange(0);
  if (warmed == 0) {
    return;
  }
  auto& rime = zg::RimeEngine::instance();
  if (probeSession_ == 0 && rime.currentSchema(warmed) == settings_.schema) {
    probeSession_ = warmed;
    probeDeployGen_ = deployGeneration_.load();
    probeTraditional_ = warmedProbeTrad_.load();
    probeCache_.clear();
    syncProbeSession(settings_.traditional);
    rime.setOption(probeSession_, "emoji", settings_.emoji);
  } else {
    rime.destroySession(warmed);
  }
}

bool ServerEngine::deploySyncNow(bool fullCheck, bool resetRuntime) {
  joinDeployThread();
  const int64_t stray = warmedProbeSession_.exchange(0);
  if (stray != 0) {
    zg::RimeEngine::instance().destroySession(stray);
  }
  destroyClientSessionsForDeploy();
  destroyProbeSession();
  auto& rime = zg::RimeEngine::instance();
  bool ok = true;
  if (resetRuntime) {
    rime.finalize();
    ok = rime.initialize(zg::sharedDir(), zg::userDir());
  }
  if (ok) {
    ok = rime.deploy(fullCheck);
  }
  deployGeneration_.fetch_add(1);
  probeDeployGen_ = deployGeneration_.load();
  ensureProbeSession(settings_.traditional);
  warmRimeSession(probeSession_);
  lastTablesMs_ = zg::newestChangeMs(zg::rimeTablePaths());
  return ok;
}

void ServerEngine::joinDeployThread() {
  if (deployThread_.joinable()) {
    deployThread_.join();
  }
}

void ServerEngine::launchBackgroundDeploy(bool fullCheck, bool resetRuntime) {
  joinDeployThread();
  const int64_t stray = warmedProbeSession_.exchange(0);
  if (stray != 0) {
    zg::RimeEngine::instance().destroySession(stray);
  }
  destroyClientSessionsForDeploy();
  destroyProbeSession();
  const std::string sDir = zg::sharedDir();
  const std::string uDir = zg::userDir();
  const std::string targetSchema = settings_.schema;
  const bool targetTrad = settings_.traditional;
  const bool targetEmoji = settings_.emoji;
  deployRunning_.store(true);
  deployThread_ = std::thread(
      [this, fullCheck, resetRuntime, sDir, uDir, targetSchema, targetTrad, targetEmoji]() {
        auto& rime = zg::RimeEngine::instance();
        bool ok = true;
        if (resetRuntime) {
          // 释放旧 .gram 的 FileMapping 与文件句柄，避免 Windows 删除模型时报错 32 (sharing violation)
          rime.finalize();
          ok = rime.initialize(sDir, uDir);
        }
        if (ok) {
          rime.deploy(fullCheck);
        }
        // Rebuild and warm a live Rime session right inside the background thread so
        // librime keeps its Engine/stabledb/opencc hot in memory (zero 400ms stall on next key).
        int64_t warmed = ok ? rime.createSession() : 0;
        if (warmed != 0) {
          const std::string cur = rime.currentSchema(warmed);
          if (cur != targetSchema) {
            if (!rime.selectSchema(warmed, targetSchema) && cur != "zheguang_pinyin") {
              rime.selectSchema(warmed, "zheguang_pinyin");
            }
          }
          rime.setOption(warmed, "ascii_mode", false);
          rime.setOption(warmed, "traditional", targetTrad);
          rime.setOption(warmed, "emoji", targetEmoji);
          warmRimeSession(warmed);
        }
        warmedProbeTrad_.store(targetTrad);
        const int64_t prev = warmedProbeSession_.exchange(warmed);
        if (prev != 0) {
          rime.destroySession(prev);
        }
        deployGeneration_.fetch_add(1);
        deployRunning_.store(false);
      });
}

void ServerEngine::onIdleTick() {
  if (!initialized_) {
    return;
  }
  if (!deployRunning_.load() &&
      (deployThread_.joinable() || warmedProbeSession_.load() != 0)) {
    adoptWarmedProbeSession();
    zg::UserWords::instance().prepareIndex(settings_.schema);
    lastTablesMs_ = zg::newestChangeMs(zg::rimeTablePaths());
  }
  const int64_t now = zg::monotonicMs();
  const bool composing = composingAnywhere();
  maybeReloadSettings(false);

  if (!composing && statsSession_.hasPending() &&
      (lastActivityMs_ == 0 || now - lastActivityMs_ >= kStatsFlushIdleMs)) {
    flushStats();
  }

  if (!deployRunning_.load() && !composing &&
      (lastTableCheckMs_ == 0 || now - lastTableCheckMs_ >= kTableCheckIntervalMs)) {
    lastTableCheckMs_ = now;
    const int64_t tables = zg::newestChangeMs(zg::rimeTablePaths());
    if (tables != lastTablesMs_) {
      lastTablesMs_ = tables;
      requestDeploy(false);
    }
  }

  bool syncWantsDeploy = false;
  syncBridge_->onTick(composing, syncWantsDeploy);
  if (syncWantsDeploy) {
    requestDeploy(false);
  }

  if (deployWanted_ && !deployRunning_.load() && !composing &&
      (deployResetRuntime_ || lastActivityMs_ == 0 || now - lastActivityMs_ >= kDeployIdleMs)) {
    const bool fullCheck = deployFullCheck_;
    const bool resetRuntime = deployResetRuntime_;
    deployWanted_ = false;
    deployFullCheck_ = false;
    deployResetRuntime_ = false;
    launchBackgroundDeploy(fullCheck, resetRuntime);
  }

  // 大型外置语言模型：空闲满 15s 后主动裁剪工作集，把干净映射页移入 Standby List
  auto& rime = zg::RimeEngine::instance();
  if (rime.externalGrammarActive() && !idleGrammarTrimmed_ && !deployRunning_.load() &&
      !composing && lastActivityMs_ > 0 && now - lastActivityMs_ >= kGrammarIdleTrimMs) {
    rime.trimGrammarMemory(/*evictCache=*/false, /*minRssMb=*/0);
    idleGrammarTrimmed_ = true;
  }
}

void ServerEngine::onSkinSettingChange() {
  popup_->onSkinSettingsChanged();
  if (statusBarSkinCb_) {
    statusBarSkinCb_();
  }
}

void ServerEngine::onConnectionDisconnected(uint64_t connectionId) {
  const auto ids = sessions_.sessionsForConnection(connectionId);
  if (ids.empty()) {
    return;
  }
  bool activeCleared = false;
  for (uint64_t sid : ids) {
    if (SessionState* s = sessions_.find(sid)) {
      clearCompositionState(*s);
      if (s->rimeSession != 0) {
        zg::RimeEngine::instance().destroySession(s->rimeSession);
        s->rimeSession = 0;
      }
    }
    sessions_.remove(sid);
    if (activeSessionId_ == sid) {
      activeSessionId_ = 0;
      activeCleared = true;
      popup_->hide();
    }
  }
  if (activeCleared || lastPublishedImeActive_ != hasFocusedSession()) {
    publishTrayMenuState();
  }
  flushStats();
}

void ServerEngine::selectCandidateFromPopup(uint64_t sessionId, int pageSlot) {
  SessionState* s = sessions_.find(sessionId);
  if (s == nullptr || s->rimeSession == 0) {
    return;
  }
  const int absSlot = s->page * std::max(1, settings_.pageSize) + pageSlot;
  std::string committed;
  if (!selectSlot(*s, absSlot, committed)) {
    return;
  }
  if (!committed.empty()) {
    s->pendingCommits.push_back(std::move(committed));
    notifyClient(*s, zg::ipc::kNotifyPendingCommit, 0);
  }
}

void ServerEngine::prevPageFromPopup(uint64_t sessionId) {
  SessionState* s = sessions_.find(sessionId);
  if (s == nullptr || s->rimeSession == 0 || s->page <= 0) {
    return;
  }
  --s->page;
  s->highlighted = 0;
  bool showPopup = false;
  std::string preedit;
  updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
}

void ServerEngine::nextPageFromPopup(uint64_t sessionId) {
  SessionState* s = sessions_.find(sessionId);
  if (s == nullptr || s->rimeSession == 0) {
    return;
  }
  const int pageSize = std::max(1, settings_.pageSize);
  const int total = static_cast<int>(s->assembled.size());
  if ((s->page + 1) * pageSize >= total) {
    return;
  }
  ++s->page;
  s->highlighted = 0;
  bool showPopup = false;
  std::string preedit;
  updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
}

bool ServerEngine::hasFocusedSession() const {
  bool focused = false;
  sessions_.forEachConst([&](const SessionState& sess) {
    if (sess.focused) {
      focused = true;
    }
  });
  return focused;
}

TrayMenuState ServerEngine::trayMenuStateThreadSafe() const {
  std::lock_guard<std::mutex> lock(trayStateMutex_);
  return trayState_;
}

void ServerEngine::publishTrayMenuState() {
  bool activeAscii = menuAsciiMode_;
  if (const SessionState* active = sessions_.find(activeSessionId_)) {
    activeAscii = active->savedAsciiMode;
  }
  TrayMenuState st;
  st.imeActive = hasFocusedSession();
  lastPublishedImeActive_ = st.imeActive;
  st.asciiMode = activeAscii;
  st.schema = settings_.schema;
  st.chinesePunct = settings_.chinesePunct;
  st.traditional = settings_.traditional;
  st.emoji = settings_.emoji;
  st.fullShape = settings_.fullShape;
  {
    std::lock_guard<std::mutex> lock(trayStateMutex_);
    trayState_ = st;
  }
  if (statusBarStateCb_) {
    statusBarStateCb_(st);
  }
}

std::string ServerEngine::rememberedDoubleSchema() const {
  if (settings_.lastDoubleSchema == "zheguang_flypy" ||
      settings_.lastDoubleSchema == "zheguang_ziranma" ||
      settings_.lastDoubleSchema == "zheguang_microsoft") {
    return settings_.lastDoubleSchema;
  }
  return "zheguang_flypy";
}

void ServerEngine::switchInputModeFromMenu(bool asciiMode, const std::string& schema) {
  maybeReloadSettings(false);
  bool schemaChanged = false;
  std::vector<std::pair<std::string, std::string>> updates;
  if (!schema.empty() && schema != settings_.schema) {
    settings_.schema = schema;
    schemaChanged = true;
    updates.emplace_back("schema", schema);
    if (schema == "zheguang_flypy" || schema == "zheguang_ziranma" ||
        schema == "zheguang_microsoft") {
      settings_.lastDoubleSchema = schema;
      updates.emplace_back("last_double_schema", schema);
    }
    updateDoublePinyinFlag();
    ++configGeneration_;
    destroyProbeSession();
    if (!deployRunning_.load()) {
      adoptWarmedProbeSession();
      ensureProbeSession(settings_.traditional);
      warmRimeSession(probeSession_);
      zg::UserWords::instance().prepareIndex(settings_.schema);
    }
  }
  if (!updates.empty()) {
    configWatcher_.saveKeysPreservingExtras(updates, settings_);
  }
  menuAsciiMode_ = asciiMode;
  auto& rime = zg::RimeEngine::instance();
  sessions_.forEach([&](SessionState& s) {
    const bool composing =
        !s.englishWord.empty() ||
        (s.rimeSession != 0 && !rime.input(s.rimeSession).empty()) ||
        !s.literals.empty();
    if (asciiMode && composing) {
      std::string committed = commitRaw(s);
      if (!committed.empty()) {
        s.pendingCommits.push_back(std::move(committed));
        notifyClient(s, zg::ipc::kNotifyPendingCommit, 0);
      }
    }
    s.savedAsciiMode = asciiMode;
    if (s.rimeSession != 0) {
      if (schemaChanged) {
        applySchema(s, /*resetAscii=*/false);
        s.page = 0;
        s.highlighted = 0;
      } else {
        rime.setOption(s.rimeSession, "ascii_mode", asciiMode);
      }
      if (asciiMode && s.sessionId == activeSessionId_) {
        clearCompositionState(s);
        popup_->hide();
        if (s.clientPopup) {
          notifyClientPopupFrame(s.sessionId);
        }
      }
    }
    notifyClient(s, zg::ipc::kNotifyAsciiMode, asciiMode ? 1u : 0u);
  });
  publishTrayMenuState();
}

void ServerEngine::toggleDoublePinyinFromMenu() {
  maybeReloadSettings(false);
  if (doublePinyinSchema_) {
    switchInputModeFromMenu(/*asciiMode=*/false, "zheguang_pinyin");
  } else {
    switchInputModeFromMenu(/*asciiMode=*/false, rememberedDoubleSchema());
  }
}

void ServerEngine::toggleChinesePunctFromMenu() {
  maybeReloadSettings(false);
  settings_.chinesePunct = !settings_.chinesePunct;
  configWatcher_.saveKeysPreservingExtras(
      {{"chinese_punct", settings_.chinesePunct ? "true" : "false"}}, settings_);
  publishTrayMenuState();
}

void ServerEngine::toggleTraditionalFromMenu() {
  maybeReloadSettings(false);
  const bool nextTrad = !settings_.traditional;
  settings_.traditional = nextTrad;
  traditionalAtomic_.store(nextTrad, std::memory_order_relaxed);
  probeCache_.clear();
  syncProbeSession(nextTrad);
  configWatcher_.saveTraditionalPreservingExtras(nextTrad, settings_);
  ++configGeneration_;

  auto& rime = zg::RimeEngine::instance();
  sessions_.forEach([&](SessionState& s) {
    s.savedTraditional = nextTrad;
    if (s.rimeSession != 0) {
      rime.setOption(s.rimeSession, "traditional", nextTrad);
      s.appliedConfigGen = configGeneration_;
      if (s.sessionId == activeSessionId_ &&
          (!rime.input(s.rimeSession).empty() || !s.literals.empty())) {
        bool showPopup = false;
        std::string preedit;
        updateSessionAndPopup(s, showPopup, preedit);
      }
    }
  });
  publishTrayMenuState();
}

void ServerEngine::toggleEmojiFromMenu() {
  maybeReloadSettings(false);
  const bool nextEmoji = !settings_.emoji;
  settings_.emoji = nextEmoji;
  probeCache_.clear();
  if (probeSession_ != 0) {
    zg::RimeEngine::instance().setOption(probeSession_, "emoji", nextEmoji);
  }
  configWatcher_.saveKeysPreservingExtras(
      {{"emoji", nextEmoji ? "true" : "false"}}, settings_);
  ++configGeneration_;

  auto& rime = zg::RimeEngine::instance();
  sessions_.forEach([&](SessionState& s) {
    if (s.rimeSession != 0) {
      rime.setOption(s.rimeSession, "emoji", nextEmoji);
      s.appliedConfigGen = configGeneration_;
      if (s.sessionId == activeSessionId_ &&
          (!rime.input(s.rimeSession).empty() || !s.literals.empty())) {
        bool showPopup = false;
        std::string preedit;
        updateSessionAndPopup(s, showPopup, preedit);
      }
    }
  });
  publishTrayMenuState();
}

void ServerEngine::toggleFullShapeFromMenu() {
  maybeReloadSettings(false);
  const bool nextFull = !settings_.fullShape;
  settings_.fullShape = nextFull;
  configWatcher_.saveKeysPreservingExtras(
      {{"full_shape", nextFull ? "true" : "false"}}, settings_);
  ++configGeneration_;

  auto& rime = zg::RimeEngine::instance();
  sessions_.forEach([&](SessionState& s) {
    if (s.rimeSession != 0) {
      rime.setOption(s.rimeSession, "full_shape", nextFull);
      s.appliedConfigGen = configGeneration_;
    }
  });
  publishTrayMenuState();
}

void ServerEngine::toggleAsciiModeFromPopup(uint64_t sessionId) {
  SessionState* s = sessions_.find(sessionId);
  if (s == nullptr || !ensureClientSession(*s)) {
    return;
  }
  auto& rime = zg::RimeEngine::instance();
  const bool next = !rime.getOption(s->rimeSession, "ascii_mode");
  if (next && (!s->englishWord.empty() || !rime.input(s->rimeSession).empty() ||
               !s->literals.empty())) {
    std::string committed = commitRaw(*s);
    if (!committed.empty()) {
      s->pendingCommits.push_back(std::move(committed));
      notifyClient(*s, zg::ipc::kNotifyPendingCommit, 0);
    }
  }
  rime.setOption(s->rimeSession, "ascii_mode", next);
  s->savedAsciiMode = next;
  notifyClient(*s, zg::ipc::kNotifyAsciiMode, next ? 1u : 0u);
  publishTrayMenuState();
  bool showPopup = false;
  std::string preedit;
  updateSessionAndPopup(*s, showPopup, preedit);
}

std::vector<uint8_t> ServerEngine::handleRequest(uint64_t connectionId,
                                                 const zg::ipc::MsgHeader& hdr,
                                                 const uint8_t* payload,
                                                 size_t payloadLen) {
  using namespace zg::ipc;
  auto& rime = zg::RimeEngine::instance();

  switch (hdr.op) {
    case OP_HELLO: {
      HelloRequest req;
      if (!decodeHelloRequest(payload, payloadLen, req)) {
        return {};  // Malformed payload -> close pipe
      }
      maybeReloadSettings(false);
      SessionState& s = sessions_.createSession(connectionId, req);
      s.savedAsciiMode = menuAsciiMode_;
      s.savedTraditional = settings_.traditional;
      s.appliedSchema = settings_.schema;
      s.appliedDeployGen = deployGeneration_.load();
      s.appliedConfigGen = configGeneration_;
      if (!deployRunning_.load()) {
        adoptWarmedProbeSession();
        const uint64_t gen = deployGeneration_.load();
        if (probeDeployGen_ != gen) {
          destroyProbeSession();
          probeDeployGen_ = gen;
        }
        ensureProbeSession(settings_.traditional);
        s.rimeSession = rime.createSession();
        applySchema(s, /*resetAscii=*/false);
      }
      activeSessionId_ = s.sessionId;
      if (s.savedAsciiMode) {
        notifyClient(s, zg::ipc::kNotifyAsciiMode, 1u);
      }
      publishTrayMenuState();
      if (!s.uiLess) {
        popup_->warmupForCaret(ipc::WireRect{0, 0, 1, 1});
      }
      HelloResponse resp;
      resp.sessionId = s.sessionId;
      return encodeFrame(OP_HELLO, kFlagNone, s.sessionId, encodeHelloResponse(resp));
    }

    case OP_END_SESSION: {
      SessionState* s = sessions_.find(hdr.sessionId);
      if (s == nullptr) {
        return encodeFrame(OP_END_SESSION, kFlagError, hdr.sessionId, {});
      }
      clearCompositionState(*s);
      s->smartPunct.reset();
      flushStats();
      if (s->rimeSession != 0) {
        rime.destroySession(s->rimeSession);
        s->rimeSession = 0;
      }
      if (activeSessionId_ == hdr.sessionId) {
        activeSessionId_ = 0;
        popup_->hide();
      }
      sessions_.remove(hdr.sessionId);
      if (activeSessionId_ == 0 || lastPublishedImeActive_ != hasFocusedSession()) {
        publishTrayMenuState();
      }
      return encodeFrame(OP_END_SESSION, kFlagNone, hdr.sessionId, {});
    }

    case OP_RESET: {
      SessionState* s = sessions_.find(hdr.sessionId);
      if (s == nullptr) {
        return encodeFrame(OP_RESET, kFlagError, hdr.sessionId, {});
      }
      std::string committed;
      const bool hasInput =
          s->rimeSession != 0 && !rime.input(s->rimeSession).empty();
      const bool composing =
          !s->englishWord.empty() || hasInput || !s->literals.empty();
      if (composing) {
        if (settings_.switchBehavior == "commit_raw") {
          committed = commitRaw(*s);
        } else if (settings_.switchBehavior == "commit_composing") {
          committed = commitComposing(*s);
        } else if (settings_.switchBehavior == "commit_preview") {
          committed = commitPreview(*s);
        }
      }
      clearCompositionState(*s);
      s->smartPunct.reset();
      if (activeSessionId_ == s->sessionId) {
        popup_->hide();
      }
      return encodeFrame(OP_RESET, kFlagNone, s->sessionId, encodeResetResponse({committed}));
    }

    case OP_FOCUS: {
      FocusRequest req;
      if (!decodeFocusRequest(payload, payloadLen, req)) {
        return {};
      }
      SessionState* s = sessions_.find(hdr.sessionId);
      if (s == nullptr) {
        return encodeFrame(OP_FOCUS, kFlagError, hdr.sessionId, {});
      }
      s->focused = (req.focused & kFocusFlagFocused) != 0;
      if (s->focused) {
        s->clientPopup = (req.focused & kFocusFlagClientPopup) != 0;
      }
      s->caretRect = req.caret;
      if (!s->focused) {
        s->tapModVk = 0;
        s->smartPunct.reset();
        if (activeSessionId_ == s->sessionId) {
          popup_->hide();
        }
        if (lastPublishedImeActive_ != hasFocusedSession()) {
          publishTrayMenuState();
        }
      } else {
        maybeReloadSettings(false);
        s->smartPunct.reset();
        activeSessionId_ = s->sessionId;
        // Prewarm immediately when the user switches to / focuses an input box so
        // the upcoming first keystroke hits a hot session, index, and DPI-matched popup.
        if (!deployRunning_.load()) {
          adoptWarmedProbeSession();
          const uint64_t gen = deployGeneration_.load();
          if (probeDeployGen_ != gen) {
            destroyProbeSession();
            probeDeployGen_ = gen;
          }
          const bool createdProbe = (probeSession_ == 0);
          ensureProbeSession(settings_.traditional);
          if (createdProbe) {
            warmRimeSession(probeSession_);
          }
          if (s->rimeSession == 0) {
            ensureClientSession(*s);
          }
          zg::UserWords::instance().prepareIndex(settings_.schema);
        }
        publishTrayMenuState();
        if (hasPopupContent(*s)) {
          bool showPopup = false;
          std::string preedit;
          updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
        } else if (!s->uiLess) {
          popup_->warmupForCaret(req.caret);
        }
      }
      return encodeFrame(OP_FOCUS, kFlagNone, s->sessionId, encodeFocusResponse({1}));
    }

    case OP_TOGGLE_OPTION: {
      ToggleOptionRequest req;
      if (!decodeToggleOptionRequest(payload, payloadLen, req)) {
        return {};
      }
      SessionState* s = sessions_.find(hdr.sessionId);
      if (s == nullptr || !ensureClientSession(*s)) {
        return encodeFrame(OP_TOGGLE_OPTION, kFlagError, hdr.sessionId, {});
      }
      const bool val = (req.value != 0);
      rime.setOption(s->rimeSession, req.optionName, val);
      if (req.optionName == "ascii_mode") {
        s->savedAsciiMode = val;
        publishTrayMenuState();
      } else if (req.optionName == "traditional") {
        s->savedTraditional = val;
        probeCache_.clear();
        syncProbeSession(val);
      }
      if ((req.optionName == "traditional" || req.optionName == "ascii_mode") &&
          !rime.input(s->rimeSession).empty()) {
        bool showPopup = false;
        std::string preedit;
        updateSessionAndPopup(*s, showPopup, preedit);
      }
      ToggleOptionResponse resp;
      resp.asciiMode = rime.getOption(s->rimeSession, "ascii_mode") ? 1 : 0;
      resp.traditional = rime.getOption(s->rimeSession, "traditional") ? 1 : 0;
      return encodeFrame(OP_TOGGLE_OPTION, kFlagNone, s->sessionId,
                         encodeToggleOptionResponse(resp));
    }

    case OP_POLL_PENDING_COMMIT: {
      SessionState* s = sessions_.find(hdr.sessionId);
      if (s == nullptr) {
        return encodeFrame(OP_POLL_PENDING_COMMIT, kFlagError, hdr.sessionId, {});
      }
      PollPendingCommitResponse resp;
      if (!s->pendingCommits.empty()) {
        resp.commitTextUTF8 = std::move(s->pendingCommits.front());
        s->pendingCommits.pop_front();
      }
      resp.preeditUTF8 = currentPreedit(*s);
      resp.hasMore = s->pendingCommits.empty() ? 0 : 1;
      return encodeFrame(OP_POLL_PENDING_COMMIT, kFlagNone, s->sessionId,
                         encodePollPendingCommitResponse(resp));
    }

    case OP_GET_POPUP_FRAME: {
      GetPopupFrameRequest req{};
      if (!decodeGetPopupFrameRequest(payload, payloadLen, req)) {
        return {};
      }
      SessionState* s = sessions_.find(hdr.sessionId);
      if (s == nullptr) {
        return encodeFrame(OP_GET_POPUP_FRAME, kFlagError, hdr.sessionId, {});
      }
      PopupFrameResponse resp{};
      popup_->snapshotFrame(s->sessionId, req.lastRevision, resp);
      return encodeFrame(OP_GET_POPUP_FRAME, kFlagNone, s->sessionId,
                         encodePopupFrameResponse(resp));
    }

    case OP_POPUP_MOUSE: {
      PopupMouseRequest req{};
      if (!decodePopupMouseRequest(payload, payloadLen, req)) {
        return {};
      }
      SessionState* s = sessions_.find(hdr.sessionId);
      if (s == nullptr) {
        return encodeFrame(OP_POPUP_MOUSE, kFlagError, hdr.sessionId, {});
      }
      PopupMouseResponse resp{};
      resp.frameDirty = popup_->handleExternalMouse(s->sessionId, req) ? 1 : 0;
      return encodeFrame(OP_POPUP_MOUSE, kFlagNone, s->sessionId,
                         encodePopupMouseResponse(resp));
    }

    case OP_KEY_EVENT: {
      WireKeyEvent ev;
      if (!decodeKeyEvent(payload, payloadLen, ev)) {
        return {};
      }
      SessionState* s = sessions_.find(hdr.sessionId);
      if (s == nullptr || !ensureClientSession(*s)) {
        // Unknown sessionId: return error header without closing pipe (T2-F07-03).
        return encodeFrame(OP_KEY_EVENT, kFlagError, hdr.sessionId, {});
      }

      lastActivityMs_ = zg::monotonicMs();
      idleGrammarTrimmed_ = false;
      syncBridge_->onKeyActivity();
      if ((ev.mods & (kModCtrl | kModAlt | kModSuper)) == 0 ||
          ev.caret.left != 0 || ev.caret.top != 0 ||
          ev.caret.right != 0 || ev.caret.bottom != 0) {
        s->caretRect = ev.caret;
      }
      s->focused = true;
      activeSessionId_ = s->sessionId;
      if (!lastPublishedImeActive_) {
        publishTrayMenuState();
      }

      const uint64_t currentGen = deployGeneration_.load();
      if ((s->appliedDeployGen != currentGen || s->appliedConfigGen != configGeneration_) &&
          s->englishWord.empty() &&
          rime.input(s->rimeSession).empty() &&
          s->literals.empty()) {
        if (s->appliedDeployGen != currentGen || s->appliedSchema != settings_.schema) {
          applySchema(*s, /*resetAscii=*/false);
          s->page = 0;
          s->highlighted = 0;
        } else {
          rime.setOption(s->rimeSession, "traditional", settings_.traditional);
          rime.setOption(s->rimeSession, "emoji", settings_.emoji);
          rime.setOption(s->rimeSession, "full_shape", settings_.fullShape);
          s->savedTraditional = settings_.traditional;
          s->appliedConfigGen = configGeneration_;
        }
        s->appliedDeployGen = currentGen;
      }

      if (lastSettingsPollMs_ == 0 ||
          (lastActivityMs_ - lastSettingsPollMs_) >= kKeySettingsPollMs) {
        maybeReloadSettings(false);
      }

      const TranslatedKey tk = translateKey(ev);
      KeyEventResponse resp;

      auto fillFlags = [&](bool showPopup, const std::string& preedit) {
        resp.preeditUTF8 = preedit;
        resp.preeditCaretBytes = static_cast<uint32_t>(preedit.size());
        resp.asciiMode = rime.getOption(s->rimeSession, "ascii_mode") ? 1 : 0;
        resp.traditional = rime.getOption(s->rimeSession, "traditional") ? 1 : 0;
        resp.showPopup = showPopup ? 1 : 0;
      };

      auto performAsciiToggle = [&](bool& outShowPopup, std::string& outPreedit) {
        if (!s->englishWord.empty() || !rime.input(s->rimeSession).empty() ||
            !s->literals.empty()) {
          resp.commitTextUTF8 = commitRaw(*s);
        }
        const bool nextAscii = !rime.getOption(s->rimeSession, "ascii_mode");
        rime.setOption(s->rimeSession, "ascii_mode", nextAscii);
        s->savedAsciiMode = nextAscii;
        s->demote.reset();
        s->smartPunct.clearSuppression();
        publishTrayMenuState();
        s->page = 0;
        s->highlighted = 0;
        updateSessionAndPopup(*s, outShowPopup, outPreedit);
        resp.eaten = 1;
      };

      auto performFullShapeToggle = [&](bool& outShowPopup, std::string& outPreedit) {
        const bool nextFull = !settings_.fullShape;
        settings_.fullShape = nextFull;
        configWatcher_.saveKeysPreservingExtras(
            {{"full_shape", nextFull ? "true" : "false"}}, settings_);
        ++configGeneration_;
        sessions_.forEach([&](SessionState& sess) {
          if (sess.rimeSession != 0) {
            rime.setOption(sess.rimeSession, "full_shape", nextFull);
            sess.appliedConfigGen = configGeneration_;
          }
        });
        s->demote.reset();
        publishTrayMenuState();
        updateSessionAndPopup(*s, outShowPopup, outPreedit);
        resp.eaten = 1;
      };

      auto performChinesePunctToggle = [&]() {
        const bool nextPunct = !settings_.chinesePunct;
        settings_.chinesePunct = nextPunct;
        configWatcher_.saveKeysPreservingExtras(
            {{"chinese_punct", nextPunct ? "true" : "false"}}, settings_);
        s->demote.reset();
        publishTrayMenuState();
        resp.eaten = 1;
      };

      // 1. Solo modifier tap (synthetic ShiftTap/CtrlTap flag OR Shift/Ctrl key-up <= 500ms)
      if (tk.isShiftTap || tk.isCtrlTap ||
          (tk.isKeyUp && (tk.isShiftKey || tk.isCtrlKey))) {
        bool isTap = tk.isShiftTap || tk.isCtrlTap;
        uint16_t tapVk = 0;
        if (isTap) {
          if (tk.vkCode != 0) {
            tapVk = tk.vkCode;
          } else {
            tapVk = tk.isShiftTap ? static_cast<uint16_t>(VK_SHIFT)
                                  : static_cast<uint16_t>(VK_CONTROL);
          }
        } else if (s->tapModVk != 0) {
          const bool sameFamily =
              (tk.isShiftKey && (s->tapModVk == VK_SHIFT || s->tapModVk == VK_LSHIFT ||
                                 s->tapModVk == VK_RSHIFT)) ||
              (tk.isCtrlKey && (s->tapModVk == VK_CONTROL || s->tapModVk == VK_LCONTROL ||
                                s->tapModVk == VK_RCONTROL));
          const bool sideMatches =
              sameFamily &&
              (s->tapModVk == tk.vkCode ||
               s->tapModVk == (tk.isShiftKey ? VK_SHIFT : VK_CONTROL) ||
               tk.vkCode == (tk.isShiftKey ? VK_SHIFT : VK_CONTROL));
          if (sideMatches) {
            const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - s->tapModPressedAt)
                                  .count();
            isTap = (held <= 500);
            tapVk = (tk.vkCode != VK_SHIFT && tk.vkCode != VK_CONTROL)
                        ? tk.vkCode
                        : s->tapModVk;
          }
        }
        s->tapModVk = 0;
        if (isTap && zg::matchesSoloModifierTapWinVk(settings_.asciiModeShortcut, tapVk)) {
          bool showPopup = false;
          std::string preedit;
          performAsciiToggle(showPopup, preedit);
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
        fillFlags(hasPopupContent(*s), currentPreedit(*s));
        return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
      }

      if (tk.isKeyUp) {
        fillFlags(hasPopupContent(*s), currentPreedit(*s));
        return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
      }

      // 2. Standalone Ctrl key-down (tracks tap timing when raw events are sent directly)
      //    & custom ascii/traditional/full_shape/delete shortcuts (incl. Shift+Space),
      //    Ctrl+Backspace whole-word demote & other modifier combos
      const bool isShiftSpace =
          !tk.ctrl && !tk.alt && !tk.super && tk.shift && tk.vkCode == VK_SPACE;
      if (tk.ctrl || tk.alt || tk.super || tk.isCtrlKey || isShiftSpace) {
        if (tk.isCtrlKey && !tk.shift && !tk.alt && !tk.super) {
          if (s->tapModVk == 0) {
            s->tapModVk = tk.vkCode != 0 ? tk.vkCode : static_cast<uint16_t>(VK_CONTROL);
            s->tapModPressedAt = std::chrono::steady_clock::now();
          } else if (s->tapModVk != tk.vkCode) {
            s->tapModVk = 0;
          }
          fillFlags(hasPopupContent(*s), currentPreedit(*s));
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
        s->tapModVk = 0;
        bool showPopup = hasPopupContent(*s);
        std::string preedit = currentPreedit(*s);
        if (zg::matchesShortcutWinVk(settings_.asciiModeShortcut, tk.ctrl, tk.alt,
                                     tk.shift, tk.super, tk.vkCode)) {
          performAsciiToggle(showPopup, preedit);
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
        if (zg::matchesShortcutWinVk(settings_.traditionalShortcut, tk.ctrl, tk.alt,
                                     tk.shift, tk.super, tk.vkCode)) {
          const bool nextTrad = !rime.getOption(s->rimeSession, "traditional");
          rime.setOption(s->rimeSession, "traditional", nextTrad);
          s->savedTraditional = nextTrad;
          settings_.traditional = nextTrad;
          traditionalAtomic_.store(nextTrad, std::memory_order_relaxed);
          probeCache_.clear();
          syncProbeSession(nextTrad);
          configWatcher_.saveTraditionalPreservingExtras(nextTrad, settings_);
          s->demote.reset();
          publishTrayMenuState();
          updateSessionAndPopup(*s, showPopup, preedit);
          resp.eaten = 1;
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
        if (zg::matchesShortcutWinVk(settings_.fullShapeShortcut, tk.ctrl, tk.alt,
                                     tk.shift, tk.super, tk.vkCode)) {
          performFullShapeToggle(showPopup, preedit);
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
        if (zg::matchesShortcutWinVk(settings_.chinesePunctShortcut, tk.ctrl, tk.alt,
                                     tk.shift, tk.super, tk.vkCode)) {
          performChinesePunctToggle();
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
        const bool composingForPaging =
            !s->englishWord.empty() || !rime.input(s->rimeSession).empty() ||
            !s->literals.empty();
        if (composingForPaging) {
          const int pageSize = std::max(1, settings_.pageSize);
          const int total = static_cast<int>(s->assembled.size());
          if (zg::matchesPagingShortcutListWinVk(settings_.pagePrevShortcuts, tk.ctrl,
                                                tk.alt, tk.shift, tk.super,
                                                tk.vkCode)) {
            if (s->page > 0) {
              --s->page;
              s->highlighted = 0;
              updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
            }
            resp.eaten = 1;
            fillFlags(showPopup, preedit);
            return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
          }
          if (zg::matchesPagingShortcutListWinVk(settings_.pageNextShortcuts, tk.ctrl,
                                                tk.alt, tk.shift, tk.super,
                                                tk.vkCode)) {
            if ((s->page + 1) * pageSize < total) {
              ++s->page;
              s->highlighted = 0;
              updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
            }
            resp.eaten = 1;
            fillFlags(showPopup, preedit);
            return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
          }
        }
        if ((!s->englishWord.empty() || !rime.input(s->rimeSession).empty()) &&
            !s->assembled.empty()) {
          const std::string& delSpec = settings_.deleteCandidateShortcut;
          bool matchedDelete = false;
          int localIdx = s->highlighted;
          if (delSpec == "both" || delSpec == "ctrl_digits") {
            if (tk.ctrl && !tk.alt && !tk.super && !tk.shift) {
              if (tk.vkCode >= '1' && tk.vkCode <= '9') {
                matchedDelete = true;
                localIdx = static_cast<int>(tk.vkCode - '1');
              } else if (delSpec == "both" && tk.vkCode == VK_DELETE) {
                matchedDelete = true;
              }
            }
          } else if (zg::matchesShortcutWinVk(delSpec, tk.ctrl, tk.alt, tk.shift,
                                              tk.super, tk.vkCode)) {
            matchedDelete = true;
          }
          if (matchedDelete) {
            if (deleteCandidateSlot(*s, localIdx)) {
              updateSessionAndPopup(*s, showPopup, preedit);
            }
            resp.eaten = 1;
            fillFlags(showPopup, preedit);
            return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
          }
        }
        if (tk.ctrl || tk.alt || tk.super) {
          if (tk.ctrl && !tk.alt && !tk.super && tk.vkCode == VK_BACK &&
              rime.input(s->rimeSession).empty() && s->literals.empty()) {
            // Ctrl+Backspace deletes the whole word just committed -> activate backspace demotion
            s->demote.onBackspaceWholeWord();
            s->smartPunct.onBackspace();
          } else if (!isModifierVk(tk.vkCode)) {
            s->demote.reset();
            s->smartPunct.reset();
          }
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
      }

      // 3. Shift key-down (never eaten; tracks tap timing)
      if (tk.isShiftKey) {
        if (s->tapModVk == 0) {
          s->tapModVk = tk.vkCode != 0 ? tk.vkCode : static_cast<uint16_t>(VK_SHIFT);
          s->tapModPressedAt = std::chrono::steady_clock::now();
        } else if (s->tapModVk != tk.vkCode) {
          s->tapModVk = 0;
        }
        fillFlags(hasPopupContent(*s), currentPreedit(*s));
        return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
      }

      s->tapModVk = 0;

      // 4. Configurable composing paging shortcuts (supports bare -, =, ,, ., [, ], PgUp/PgDn, arrows, Tab)
      const std::string input = rime.input(s->rimeSession);
      const bool englishWordNow = !s->englishWord.empty();
      const bool composingNowKey = englishWordNow || !input.empty() || !s->literals.empty();
      const int pageSize = std::max(1, settings_.pageSize);
      const int total = static_cast<int>(s->assembled.size());
      if (composingNowKey) {
        if (zg::matchesPagingShortcutListWinVk(settings_.pagePrevShortcuts, tk.ctrl,
                                              tk.alt, tk.shift, tk.super,
                                              tk.vkCode)) {
          bool showPopup = hasPopupContent(*s);
          std::string preedit = currentPreedit(*s);
          if (s->page > 0) {
            --s->page;
            s->highlighted = 0;
            updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
          }
          resp.eaten = 1;
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
        if (zg::matchesPagingShortcutListWinVk(settings_.pageNextShortcuts, tk.ctrl,
                                              tk.alt, tk.shift, tk.super,
                                              tk.vkCode)) {
          bool showPopup = hasPopupContent(*s);
          std::string preedit = currentPreedit(*s);
          if ((s->page + 1) * pageSize < total) {
            ++s->page;
            s->highlighted = 0;
            updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
          }
          resp.eaten = 1;
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
      }

      // 5. Core key dispatch

      zg::KeyInput probe;
      probe.kind = tk.kind;
      probe.sym = tk.sym;
      probe.composing = englishWordNow || !input.empty() || !s->literals.empty();
      probe.onlyLiterals = !englishWordNow && input.empty() && !s->literals.empty();
      probe.englishWordMode = englishWordNow;
      probe.capitalEnglishCompose = settings_.capitalEnglishCompose;
      probe.capsLock = tk.capsLock;
      probe.asciiMode = rime.getOption(s->rimeSession, "ascii_mode");
      probe.hasCandidates = !s->assembled.empty();
      probe.hasNextPage = (s->page + 1) * pageSize < total;
      probe.hasPrevPage = s->page > 0;
      probe.verticalCandidates = isVerticalCandidateList();
      probe.highlightedSlot = s->highlighted;
      probe.shift = tk.shift;
      probe.ctrl = tk.ctrl;
      probe.alt = tk.alt;
      probe.super = tk.super;
      probe.semicolonInCode = (settings_.schema == "zheguang_microsoft");

      const zg::KeyDecision decision = zg::decideKey(probe);

      // Capitalized English word mode (Shift+letter while idle in Chinese mode)
      if (decision.action == zg::KeyAction::Compose) {
        char typedLetter = '\0';
        if (tk.sym >= 'A' && tk.sym <= 'Z') {
          typedLetter = static_cast<char>(tk.sym);
        } else if (tk.sym >= 'a' && tk.sym <= 'z') {
          typedLetter = (tk.shift && !tk.capsLock)
                            ? static_cast<char>(tk.sym - 'a' + 'A')
                            : static_cast<char>(tk.sym);
        }
        if (englishWordNow) {
          recordKeySym(tk.sym);
          if (tk.sym == kSymBackSpace) {
            s->englishWord.pop_back();
            s->page = 0;
            s->highlighted = 0;
            bool showPopup = false;
            std::string preedit;
            updateSessionAndPopup(*s, showPopup, preedit);
            resp.eaten = 1;
            fillFlags(showPopup, preedit);
            return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
          }
          if (typedLetter != '\0') {
            if (s->englishWord.size() < zg::EnglishLearned::kMaxLength) {
              s->englishWord.push_back(typedLetter);
            }
            s->demote.onComposingInput();
            s->smartPunct.onComposingInput();
            s->page = 0;
            s->highlighted = 0;
            bool showPopup = false;
            std::string preedit;
            updateSessionAndPopup(*s, showPopup, preedit);
            resp.eaten = 1;
            fillFlags(showPopup, preedit);
            return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
          }
        } else if (input.empty() && s->literals.empty() &&
                   settings_.capitalEnglishCompose &&
                   typedLetter >= 'A' && typedLetter <= 'Z') {
          recordKeySym(tk.sym);
          s->englishWord.assign(1, typedLetter);
          s->directEnglish.reset();
          s->demote.onComposingInput();
          s->smartPunct.onComposingInput();
          s->page = 0;
          s->highlighted = 0;
          bool showPopup = false;
          std::string preedit;
          updateSessionAndPopup(*s, showPopup, preedit);
          resp.eaten = 1;
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
      }

      // Uppercase literal queueing during Chinese composition only;
      // when not composing and capitalEnglishCompose is off (or CapsLock), decideKey forwards directly.
      const bool composingNow = !input.empty() || !s->literals.empty();
      const bool upperLetter =
          (tk.sym >= 'A' && tk.sym <= 'Z') ||
          (tk.shift && !tk.capsLock && tk.sym >= 'a' && tk.sym <= 'z');
      if (decision.action == zg::KeyAction::Compose && upperLetter &&
          composingNow) {
        zg::Literal lit;
        lit.keys = zg::keyCount(input);
        const char ch = (tk.sym >= 'A' && tk.sym <= 'Z')
                            ? static_cast<char>(tk.sym)
                            : static_cast<char>(tk.sym - 'a' + 'A');
        lit.text.assign(1, ch);
        s->demote.onComposingInput();
        s->smartPunct.onComposingInput();
        s->literals.push_back(std::move(lit));
        recordKeySym(tk.sym);
        s->page = 0;
        s->highlighted = 0;
        bool showPopup = false;
        std::string preedit;
        updateSessionAndPopup(*s, showPopup, preedit);
        resp.eaten = 1;
        fillFlags(showPopup, preedit);
        return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
      }

      // LIFO backspace on queued literal
      if (decision.action == zg::KeyAction::Compose && tk.sym == kSymBackSpace &&
          zg::deletesLiteral(input, s->literals)) {
        s->literals.pop_back();
        recordKeySym(tk.sym);
        s->page = 0;
        s->highlighted = 0;
        bool showPopup = false;
        std::string preedit;
        updateSessionAndPopup(*s, showPopup, preedit);
        resp.eaten = 1;
        fillFlags(showPopup, preedit);
        return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
      }

      switch (decision.action) {
        case zg::KeyAction::Ignore:
        case zg::KeyAction::ForwardAscii:
          recordKeySym(tk.sym);
          if (!probe.composing) {
            if (tk.sym == kSymBackSpace) {
              s->demote.onBackspaceChars(1);
              s->smartPunct.onBackspace();
              s->directEnglish.onBackspace();
            } else if (!isModifierVk(tk.vkCode)) {
              s->demote.reset();
              const std::string flushed = s->directEnglish.onKeySym(tk.sym);
              if (!flushed.empty()) {
                zg::EnglishLearned::instance().learn(flushed);
              }
            }
          }
          if (!probe.composing && settings_.fullShape &&
              tk.sym >= 0x20 && tk.sym <= 0x7E) {
            const std::string fw =
                zg::toFullWidth(std::string(1, static_cast<char>(tk.sym)));
            resp.commitTextUTF8 = fw;
            s->smartPunct.onTextCommitted(fw);
            recordCommit(fw, false);
            resp.eaten = 1;
            fillFlags(false, "");
            return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
          }
          if (!probe.composing && tk.sym != kSymBackSpace && !isModifierVk(tk.vkCode)) {
            s->smartPunct.onPassThroughKey(tk.sym);
          }
          resp.eaten = 0;
          fillFlags(hasPopupContent(*s), currentPreedit(*s));
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));

        case zg::KeyAction::Swallow:
          resp.eaten = 1;
          fillFlags(hasPopupContent(*s), currentPreedit(*s));
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));

        case zg::KeyAction::SelectSlot: {
          recordKeySym(tk.sym);
          // Match Linux: when pageSize < 9, digits beyond current page are swallowed rather
          // than secretly selecting an off-page candidate.
          if (decision.slot < pageSize) {
            selectSlot(*s, s->page * pageSize + decision.slot, resp.commitTextUTF8);
          }
          resp.eaten = 1;
          fillFlags(hasPopupContent(*s), currentPreedit(*s));
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }

        case zg::KeyAction::CommitRaw:
          recordKeySym(tk.sym);
          resp.commitTextUTF8 = commitRaw(*s);
          resp.eaten = 1;
          fillFlags(false, "");
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));

        case zg::KeyAction::ClearComposition:
          clearCompositionState(*s);
          popup_->hide();
          resp.eaten = 1;
          fillFlags(false, "");
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));

        case zg::KeyAction::NextPage: {
          ++s->page;
          s->highlighted = 0;
          bool showPopup = false;
          std::string preedit;
          updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
          resp.eaten = 1;
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }

        case zg::KeyAction::PrevPage: {
          --s->page;
          s->highlighted = 0;
          bool showPopup = false;
          std::string preedit;
          updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true);
          resp.eaten = 1;
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }

        case zg::KeyAction::NextCandidate:
        case zg::KeyAction::PrevCandidate: {
          const int prevPage = s->page;
          zg::CandidateCursor cursor{s->page, s->highlighted};
          const int delta =
              (decision.action == zg::KeyAction::NextCandidate) ? 1 : -1;
          bool showPopup = hasPopupContent(*s);
          std::string preedit = currentPreedit(*s);
          if (zg::moveCandidateCursor(cursor, delta, total, pageSize)) {
            s->page = cursor.page;
            s->highlighted = cursor.highlighted;
            updateSessionAndPopup(*s, showPopup, preedit, /*reuseAssembled=*/true,
                                  /*expandLookahead=*/(s->page != prevPage));
          }
          resp.eaten = 1;
          fillFlags(showPopup, preedit);
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }

        case zg::KeyAction::Punctuation:
          recordKeySym(tk.sym);
          handlePunctuation(*s, tk, ev, resp.commitTextUTF8, resp.cursorBackSteps);
          resp.eaten = 1;
          fillFlags(false, "");
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));

        case zg::KeyAction::Compose: {
          recordKeySym(tk.sym);
          if (tk.sym != kSymBackSpace) {
            s->demote.onComposingInput();
            s->smartPunct.onComposingInput();
          }
          const int mask = tk.shift ? 1 : 0;
          if (rime.processKey(s->rimeSession, static_cast<int>(tk.sym), mask)) {
            s->page = 0;
            s->highlighted = 0;
            bool showPopup = false;
            std::string preedit;
            updateSessionAndPopup(*s, showPopup, preedit);
            resp.eaten = 1;
            fillFlags(showPopup, preedit);
          } else {
            // In Chinese mode when not composing, decideKey routes Backspace to Compose;
            // Rime returns false (unhandled), so track the deleted committed char here.
            if (!probe.composing && tk.sym == kSymBackSpace) {
              s->demote.onBackspaceChars(1);
              s->smartPunct.onBackspace();
            }
            resp.eaten = 0;
            fillFlags(hasPopupContent(*s), currentPreedit(*s));
          }
          return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
        }
      }
      return encodeFrame(OP_KEY_EVENT, kFlagNone, s->sessionId, encodeKeyEventResponse(resp));
    }

    default:
      return {};  // Unknown opcode -> close malformed client connection
  }
}

}  // namespace zg::server
