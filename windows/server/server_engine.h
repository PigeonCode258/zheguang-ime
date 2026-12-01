// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Core IME state machine for ZheGuangServer.exe, mirroring linux/src/app/addon.cpp
// with multi-session isolation, hot-reload, idle fuzzy deploy, and M3/M5 seams.

#ifndef ZG_WINDOWS_SERVER_SERVER_ENGINE_H_
#define ZG_WINDOWS_SERVER_SERVER_ENGINE_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "config_watcher.h"
#include "core/fuzzy.h"
#include "core/pipeline.h"
#include "core/settings.h"
#include "core/typing_stats.h"
#include "ipc_protocol.h"
#include "key_translator.h"
#include "popup_presenter.h"
#include "session_manager.h"
#include "sync_bridge.h"
#include "tray_icon.h"

namespace zg::server {

class ServerEngine final : public IPopupActions {
 public:
  ServerEngine();
  ~ServerEngine() override;

  ServerEngine(const ServerEngine&) = delete;
  ServerEngine& operator=(const ServerEngine&) = delete;

  void setPopupPresenter(std::unique_ptr<IPopupPresenter> presenter);
  void setSyncBridge(std::unique_ptr<ISyncBridge> syncBridge);
  void setStatusBarCallbacks(std::function<void(const TrayMenuState&)> onState,
                             std::function<void()> onSkin);
  void setTrayVisibilityCallback(std::function<void(bool)> onTrayVisible);
  void setClientNotifyCallback(
      std::function<void(uint64_t sessionId, uint32_t kind, uint32_t param)> cb);
  void saveSkinKeysFromUi(const std::vector<std::pair<std::string, std::string>>& updates);

  // Must be called once on startup before accepting pipe connections.
  // When deferStartupWork is true, heavy pipeline/Rime startup deploy runs in background
  // so IMK/IPC hosts can enter their runloop immediately without blocking client apps.
  bool initialize(bool deferStartupWork = false);
  void shutdown();

  // Processes a single decoded IPC frame on the UI thread.
  // Returns encoded wire response frame, or empty vector if payload is malformed (close pipe).
  std::vector<uint8_t> handleRequest(uint64_t connectionId,
                                     const zg::ipc::MsgHeader& hdr,
                                     const uint8_t* payload,
                                     size_t payloadLen);

  void onConnectionDisconnected(uint64_t connectionId);
  void onIdleTick();
  void onConfigFileChanged();
  void onSkinSettingChange();
  void onClipboardUpdate() { syncBridge_->onClipboardUpdate(); }
  void switchInputModeFromMenu(bool asciiMode, const std::string& schema);
  void toggleDoublePinyinFromMenu();
  void toggleChinesePunctFromMenu();
  void toggleTraditionalFromMenu();
  void toggleEmojiFromMenu();
  void toggleFullShapeFromMenu();
  void triggerManualDeploy();
  void requestDeploy(bool fullCheck = false, bool resetRuntime = false);
  bool deploySyncNow(bool fullCheck = false, bool resetRuntime = false);

  // IPopupActions (UI thread)
  void selectCandidateFromPopup(uint64_t sessionId, int pageSlot) override;
  void prevPageFromPopup(uint64_t sessionId) override;
  void nextPageFromPopup(uint64_t sessionId) override;
  void toggleAsciiModeFromPopup(uint64_t sessionId) override;

  bool composingAnywhere() const;
  bool isSessionComposing(uint64_t sessionId) const;
  uint64_t deployGeneration() const { return deployGeneration_.load(); }
  bool isDeployRunning() const { return deployRunning_.load(); }
  bool isTraditionalThreadSafe() const { return traditionalAtomic_.load(std::memory_order_relaxed); }
  TrayMenuState trayMenuStateThreadSafe() const;
  bool showTrayIcon() const { return configWatcher_.showTrayIcon(); }
  const zg::Settings& settings() const { return settings_; }
  size_t sessionCount() const { return sessions_.count(); }

 private:
  zg::SchemaPatchResult applySchemaPatchesOnDisk() const;
  void maybeReloadSettings(bool forceContentCheck);
  void applySchema(SessionState& s, bool resetAscii = false);
  bool ensureClientSession(SessionState& s);
  void destroyClientSessionsForDeploy();
  void ensureProbeSession(bool traditional);
  void syncProbeSession(bool traditional);
  void destroyProbeSession();
  zg::Candidates probeCandidates(const std::string& code, bool traditional);
  zg::AssembleOptions assembleOptions(const std::string& input) const;
  bool readsAsPinyin(const std::string& input) const;

  bool useInlinePreedit(const SessionState& s) const {
    return settings_.embedPreedit || s.uiLess;
  }
  bool isVerticalCandidateList() const;
  bool hasPopupContent(const SessionState& s) const;
  std::string composingDisplay(const SessionState& s,
                               const std::string& snapshotPreedit,
                               const std::string& input,
                               bool* selectedOut = nullptr) const;
  void updateSessionAndPopup(SessionState& s, bool& outShowPopup, std::string& outPreedit,
                             bool reuseAssembled = false, bool expandLookahead = true);
  void notifyClient(const SessionState& s, uint32_t kind, uint32_t param);
  void notifyClientPopupFrame(uint64_t sessionId);
  std::string currentPreedit(const SessionState& s) const;
  void publishTrayMenuState();
  std::string rememberedDoubleSchema() const;
  std::string flushCommit(SessionState& s);
  std::string commitFirstCandidate(SessionState& s);
  bool selectSlot(SessionState& s, int slot, std::string& outCommitted);
  bool deleteCandidateSlot(SessionState& s, int localIndex);
  void blockWord(const std::string& word);
  void reviveBlocked(const std::string& text);
  std::string commitRaw(SessionState& s);
  std::string commitComposing(SessionState& s);
  std::string commitPreview(SessionState& s);
  void clearCompositionState(SessionState& s);
  void handlePunctuation(SessionState& s, const TranslatedKey& tk,
                         const zg::ipc::WireKeyEvent& ev,
                         std::string& outCommit, int32_t& outCursorBackSteps);

  void recordKey(const std::string& label, zg::StatsKeyKind kind);
  void recordKeySym(uint32_t sym);
  void recordCommit(const std::string& text, bool asWord);
  void flushStats();

  void launchBackgroundDeploy(bool fullCheck, bool resetRuntime = false);
  void joinDeployThread();
  void adoptWarmedProbeSession();
  static void warmRimeSession(int64_t session);

  static int64_t steadyNowMs();
  void updateDoublePinyinFlag();
  bool hasFocusedSession() const;

  std::unique_ptr<IPopupPresenter> popup_;
  std::unique_ptr<ISyncBridge> syncBridge_;
  ConfigWatcher configWatcher_;
  zg::Settings settings_;
  zg::TypingStatsSession statsSession_;
  SessionManager sessions_;

  bool initialized_ = false;
  bool doublePinyinSchema_ = false;
  bool menuAsciiMode_ = false;
  bool lastPublishedImeActive_ = false;
  uint64_t activeSessionId_ = 0;

  int64_t probeSession_ = 0;
  bool probeTraditional_ = false;
  uint64_t probeDeployGen_ = 0;
  std::unordered_map<std::string, zg::Candidates> probeCache_;

  int64_t lastActivityMs_ = 0;
  int64_t lastSettingsPollMs_ = 0;
  int64_t lastTableCheckMs_ = 0;
  int64_t lastTablesMs_ = 0;
  bool deployWanted_ = false;
  bool deployFullCheck_ = false;
  bool deployResetRuntime_ = false;
  int commitsSinceGrammarTrim_ = 0;
  bool idleGrammarTrimmed_ = false;
  std::atomic<bool> deployRunning_{false};
  std::atomic<uint64_t> deployGeneration_{0};
  std::atomic<int64_t> warmedProbeSession_{0};
  std::atomic<bool> warmedProbeTrad_{false};
  std::atomic<bool> traditionalAtomic_{false};
  mutable std::mutex trayStateMutex_;
  TrayMenuState trayState_;
  std::function<void(const TrayMenuState&)> statusBarStateCb_;
  std::function<void()> statusBarSkinCb_;
  std::function<void(bool)> trayVisibilityCb_;
  std::function<void(uint64_t sessionId, uint32_t kind, uint32_t param)> clientNotifyCb_;
  uint64_t configGeneration_ = 0;
  std::thread deployThread_;
};

}  // namespace zg::server

#endif  // ZG_WINDOWS_SERVER_SERVER_ENGINE_H_
