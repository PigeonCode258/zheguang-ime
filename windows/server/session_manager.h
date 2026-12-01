// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Per-client session registry with monotonic non-colliding IDs and connection cleanup.

#ifndef ZG_WINDOWS_SERVER_SESSION_MANAGER_H_
#define ZG_WINDOWS_SERVER_SESSION_MANAGER_H_

#include <chrono>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/backspace_demote.h"
#include "core/english_learned.h"
#include "core/literals.h"
#include "core/punctuation.h"
#include "core/types.h"
#include "ipc_protocol.h"

namespace zg::server {

struct SessionState {
  uint64_t sessionId = 0;
  uint64_t connectionId = 0;
  uint32_t pid = 0;
  uint16_t arch = 64;
  bool uiLess = false;
  bool clientPopup = false;
  uint64_t clientNotifyHwnd = 0;
  uint32_t clientNotifyMsg = 0;
  zg::ipc::WireRect caretRect{};
  bool focused = true;

  int64_t rimeSession = 0;
  zg::Candidates assembled;
  int page = 0;
  int highlighted = 0;
  int fetchLimit = 0;
  std::string spelledInput;
  std::string pickedText;
  std::string pickedPinyin;
  std::vector<zg::Literal> literals;
  std::string englishWord;
  zg::BackspaceDemoteTracker demote;
  zg::SmartPunctTracker smartPunct;
  zg::DirectEnglishTracker directEnglish;

  uint16_t tapModVk = 0;
  std::chrono::steady_clock::time_point tapModPressedAt{};
  uint64_t appliedDeployGen = 0;
  uint64_t appliedConfigGen = 0;
  std::string appliedSchema;
  bool savedAsciiMode = false;
  bool savedTraditional = false;
  bool closeDoubleQuote = false;
  bool closeSingleQuote = false;

  std::deque<std::string> pendingCommits;
};

class SessionManager {
 public:
  SessionState& createSession(uint64_t connectionId, const zg::ipc::HelloRequest& req);
  SessionState* find(uint64_t sessionId);
  const SessionState* find(uint64_t sessionId) const;
  bool remove(uint64_t sessionId);

  std::vector<uint64_t> sessionsForConnection(uint64_t connectionId) const;

  template <typename Fn>
  void forEach(Fn&& fn) {
    for (auto& kv : sessions_) {
      fn(kv.second);
    }
  }

  template <typename Fn>
  void forEachConst(Fn&& fn) const {
    for (const auto& kv : sessions_) {
      fn(kv.second);
    }
  }

  size_t count() const { return sessions_.size(); }

 private:
  uint64_t nextSessionId_ = 1;
  std::unordered_map<uint64_t, SessionState> sessions_;
};

}  // namespace zg::server

#endif  // ZG_WINDOWS_SERVER_SESSION_MANAGER_H_
