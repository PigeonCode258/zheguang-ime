// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later
//
// M3 Direct2D/DirectWrite popup UI extension seam.

#ifndef ZG_WINDOWS_SERVER_POPUP_PRESENTER_H_
#define ZG_WINDOWS_SERVER_POPUP_PRESENTER_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ipc_protocol.h"

namespace zg::server {

struct PopupCandidateView {
  std::string text;
  std::string comment;
  bool rare = false;
};

struct PopupState {
  bool visible = false;
  bool externalPresent = false;
  uint64_t sessionId = 0;
  ipc::WireRect caretRect{};
  std::string preedit;
  uint32_t preeditCaretBytes = 0;
  std::vector<PopupCandidateView> candidates;
  int highlightedIndex = 0;
  int page = 0;
  int totalPages = 0;
  bool hasPrevPage = false;
  bool hasNextPage = false;
  bool asciiMode = false;
  bool traditional = false;
  bool showPinyin = false;
};

class IPopupActions {
 public:
  virtual ~IPopupActions() = default;
  virtual void selectCandidateFromPopup(uint64_t sessionId, int pageSlot) = 0;
  virtual void prevPageFromPopup(uint64_t sessionId) = 0;
  virtual void nextPageFromPopup(uint64_t sessionId) = 0;
  virtual void toggleAsciiModeFromPopup(uint64_t sessionId) = 0;
};

class IPopupPresenter {
 public:
  virtual ~IPopupPresenter() = default;
  virtual void update(const PopupState& state) = 0;
  virtual void hide() = 0;
  virtual void onSkinSettingsChanged() = 0;
  virtual bool effectiveVerticalLayout(bool configuredVertical) const {
    return configuredVertical;
  }
  virtual void warmupForCaret(const ipc::WireRect& /*caret*/) {}
  virtual bool snapshotFrame(uint64_t /*sessionId*/,
                             uint64_t /*lastRevision*/,
                             ipc::PopupFrameResponse& out) {
    out = {};
    return true;
  }
  virtual bool handleExternalMouse(uint64_t /*sessionId*/, const ipc::PopupMouseRequest& /*req*/) {
    return false;
  }
  virtual void setExternalFrameReadyCallback(std::function<void(uint64_t)> /*cb*/) {}
};

class NullPopupPresenter final : public IPopupPresenter {
 public:
  void update(const PopupState&) override {}
  void hide() override {}
  void onSkinSettingsChanged() override {}
};

}  // namespace zg::server

#endif  // ZG_WINDOWS_SERVER_POPUP_PRESENTER_H_
