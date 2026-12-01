// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

// fcitx5 输入法插件：把按键喂给 librime，再把候选交给 fcitx5 的候选栏。
#include <fcitx/action.h>
#include <fcitx/addonfactory.h>
#include <fcitx/addoninstance.h>
#include <fcitx/addonmanager.h>
#if __has_include(<fcitx/candidateaction.h>)
#include <fcitx/candidateaction.h>
#define ZG_HAS_FCITX_CANDIDATE_ACTION 1
#else
#define ZG_HAS_FCITX_CANDIDATE_ACTION 0
#endif
#include <fcitx/candidatelist.h>
#include <fcitx/event.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextproperty.h>
#include <fcitx/inputmethodentry.h>
#include <fcitx/inputmethodengine.h>
#include <fcitx/inputpanel.h>
#include <fcitx/instance.h>
#include <fcitx/menu.h>
#include <fcitx/statusarea.h>
#include <fcitx/text.h>
#include <fcitx/userinterfacemanager.h>
#include <fcitx-config/configuration.h>
#include <fcitx-config/rawconfig.h>
#include <fcitx-module/clipboard/clipboard_public.h>
#include <fcitx-utils/event.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/keysym.h>
#include <fcitx-utils/log.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "app/zheguang_config.h"
#include "core/auto_sync.h"
#include "core/backspace_demote.h"
#include "core/correction.h"
#include "core/english_learned.h"
#include "core/fuzzy.h"
#include "core/grammar_model.h"
#include "core/han_variant.h"
#include "core/keys.h"
#include "core/mixed.h"
#include "core/paths.h"
#include "core/pipeline.h"
#include "core/punctuation.h"
#include "core/settings.h"
#include "core/shape.h"
#include "core/shortcut.h"
#include "core/syllable.h"
#include "core/literals.h"
#include "core/text.h"
#include "core/typing_stats.h"
#include "core/user_words.h"
#include "engine/rime_engine.h"

namespace {

template <typename Panel>
bool panelHasOverlayMessage(const Panel &panel) {
  if constexpr (requires(const Panel &p) { p.overlayMessage(); }) {
    return !panel.overlayMessage().empty();
  } else {
    return false;
  }
}

template <typename List>
void setCandidateCursor(List *list, int index) {
  if constexpr (requires(List *l, int idx) { l->setCursorIndex(idx); }) {
    list->setCursorIndex(index);
  }
}

using namespace fcitx;
using zg::ZheGuangConfig;

constexpr int kSelectorBase = 1;

/** 自动同步的空闲检查间隔。 */
constexpr uint64_t kAutoSyncTickUsec = 15ULL * 1000 * 1000;

/** 重新部署要等的空闲时长，免得部署期间按键被 g_mutex 挡住。 */
constexpr int64_t kDeployIdleMs = 15 * 1000;

/** 大型外置语言模型的按需内存裁剪参数（与 Android / Windows 对齐）。 */
constexpr int kGrammarTrimEveryCommits = 12;
constexpr int kGrammarSoftCapMb = 64;
constexpr int64_t kGrammarIdleTrimMs = 15 * 1000;

/** 一次自动同步最多算它跑多久，超了就当进程没了。 */
constexpr int64_t kAutoSyncMaxRunMs = 10 * 60 * 1000;

/** 剪贴板内存检查间隔与后台监听进程重启冷却。 */
constexpr uint64_t kClipboardTickUsec = 500ULL * 1000;
constexpr int64_t kClipboardRestartCooldownMs = 3 * 1000;
constexpr size_t kInlinePushMaxBytes = 45 * 1024;

std::string encodeBase64(const std::string &input) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((input.size() + 2) / 3) * 4);
  const auto *bytes = reinterpret_cast<const unsigned char *>(input.data());
  size_t i = 0;
  while (i + 3 <= input.size()) {
    const uint32_t v = (uint32_t(bytes[i]) << 16) | (uint32_t(bytes[i + 1]) << 8) |
                       uint32_t(bytes[i + 2]);
    out.push_back(kTable[(v >> 18) & 0x3F]);
    out.push_back(kTable[(v >> 12) & 0x3F]);
    out.push_back(kTable[(v >> 6) & 0x3F]);
    out.push_back(kTable[v & 0x3F]);
    i += 3;
  }
  const size_t rem = input.size() - i;
  if (rem == 1) {
    const uint32_t v = uint32_t(bytes[i]) << 16;
    out.push_back(kTable[(v >> 18) & 0x3F]);
    out.push_back(kTable[(v >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const uint32_t v = (uint32_t(bytes[i]) << 16) | (uint32_t(bytes[i + 1]) << 8);
    out.push_back(kTable[(v >> 18) & 0x3F]);
    out.push_back(kTable[(v >> 12) & 0x3F]);
    out.push_back(kTable[(v >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

/**
 * 注入候选（rime 候选里没有的那条）上屏时的文本。
 *
 * 部分选字时已选的字只在 preedit 里，攒下的原文也不在 rime 那边，三者要拼起来。
 */
std::string injectedText(int64_t session, const std::string &word,
                         const std::vector<zg::Literal> &literals) {
  std::string text;
  const zg::RimeSnapshot snapshot = zg::RimeEngine::instance().snapshot(session, 0);
  for (const std::string &ch : zg::utf8Split(snapshot.preedit)) {
    if (zg::isHan(zg::utf8Codepoint(ch))) {
      text += ch;
    }
  }
  return text + word + zg::literalsText(literals);
}

bool isLatinKey(uint32_t sym) {
  return (sym >= 'a' && sym <= 'z') || (sym >= 'A' && sym <= 'Z');
}

bool isPunctKey(uint32_t sym);

/** 把 fcitx5 的键符归到按键分派认的几类。 */
zg::KeyKind keyKindOf(uint32_t sym) {
  if (isLatinKey(sym)) {
    return zg::KeyKind::Letter;
  }
  if (sym >= '0' && sym <= '9') {
    return zg::KeyKind::Digit;
  }
  switch (sym) {
    case FcitxKey_space:
      return zg::KeyKind::Space;
    case FcitxKey_Return:
    case FcitxKey_KP_Enter:
      return zg::KeyKind::Enter;
    case FcitxKey_BackSpace:
      return zg::KeyKind::Backspace;
    case FcitxKey_Escape:
      return zg::KeyKind::Escape;
    case FcitxKey_Tab:
    case FcitxKey_ISO_Left_Tab:
      return zg::KeyKind::Tab;
    case FcitxKey_Left:
    case FcitxKey_KP_Left:
      return zg::KeyKind::Left;
    case FcitxKey_Right:
    case FcitxKey_KP_Right:
      return zg::KeyKind::Right;
    case FcitxKey_Up:
    case FcitxKey_KP_Up:
      return zg::KeyKind::Up;
    case FcitxKey_Down:
    case FcitxKey_KP_Down:
      return zg::KeyKind::Down;
    default:
      return isPunctKey(sym) ? zg::KeyKind::Punctuation : zg::KeyKind::None;
  }
}

bool isPunctKey(uint32_t sym) {
  switch (sym) {
    case ',':
    case '.':
    case '?':
    case '!':
    case ':':
    case ';':
    case '\'':
    case '"':
    case '(':
    case ')':
    case '[':
    case ']':
    case '<':
    case '>':
    case '{':
    case '}':
    case '/':
    case '\\':
    case '|':
    case '`':
    case '~':
    case '@':
    case '#':
    case '$':
    case '%':
    case '^':
    case '&':
    case '*':
    case '-':
    case '_':
    case '+':
    case '=':
      return true;
    default:
      return false;
  }
}

/** 每个输入上下文一份会话与候选状态。 */
class ZheGuangState : public InputContextProperty {
 public:
  ~ZheGuangState() override {
    if (session != 0) {
      zg::RimeEngine::instance().destroySession(session);
    }
  }

  int64_t session = 0;
  zg::Candidates assembled;
  int page = 0;
  int highlighted = 0;
  int fetchLimit = 0;
  std::string spelledInput;
  // 部分选字攒下的文字与拼音，整串选完时合成一条学习词
  std::string pickedText;
  std::string pickedPinyin;
  // 组字里打进的大写字母：rime 的 speller 只认小写，先攒着，上屏时跟着一起出去
  std::vector<zg::Literal> literals;
  // 首字母大写触发的英文单词组字缓冲（非空即处于英文单词模式，不经过 rime）
  std::string englishWord;
  // 关掉成对补全时，中英文引号按开关交替出左右半边
  bool closeDoubleQuote = false;
  bool closeSingleQuote = false;
  // 退格后临时把上次选过的首位候选词往后挪 1 位
  zg::BackspaceDemoteTracker demote;
  // 标点前文英数检测与退格恢复（www. / 11.23 自动半角，退格后恢复中文）
  zg::SmartPunctTracker smartPunct;
  // 追踪直通英文字符流（英文模式、中文模式下 Shift 首字母）用于纯英文学习
  zg::DirectEnglishTracker directEnglish;
  // 组字+标点同键落词时捕获刚上屏的片段，避免异步 surroundingText 滞后
  std::string lastCommittedChunk;
  // 按会话追踪部署代次与配置代次，确保多窗口都能及时同步方案
  uint64_t appliedDeployGen = 0;
  uint64_t appliedConfigGen = 0;
};

bool isKnownSchema(const std::string &id) {
  return id == "zheguang_pinyin" || id == "zheguang_flypy" ||
         id == "zheguang_ziranma" || id == "zheguang_microsoft";
}

void logDiag(const std::string &msg) {
  const std::string path = zg::homeDir() + "/addon.log";
  struct stat info {};
  if (::stat(path.c_str(), &info) == 0 && info.st_size > 256 * 1024) {
    ::rename(path.c_str(), (path + ".old").c_str());
  }
  const std::time_t now = std::time(nullptr);
  struct tm local {};
  ::localtime_r(&now, &local);
  char stamp[32]{};
  std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
  std::ofstream out(path, std::ios::app);
  if (out) {
    out << "[" << stamp << "] " << msg << "\n";
  }
}

/** 纯修饰键（本身不改文档也不挪光标）。 */
bool isModifierKey(uint32_t sym) {
  switch (sym) {
    case FcitxKey_Shift_L:
    case FcitxKey_Shift_R:
    case FcitxKey_Control_L:
    case FcitxKey_Control_R:
    case FcitxKey_Alt_L:
    case FcitxKey_Alt_R:
    case FcitxKey_Meta_L:
    case FcitxKey_Meta_R:
    case FcitxKey_Super_L:
    case FcitxKey_Super_R:
    case FcitxKey_Hyper_L:
    case FcitxKey_Hyper_R:
    case FcitxKey_Caps_Lock:
    case FcitxKey_Num_Lock:
    case FcitxKey_Scroll_Lock:
    case FcitxKey_ISO_Level3_Shift:
      return true;
    default:
      return false;
  }
}

/** 组字里的原文是否全部落在末尾；若夹在词中间把 splitWord 设为 true。 */
std::string tailLiteralsOf(const std::string &input,
                           const std::vector<zg::Literal> &literals,
                           bool *splitWord) {
  *splitWord = false;
  if (literals.empty()) {
    return {};
  }
  const int totalKeys = zg::keyCount(input);
  for (const auto &lit : literals) {
    if (lit.keys < totalKeys) {
      *splitWord = true;
      return {};
    }
  }
  return zg::literalsText(literals);
}

/** 词面全是汉字。 */
bool isHanWord(const std::string &word) {
  return !word.empty() &&
         zg::hanCount(word) == static_cast<int>(zg::utf8Length(word));
}

/** 从 rime 候选注释里取出拼音；纠错注释「纠:…」或非拼音注释返回空串。 */
std::string pinyinOfComment(const std::string &comment) {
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

/** 把一段已选文字与拼音追加到部分选字状态。 */
void appendPicked(ZheGuangState *state, const std::string &word,
                  const std::string &pinyin) {
  if (!isHanWord(word) || pinyin.empty()) {
    return;
  }
  state->pickedText += word;
  if (!state->pickedPinyin.empty()) {
    state->pickedPinyin.push_back(' ');
  }
  state->pickedPinyin += pinyin;
}

void clearPicked(ZheGuangState *state) {
  state->pickedText.clear();
  state->pickedPinyin.clear();
}

constexpr int kCandidateActionDelete = 1;

bool isDeletableWord(const std::string &simplified) {
  return zg::utf8Length(simplified) >= 2 && zg::hanCount(simplified) > 0;
}

struct CandidateDeleteKind {
  bool actionable = false;
  bool isUserWord = false;
  bool isEnglishLearned = false;
  bool blockable = false;
  std::string target;
};

CandidateDeleteKind classifyCandidateForDelete(const std::string &word) {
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

class ZheGuangCandidateWord : public CandidateWord {
 public:
  ZheGuangCandidateWord(Text text, const Text &comment, std::string rawWord,
                        int rimeIndex,
                        std::function<void(InputContext *)> onSelect)
      : CandidateWord(std::move(text)),
        rawWord_(std::move(rawWord)),
        rimeIndex_(rimeIndex),
        onSelect_(std::move(onSelect)) {
    if (!comment.empty()) {
      applyComment(comment);
    }
  }

  template <typename Self = ZheGuangCandidateWord>
  void applyComment(const Text &comment) {
    Self *self = this;
    if constexpr (requires(Self *s, const Text &c) { s->setComment(c); }) {
      self->setComment(comment);
    }
  }

  void select(InputContext *inputContext) const override {
    onSelect_(inputContext);
  }

  const std::string &rawWord() const { return rawWord_; }
  int rimeIndex() const { return rimeIndex_; }

 private:
  std::string rawWord_;
  int rimeIndex_ = -1;
  std::function<void(InputContext *)> onSelect_;
};

class VerticalSpacerCandidateWord final : public CandidateWord {
 public:
  VerticalSpacerCandidateWord() : CandidateWord(Text("\xe3\x80\x80")) {
    setCustomLabel(Text());
  }
  void select(InputContext *) const override {}
};

#if ZG_HAS_FCITX_CANDIDATE_ACTION
class ZheGuangCandidateActions : public ActionableCandidateList {
 public:
  explicit ZheGuangCandidateActions(
      std::function<void(const std::string &, int, int)> onTrigger)
      : onTrigger_(std::move(onTrigger)) {}

  bool hasAction(const CandidateWord &candidate) const override {
    const auto *zgWord = dynamic_cast<const ZheGuangCandidateWord *>(&candidate);
    if (zgWord == nullptr) {
      return false;
    }
    return classifyCandidateForDelete(zgWord->rawWord()).actionable;
  }

  std::vector<CandidateAction> candidateActions(
      const CandidateWord &candidate) const override {
    const auto *zgWord = dynamic_cast<const ZheGuangCandidateWord *>(&candidate);
    if (zgWord == nullptr) {
      return {};
    }
    const CandidateDeleteKind kind =
        classifyCandidateForDelete(zgWord->rawWord());
    if (!kind.actionable) {
      return {};
    }
    CandidateAction action;
    action.setId(kCandidateActionDelete);
    if (kind.isEnglishLearned) {
      action.setText("删除学过的英文词");
    } else if (kind.isUserWord) {
      action.setText(kind.blockable ? "删除自造词" : "忘记学到的字");
    } else {
      action.setText("删除候选词");
    }
    return {action};
  }

  void triggerAction(const CandidateWord &candidate, int id) override {
    const auto *zgWord = dynamic_cast<const ZheGuangCandidateWord *>(&candidate);
    if (zgWord == nullptr || !onTrigger_) {
      return;
    }
    onTrigger_(zgWord->rawWord(), zgWord->rimeIndex(), id);
  }

 private:
  std::function<void(const std::string &, int, int)> onTrigger_;
};
#endif

/** 状态栏菜单项：动态计算当前标题与勾选状态，点击时执行回调。 */
class ZheGuangAction : public Action {
 public:
  ZheGuangAction(std::function<std::string(InputContext *)> shortTextFn,
                 std::function<void(InputContext *)> activateFn,
                 std::function<bool(InputContext *)> checkedFn = nullptr)
      : shortTextFn_(std::move(shortTextFn)),
        activateFn_(std::move(activateFn)),
        checkedFn_(std::move(checkedFn)) {
    setCheckable(static_cast<bool>(checkedFn_));
  }

  std::string shortText(InputContext *ic) const override {
    return shortTextFn_ ? shortTextFn_(ic) : std::string();
  }

  std::string icon(InputContext *) const override { return {}; }

  void activate(InputContext *ic) override {
    if (activateFn_) {
      activateFn_(ic);
    }
  }

  bool isChecked(InputContext *ic) const override {
    return checkedFn_ ? checkedFn_(ic) : false;
  }

 private:
  std::function<std::string(InputContext *)> shortTextFn_;
  std::function<void(InputContext *)> activateFn_;
  std::function<bool(InputContext *)> checkedFn_;
};

class ZheGuangEngine : public InputMethodEngineV2 {
 public:
  explicit ZheGuangEngine(Instance *instance) : instance_(instance) {
    stateFactory_ = std::make_unique<FactoryFor<ZheGuangState>>(
        [](InputContext &) { return new ZheGuangState; });
    instance_->inputContextManager().registerProperty("zheguangState",
                                                      stateFactory_.get());
    reloadSettings("startup");
    // 在首次部署前先把模糊音与语言模型补丁铺好，确保启动即按最新配置生效
    const zg::SchemaPatchResult startupPatches = applySchemaPatchesOnDisk();
    ready_ = bootstrap(startupPatches.anyChanged || startupPatches.anyDeleted);
    logDiag("startup schema=" + settings_.schema +
            " grammar=" + settings_.grammarModel +
            " external_gram=" + (engine().externalGrammarActive() ? "1" : "0") +
            " ready=" + (ready_ ? "1" : "0"));
    initStatusActions();
    // fcitx5 启动后可能落在英文键盘上：第一次出现输入框时兜底切一次，
    // 只切这一次，之后用户自己选什么就是什么
    watchHandler_ = instance_->watchEvent(
        EventType::InputContextFocusIn, EventWatcherPhase::Default,
        [this](Event &event) {
          if (autoSwitched_) {
            return;
          }
          auto &icEvent = static_cast<InputContextEvent &>(event);
          auto *ic = icEvent.inputContext();
          if (ic == nullptr) {
            return;
          }
          const auto *entry = instance_->inputMethodEntry(ic);
          // name() 是本地化显示名，比较要用 uniqueName()
          const std::string unique =
              entry == nullptr ? std::string() : entry->uniqueName();
          if (unique.empty() || unique == "keyboard-us") {
            autoSwitched_ = true;
            instance_->setCurrentInputMethod(ic, "zheguang", false);
            FCITX_INFO() << "晢珖：输入框首次聚焦，已切换为晢珖";
          }
        });
    uiWatchHandler_ = instance_->watchEvent(
        EventType::InputContextUpdateUI, EventWatcherPhase::PreInputMethod,
        [this](Event &event) {
          if (!linuxSkinEnabled() || switchingClassicUiTheme_) {
            return;
          }
          auto &uiEvent = static_cast<InputContextUpdateUIEvent &>(event);
          if (uiEvent.component() != UserInterfaceComponent::InputPanel) {
            return;
          }
          auto *ic = uiEvent.inputContext();
          if (ic == nullptr) {
            return;
          }
          const auto &panel = ic->inputPanel();
          const auto cands = panel.candidateList();
          const bool hasCands = cands && cands->size() > 0;
          const bool hasPreedit = !panel.preedit().empty();
          const bool hasOverlay = panelHasOverlayMessage(panel);
          const bool hasAux = !panel.auxUp().empty() || !panel.auxDown().empty();
          // 注意：fcitx::InputPanel::empty() 不检查 overlayMessage_，不可用它短路！
          if (!hasPreedit && !hasCands && !hasOverlay && !hasAux) {
            syncClassicUiTheme(ClassicUiVariant::Primary);
            return;
          }
          if (!hasPreedit && !hasCands && (hasOverlay || hasAux)) {
            syncClassicUiTheme(ClassicUiVariant::Toast);
            return;
          }
          bool hasMultilineText =
              panel.auxUp().toString().find('\n') != std::string::npos ||
              panel.preedit().toString().find('\n') != std::string::npos;
          if (!hasMultilineText && hasCands) {
            for (int i = 0; i < cands->size(); ++i) {
              if (cands->candidate(i).text().toString().find('\n') !=
                  std::string::npos) {
                hasMultilineText = true;
                break;
              }
            }
          }
          const bool userVertical =
              settings_.extraValue("skin_orientation") == "vertical";
          const bool wantVertical =
              !userVertical &&
              ((hasCands && cands->size() >= 2 &&
                cands->layoutHint() == CandidateLayoutHint::Vertical) ||
               hasMultilineText);
          const ClassicUiVariant targetVariant =
              wantVertical ? ClassicUiVariant::Vertical
                           : ClassicUiVariant::Primary;
          syncClassicUiTheme(targetVariant);

          const SkinThemeHints hints = activeSkinHints(activeClassicUiVariant_);
          if (activeClassicUiVariant_ != ClassicUiVariant::Toast &&
              hints.isImageSkin && !panel.auxUp().empty()) {
            const auto &auxUp = panel.auxUp();
            bool needsHighlight = false;
            for (int i = 0; i < static_cast<int>(auxUp.size()); ++i) {
              if (!auxUp.formatAt(i).test(TextFormatFlag::HighLight)) {
                needsHighlight = true;
                break;
              }
            }
            const std::string auxStr = auxUp.toString();
            const std::string paddedAux =
                (!hasPreedit && hints.minContentEm > 0)
                    ? padToMinEm(auxStr, hints.minContentEm)
                    : auxStr;
            const bool needsPad = paddedAux.size() > auxStr.size();
            if (needsHighlight || needsPad) {
              Text highlighted;
              for (int i = 0; i < static_cast<int>(auxUp.size()); ++i) {
                highlighted.append(auxUp.stringAt(i),
                                   auxUp.formatAt(i) |
                                       TextFormatFlag::HighLight);
              }
              if (needsPad) {
                highlighted.append(paddedAux.substr(auxStr.size()),
                                   TextFormatFlag::HighLight);
              }
              ic->inputPanel().setAuxUp(highlighted);
            }
          }

          if ((activeClassicUiVariant_ == ClassicUiVariant::Vertical ||
               (activeClassicUiVariant_ == ClassicUiVariant::Primary &&
                userVertical)) &&
              hints.minRows > 0 && hasCands) {
            const int headerRows =
                (hasPreedit || !panel.auxUp().empty()) ? 1 : 0;
            const int auxDownRows = !panel.auxDown().empty() ? 1 : 0;
            const int currentRows = headerRows + auxDownRows + cands->size();
            if (currentRows < hints.minRows) {
              auto *modifiable = cands->toModifiable();
              auto *pageable = cands->toPageable();
              if (modifiable != nullptr &&
                  (pageable == nullptr || !pageable->hasNext()) &&
                  modifiable->totalSize() == cands->size()) {
                int deficit = hints.minRows - currentRows;
                const int maxToAdd = std::max(0, 5 - cands->size());
                deficit = std::min(deficit, maxToAdd);
                for (int i = 0; i < deficit; ++i) {
                  modifiable->append<VerticalSpacerCandidateWord>();
                }
              }
            }
          }
        });
    startAutoSyncTimer();
    startClipboardTimer();
  }

  const Configuration *getConfig() const override {
    // 配置页里只有「打开晢珖设置」一个入口，真正的设置都在独立的设置应用里
    return &config_;
  }

  void setConfig(const RawConfig &raw) override {
    auto section = raw.get("ZheGuangConfig");
    if (section) {
      config_.load(*section, true);
    } else {
      config_.load(raw, true);
    }
    applyConfig();
  }

  void reloadConfig() override { reloadSettings("reloadConfig"); }

  ~ZheGuangEngine() override {
    if (activeClassicUiVariant_ != ClassicUiVariant::Primary) {
      syncClassicUiTheme(ClassicUiVariant::Primary);
    }
    joinDeployThread();
    stopClipboardWatcher();
    stopAutoSync();
    flushStats();
  }

  void keyEvent(const InputMethodEntry &entry, KeyEvent &event) override;

  void activate(const InputMethodEntry &entry,
                InputContextEvent &event) override {
    // 每次切到晢珖检查一次配置变化，命令行改完不用重启 fcitx5
    maybeReloadSettings();
    noteActivity();
    auto *ic = event.inputContext();
    auto *state = ic->propertyFor(stateFactory_.get());
    if (ensureSession(state)) {
      syncSessionSchema(state, "activate");
    }
    auto &statusArea = ic->statusArea();
    statusArea.addAction(StatusGroup::InputMethod, modeAction_.get());
    statusArea.addAction(StatusGroup::InputMethod, punctAction_.get());
    statusArea.addAction(StatusGroup::InputMethod, traditionalAction_.get());
    statusArea.addAction(StatusGroup::InputMethod, emojiAction_.get());
    statusArea.addAction(StatusGroup::InputMethod, fullShapeAction_.get());
    updateStatusArea(ic);
    FCITX_UNUSED(entry);
  }

  void reset(const InputMethodEntry &entry,
             InputContextEvent &event) override {
    tapModSym_ = 0;
    auto *state = event.inputContext()->propertyFor(stateFactory_.get());
    if (state->session) {
      engine().clearComposition(state->session);
    }
    state->assembled.clear();
    state->page = 0;
    state->highlighted = 0;
    state->fetchLimit = 0;
    state->literals.clear();
    state->englishWord.clear();
    state->spelledInput.clear();
    state->demote.reset();
    state->smartPunct.reset();
    state->directEnglish.reset();
    state->lastCommittedChunk.clear();
    clearPicked(state);
    event.inputContext()->inputPanel().reset();
    event.inputContext()->updatePreedit();
    event.inputContext()->updateUserInterface(UserInterfaceComponent::InputPanel);
    flushStats();
    FCITX_UNUSED(entry);
  }

  void deactivate(const InputMethodEntry &entry,
                  InputContextEvent &event) override {
    maybeReloadSettings();
    auto *ic = event.inputContext();
    if (ic != nullptr) {
      bool shouldCommit = true;
      if (event.type() == EventType::InputContextSwitchInputMethod) {
        const auto &switchEvent =
            static_cast<const InputContextSwitchInputMethodEvent &>(event);
        if (switchEvent.reason() ==
            InputMethodSwitchedReason::CapabilityChanged) {
          shouldCommit = false;
        }
      }
      auto *state = ic->propertyFor(stateFactory_.get());
      const bool hasInput =
          state->session != 0 && !engine().input(state->session).empty();
      const bool composing =
          !state->englishWord.empty() || hasInput || !state->literals.empty();
      if (shouldCommit && composing) {
        if (settings_.switchBehavior == "commit_raw") {
          commitRaw(ic, state);
        } else if (settings_.switchBehavior == "commit_composing") {
          commitComposing(ic, state);
        } else if (settings_.switchBehavior == "commit_preview") {
          commitPreview(ic, state);
        }
      }
    }
    reset(entry, event);
    flushStats();
  }

  std::string subMode(const InputMethodEntry &entry,
                      InputContext &inputContext) override {
    FCITX_UNUSED(entry);
    auto *state = inputContext.propertyFor(stateFactory_.get());
    if (!state->session) {
      return {};
    }
    if (engine().getOption(state->session, "ascii_mode")) {
      return "英文";
    }
    if (engine().getOption(state->session, "traditional")) {
      return "繁体中文";
    }
    return "简体中文";
  }

  std::string subModeLabelImpl(const InputMethodEntry &entry,
                               InputContext &inputContext) override {
    FCITX_UNUSED(entry);
    auto *state = inputContext.propertyFor(stateFactory_.get());
    if (!state->session) {
      return {};
    }
    if (engine().getOption(state->session, "ascii_mode")) {
      return "英";
    }
    if (engine().getOption(state->session, "traditional")) {
      return "繁";
    }
    return "中";
  }

 private:
  zg::RimeEngine &engine() { return zg::RimeEngine::instance(); }

  /** 首次加载时初始化 librime 并部署，之后只读现成产物。 */
  bool bootstrap(bool forceFullDeploy = false) {
    if (!engine().initialize(zg::sharedDir(), zg::userDir())) {
      FCITX_ERROR() << "晢珖：librime 初始化失败 " << engine().failure();
      return false;
    }
    if (!engine().deploy(forceFullDeploy)) {
      FCITX_WARN() << "晢珖：rime 部署未完成（可稍后手动 deploy）"
                   << engine().failure();
    }
    zg::preparePipeline(zg::dataDir(), zg::sharedDir());
    zg::UserWords::instance().prepareIndex(settings_.schema);
    SchemaDoublePinyin();
    return true;
  }

  /** 从 ~/.config/zheguang/settings.conf 读开关；遇到正在写入的空文件时保留当前有效配置。 */
  bool reloadSettings(const char *reason) {
    const std::string path = zg::settingsFilePath();
    struct stat info {};
    const bool exists = (::stat(path.c_str(), &info) == 0);
    if (exists) {
      const std::string raw = zg::readFile(path);
      if (raw.empty()) {
        if (hasLoadedSettings_) {
          logDiag(std::string("reloadSettings(") + reason +
                  "): skipped empty settings.conf, keeping schema=" +
                  settings_.schema);
          return false;
        }
      }
    }
    zg::Settings loaded = zg::Settings::load();
    if (hasLoadedSettings_ && !isKnownSchema(loaded.schema) &&
        isKnownSchema(settings_.schema)) {
      logDiag(std::string("reloadSettings(") + reason +
              "): ignored invalid schema='" + loaded.schema +
              "', keeping schema=" + settings_.schema);
      loaded.schema = settings_.schema;
    }
    if (hasLoadedSettings_ && loaded.schema != settings_.schema) {
      logDiag(std::string("reloadSettings(") + reason + "): schema " +
              settings_.schema + " -> " + loaded.schema);
    }
    settings_ = std::move(loaded);
    hasLoadedSettings_ = true;
    if (exists) {
      settingsStamp_ = info.st_mtim;
    }
    ++configGeneration_;
    primaryThemeHints_.valid = false;
    verticalThemeHints_.valid = false;
    activeClassicUiVariant_ = ClassicUiVariant::Primary;
    SchemaDoublePinyin();
    return true;
  }

  /** 设置文件变过就重读，界面上改完不用切输入法。 */
  void maybeReloadSettings() {
    struct stat info {};
    if (::stat(zg::settingsFilePath().c_str(), &info) != 0) {
      return;
    }
    if (hasLoadedSettings_ &&
        info.st_mtim.tv_sec == settingsStamp_.tv_sec &&
        info.st_mtim.tv_nsec == settingsStamp_.tv_nsec) {
      return;
    }
    const std::string prevDevice = zg::effectiveDeviceName(settings_);
    const std::set<std::string> fuzzyBefore =
        settings_.fuzzyEnabled ? settings_.fuzzyRules : std::set<std::string>();
    const std::string grammarBefore = settings_.grammarModel;
    const int64_t grammarRevBefore = settings_.grammarModelRevision;
    const bool contextReorderBefore = settings_.contextReorder;
    const bool corrBefore = settings_.correction;
    const bool neighborBefore = settings_.neighbor;
    const bool transBefore = settings_.transposition;
    const bool extraBefore = settings_.extra;
    const bool omissionBefore = settings_.omission;
    const std::string strengthBefore = settings_.correctionStrength;
    if (!reloadSettings("mtime")) {
      return;
    }
    const bool correctionChanged =
        (settings_.correction != corrBefore) ||
        (settings_.neighbor != neighborBefore) ||
        (settings_.transposition != transBefore) ||
        (settings_.extra != extraBefore) ||
        (settings_.omission != omissionBefore) ||
        (settings_.correctionStrength != strengthBefore);
    if (correctionChanged) {
      ++configGeneration_;
    }
    const std::string nextDevice = zg::effectiveDeviceName(settings_);
    if (prevDevice != nextDevice) {
      const zg::TypingStatsRepository repo(zg::typingStatsDir());
      repo.renameDevice(prevDevice, nextDevice, zg::persistentDeviceId());
    }
    // 设置应用改了模糊音或语言模型：统一重写补丁并触发部署；切换语言模型时重置运行时释放旧 .gram 映射
    const std::set<std::string> fuzzyAfter =
        settings_.fuzzyEnabled ? settings_.fuzzyRules : std::set<std::string>();
    const bool fuzzyChanged = (fuzzyBefore != fuzzyAfter);
    const bool grammarChanged =
        (settings_.grammarModel != grammarBefore) ||
        (settings_.grammarModelRevision != grammarRevBefore);
    const bool contextReorderChanged =
        (settings_.contextReorder != contextReorderBefore);
    if (fuzzyChanged || grammarChanged || contextReorderChanged) {
      const zg::SchemaPatchResult patchRes = applySchemaPatchesOnDisk();
      const bool fullCheck =
          patchRes.anyDeleted || patchRes.anyChanged || grammarChanged;
      if (grammarChanged) {
        commitsSinceGrammarTrim_ = 0;
        idleGrammarTrimmed_ = false;
        if (!deployRunning_.load() && !composingAnywhere()) {
          deployWanted_ = false;
          deployFullCheck_ = false;
          deployResetRuntime_ = false;
          deployNow(fullCheck, /*resetRuntime=*/true);
        } else {
          requestDeploy(fullCheck, /*resetRuntime=*/true);
        }
      } else {
        requestDeploy(fullCheck, /*resetRuntime=*/false);
      }
    }
    // 探测会话（纠错用）与候选缓存也要跟上简繁 / Emoji 的新值
    probeCacheKey_.clear();
    probeCacheValue_.clear();
    if (probeSession_ != 0) {
      engine().setOption(probeSession_, "traditional", settings_.traditional);
      engine().setOption(probeSession_, "emoji", settings_.emoji);
      engine().applyCorrectionProperties(probeSession_, settings_,
                                         doublePinyinSchema_, /*probe=*/true);
    }
    if (auto *ic = focusedIc()) {
      auto *state = ic->propertyFor(stateFactory_.get());
      if (state->session != 0) {
        syncSessionSchema(state, "mtime");
      }
      updateStatusArea(ic);
    }
  }

  /** 配置页点了确定：只有「打开设置窗口」是一次性动作，勾上就拉起设置应用再复位。 */
  void applyConfig() {
    if (config_.launchGui.value()) {
      config_.launchGui.setValue(false);
      launchSettingsWindow();
    }
  }

  /** 拉起独立的设置窗口；没装就静默失败。 */
  static void launchSettingsWindow() {
    const pid_t pid = ::fork();
    if (pid == 0) {
      ::setsid();
      ::execlp("zheguang-settings", "zheguang-settings", nullptr);
      ::_exit(127);
    }
  }

  /** 按当前开关统一重写模糊音、语言模型与上文调序补丁，并同步外置大模型状态。 */
  zg::SchemaPatchResult applySchemaPatchesOnDisk() {
    const std::set<std::string> effective =
        settings_.fuzzyEnabled ? settings_.fuzzyRules : std::set<std::string>();
    const auto grammar = zg::resolveActiveGrammarPatch(settings_, zg::userDir());
    engine().setExternalGrammarActive(grammar.has_value());
    return zg::writeSchemaPatches(zg::sharedDir(), zg::userDir(), effective,
                                  grammar, settings_.contextReorder);
  }

  /** 后台重新部署一次，下一次按键时重选方案把新表读进来。 */
  void requestDeploy(bool fullCheck = false, bool resetRuntime = false) {
    deployWanted_ = true;
    if (fullCheck) {
      deployFullCheck_ = true;
    }
    if (resetRuntime) {
      deployResetRuntime_ = true;
    }
  }

  void joinDeployThread() {
    if (deployThread_.joinable()) {
      deployThread_.join();
    }
  }

  /** 销毁全部活会话与探测会话，为重置 librime 运行时做好准备。 */
  void destroyAllSessionsForReset() {
    instance_->inputContextManager().foreach([this](InputContext *ic) {
      if (ic == nullptr) {
        return true;
      }
      auto *state = ic->propertyFor(stateFactory_.get());
      if (state != nullptr && state->session != 0) {
        engine().destroySession(state->session);
        state->session = 0;
        state->assembled.clear();
        state->literals.clear();
        state->spelledInput.clear();
        state->fetchLimit = 0;
        clearPicked(state);
      }
      return true;
    });
    if (probeSession_ != 0) {
      engine().destroySession(probeSession_);
      probeSession_ = 0;
    }
    probeCacheKey_.clear();
    probeCacheValue_.clear();
  }

  /** 真去部署：只在没人打字的时候跑，跑完递增部署代次，每个窗口各自重选方案。 */
  void deployNow(bool fullCheck = false, bool resetRuntime = false) {
    joinDeployThread();
    if (resetRuntime) {
      destroyAllSessionsForReset();
    }
    deployRunning_.store(true);
    const std::string schemaSnap = settings_.schema;
    const std::string sharedSnap = zg::sharedDir();
    const std::string userSnap = zg::userDir();
    deployThread_ = std::thread([this, schemaSnap, sharedSnap, userSnap,
                                 fullCheck, resetRuntime]() {
      bool ok = true;
      if (resetRuntime) {
        engine().finalize();
        ok = engine().initialize(sharedSnap, userSnap);
      }
      if (ok) {
        ok = engine().deploy(fullCheck);
      }
      if (!ok) {
        FCITX_WARN() << "晢珖：重新部署没成功";
      }
      const uint64_t nextGen = deployGeneration_.fetch_add(1) + 1;
      logDiag("deployNow done ok=" + std::string(ok ? "1" : "0") +
              " full=" + (fullCheck ? "1" : "0") +
              " reset=" + (resetRuntime ? "1" : "0") +
              " gen=" + std::to_string(nextGen) +
              " schema=" + schemaSnap);
      deployRunning_.store(false);
    });
  }

  void SchemaDoublePinyin() {
    doublePinyinSchema_ = settings_.schema == "zheguang_flypy" ||
                          settings_.schema == "zheguang_ziranma" ||
                          settings_.schema == "zheguang_microsoft";
  }

  bool ensureSession(ZheGuangState *state) {
    if (!ready_ || deployRunning_.load() || !engine().initialized()) {
      return false;
    }
    if (!state->session) {
      state->session = engine().createSession();
      if (state->session != 0) {
        applySchema(state, /*forceSelect=*/true, "newSession");
      }
    }
    return state->session != 0;
  }

  bool syncSessionSchema(ZheGuangState *state, const char *reason) {
    if (state == nullptr || state->session == 0) {
      return false;
    }
    const uint64_t curDeployGen = deployGeneration_.load();
    const bool deployStale = (state->appliedDeployGen != curDeployGen);
    const bool configStale = (state->appliedConfigGen != configGeneration_);
    const std::string current = engine().currentSchema(state->session);
    const bool drifted = (current != settings_.schema);
    if (!deployStale && !configStale && !drifted) {
      return false;
    }
    if (drifted && !deployStale && !configStale) {
      logDiag(std::string("schema drift detected (") + reason + "): session=" +
              current + " expected=" + settings_.schema);
    }
    return applySchema(state, /*forceSelect=*/deployStale, reason);
  }

  bool applySchema(ZheGuangState *state, bool forceSelect = false,
                   const char *reason = "apply") {
    const std::string current = engine().currentSchema(state->session);
    bool schemaOk = true;
    if (forceSelect || current != settings_.schema) {
      if (!engine().selectSchema(state->session, settings_.schema)) {
        logDiag(std::string("selectSchema FAILED (") + reason + ") target=" +
                settings_.schema + " current=" + current);
        if (!isKnownSchema(settings_.schema)) {
          // 只有设置里存了不存在的方案名（手改配置）才回落到全拼；已知方案瞬时失败不回落全拼
          engine().selectSchema(state->session, "zheguang_pinyin");
        } else {
          schemaOk = false;
        }
      } else if (current != settings_.schema) {
        logDiag(std::string("selectSchema (") + reason + "): " + current +
                " -> " + settings_.schema);
      }
      // 探测会话跟着方案换，否则纠错还用旧方案解释编码
      if (probeSession_ != 0) {
        engine().destroySession(probeSession_);
        probeSession_ = 0;
      }
      probeCacheKey_.clear();
      probeCacheValue_.clear();
      // 换方案会重置 rime 的组字，攒下的原文跟着作废
      state->literals.clear();
      state->demote.reset();
      state->spelledInput.clear();
      state->fetchLimit = 0;
      clearPicked(state);
    }
    // 会话级选项：中英、简繁、Emoji、全半角与当前状态对齐
    engine().setOption(state->session, "ascii_mode", asciiMode_);
    engine().setOption(state->session, "traditional", settings_.traditional);
    engine().setOption(state->session, "emoji", settings_.emoji);
    engine().setOption(state->session, "full_shape", settings_.fullShape);
    engine().applyCorrectionProperties(state->session, settings_,
                                       doublePinyinSchema_);
    if (schemaOk) {
      state->appliedDeployGen = deployGeneration_.load();
      state->appliedConfigGen = configGeneration_;
    }
    return schemaOk;
  }

  /** 保存 settings_ 到磁盘并刷新文件时间戳。 */
  void saveSettings() {
    if (settings_.schema == "zheguang_flypy" ||
        settings_.schema == "zheguang_ziranma" ||
        settings_.schema == "zheguang_microsoft") {
      settings_.lastDoubleSchema = settings_.schema;
    }
    settings_.save();
    struct stat info {};
    if (::stat(zg::settingsFilePath().c_str(), &info) == 0) {
      settingsStamp_ = info.st_mtim;
    }
    ++configGeneration_;
    SchemaDoublePinyin();
  }

  InputContext *resolveIc(InputContext *ic) {
    return ic != nullptr ? ic : focusedIc();
  }

  std::string rememberedDoubleSchema() const {
    if (settings_.lastDoubleSchema == "zheguang_flypy" ||
        settings_.lastDoubleSchema == "zheguang_ziranma" ||
        settings_.lastDoubleSchema == "zheguang_microsoft") {
      return settings_.lastDoubleSchema;
    }
    return "zheguang_flypy";
  }

  std::string currentModeLabel() const {
    if (asciiMode_) {
      return "英文";
    }
    if (settings_.schema == "zheguang_flypy") {
      return "小鹤双拼";
    }
    if (settings_.schema == "zheguang_ziranma") {
      return "自然码双拼";
    }
    if (settings_.schema == "zheguang_microsoft") {
      return "微软双拼";
    }
    return "拼音";
  }

  void switchInputMode(InputContext *ic, bool ascii,
                       const std::string &schemaId = {},
                       const char *reason = "menu") {
    InputContext *target = resolveIc(ic);
    if (target != nullptr) {
      auto *state = target->propertyFor(stateFactory_.get());
      if ((state->session != 0 &&
           (!engine().input(state->session).empty() ||
            !state->literals.empty())) ||
          !state->englishWord.empty()) {
        commitRaw(target, state);
      }
    }
    asciiMode_ = ascii;
    if (!ascii && !schemaId.empty() && settings_.schema != schemaId) {
      logDiag(std::string("switchInputMode(") + reason + "): schema " +
              settings_.schema + " -> " + schemaId);
      settings_.schema = schemaId;
      ++configGeneration_;
      SchemaDoublePinyin();
      saveSettings();
    }
    if (target != nullptr) {
      auto *state = target->propertyFor(stateFactory_.get());
      if (ensureSession(state)) {
        applySchema(state, /*forceSelect=*/false, reason);
        state->page = 0;
        state->highlighted = 0;
        update(target, state);
      }
    }
    updateStatusArea(target);
  }

  void toggleDoublePinyinMode(InputContext *ic) {
    if (!asciiMode_ && doublePinyinSchema_) {
      switchInputMode(ic, /*ascii=*/false, "zheguang_pinyin", "menu:double_toggle");
    } else {
      switchInputMode(ic, /*ascii=*/false, rememberedDoubleSchema(), "menu:double_toggle");
    }
  }

  void initStatusActions() {
    auto &ui = instance_->userInterfaceManager();

    modeMenu_ = std::make_unique<Menu>();
    modeAsciiAction_ = std::make_unique<ZheGuangAction>(
        [](InputContext *) { return "英文"; },
        [this](InputContext *ic) { switchInputMode(ic, /*ascii=*/true, {}, "menu:ascii"); },
        [this](InputContext *) { return asciiMode_; });
    ui.registerAction("zheguang-mode-ascii", modeAsciiAction_.get());
    modeMenu_->addAction(modeAsciiAction_.get());

    modePinyinAction_ = std::make_unique<ZheGuangAction>(
        [](InputContext *) { return "拼音"; },
        [this](InputContext *ic) {
          switchInputMode(ic, /*ascii=*/false, "zheguang_pinyin", "menu:pinyin");
        },
        [this](InputContext *) {
          return !asciiMode_ && settings_.schema == "zheguang_pinyin";
        });
    ui.registerAction("zheguang-mode-pinyin", modePinyinAction_.get());
    modeMenu_->addAction(modePinyinAction_.get());

    modeDoubleToggleAction_ = std::make_unique<ZheGuangAction>(
        [this](InputContext *) {
          return doublePinyinSchema_ ? "双拼模式：开启" : "双拼模式：关闭";
        },
        [this](InputContext *ic) { toggleDoublePinyinMode(ic); },
        [this](InputContext *) { return !asciiMode_ && doublePinyinSchema_; });
    ui.registerAction("zheguang-mode-double", modeDoubleToggleAction_.get());
    modeMenu_->addAction(modeDoubleToggleAction_.get());

    modeFlypyAction_ = std::make_unique<ZheGuangAction>(
        [](InputContext *) { return "小鹤双拼"; },
        [this](InputContext *ic) {
          switchInputMode(ic, /*ascii=*/false, "zheguang_flypy", "menu:flypy");
        },
        [this](InputContext *) {
          return !asciiMode_ && settings_.schema == "zheguang_flypy";
        });
    ui.registerAction("zheguang-mode-flypy", modeFlypyAction_.get());
    modeMenu_->addAction(modeFlypyAction_.get());

    modeZiranmaAction_ = std::make_unique<ZheGuangAction>(
        [](InputContext *) { return "自然码双拼"; },
        [this](InputContext *ic) {
          switchInputMode(ic, /*ascii=*/false, "zheguang_ziranma", "menu:ziranma");
        },
        [this](InputContext *) {
          return !asciiMode_ && settings_.schema == "zheguang_ziranma";
        });
    ui.registerAction("zheguang-mode-ziranma", modeZiranmaAction_.get());
    modeMenu_->addAction(modeZiranmaAction_.get());

    modeMicrosoftAction_ = std::make_unique<ZheGuangAction>(
        [](InputContext *) { return "微软双拼"; },
        [this](InputContext *ic) {
          switchInputMode(ic, /*ascii=*/false, "zheguang_microsoft", "menu:microsoft");
        },
        [this](InputContext *) {
          return !asciiMode_ && settings_.schema == "zheguang_microsoft";
        });
    ui.registerAction("zheguang-mode-microsoft", modeMicrosoftAction_.get());
    modeMenu_->addAction(modeMicrosoftAction_.get());

    modeAction_ = std::make_unique<ZheGuangAction>(
        [this](InputContext *) { return currentModeLabel(); },
        [this](InputContext *ic) { switchInputMode(ic, !asciiMode_); });
    modeAction_->setMenu(modeMenu_.get());
    ui.registerAction("zheguang-mode", modeAction_.get());

    punctAction_ = std::make_unique<ZheGuangAction>(
        [this](InputContext *) {
          return settings_.chinesePunct ? "¥ → $" : "$ → ¥";
        },
        [this](InputContext *ic) {
          settings_.chinesePunct = !settings_.chinesePunct;
          saveSettings();
          updateStatusArea(ic);
        });
    ui.registerAction("zheguang-punct", punctAction_.get());

    traditionalAction_ = std::make_unique<ZheGuangAction>(
        [this](InputContext *) {
          return settings_.traditional ? "繁 → 简" : "简 → 繁";
        },
        [this](InputContext *ic) {
          settings_.traditional = !settings_.traditional;
          saveSettings();
          probeCacheKey_.clear();
          probeCacheValue_.clear();
          if (probeSession_ != 0) {
            engine().setOption(probeSession_, "traditional",
                               settings_.traditional);
          }
          if (auto *target = resolveIc(ic)) {
            auto *state = target->propertyFor(stateFactory_.get());
            if (ensureSession(state)) {
              engine().setOption(state->session, "traditional",
                                 settings_.traditional);
              update(target, state);
            }
          }
          updateStatusArea(ic);
        });
    ui.registerAction("zheguang-traditional", traditionalAction_.get());

    emojiAction_ = std::make_unique<ZheGuangAction>(
        [this](InputContext *) {
          return settings_.emoji ? "😄 → 💀" : "💀 → 😄";
        },
        [this](InputContext *ic) {
          settings_.emoji = !settings_.emoji;
          saveSettings();
          probeCacheKey_.clear();
          probeCacheValue_.clear();
          if (probeSession_ != 0) {
            engine().setOption(probeSession_, "emoji", settings_.emoji);
          }
          if (auto *target = resolveIc(ic)) {
            auto *state = target->propertyFor(stateFactory_.get());
            if (ensureSession(state)) {
              engine().setOption(state->session, "emoji", settings_.emoji);
              update(target, state);
            }
          }
          updateStatusArea(ic);
        });
    ui.registerAction("zheguang-emoji", emojiAction_.get());

    fullShapeAction_ = std::make_unique<ZheGuangAction>(
        [this](InputContext *) {
          return settings_.fullShape ? "全角 → 半角" : "半角 → 全角";
        },
        [this](InputContext *ic) {
          settings_.fullShape = !settings_.fullShape;
          saveSettings();
          if (auto *target = resolveIc(ic)) {
            auto *state = target->propertyFor(stateFactory_.get());
            if (ensureSession(state)) {
              engine().setOption(state->session, "full_shape",
                                 settings_.fullShape);
              update(target, state);
            }
          }
          updateStatusArea(ic);
        });
    ui.registerAction("zheguang-fullshape", fullShapeAction_.get());
  }

  void updateStatusArea(InputContext *ic) {
    InputContext *target = resolveIc(ic);
    if (target == nullptr) {
      return;
    }
    Action *actions[] = {
        modeAction_.get(),          modeAsciiAction_.get(),
        modePinyinAction_.get(),    modeDoubleToggleAction_.get(),
        modeFlypyAction_.get(),     modeZiranmaAction_.get(),
        modeMicrosoftAction_.get(), punctAction_.get(),
        traditionalAction_.get(),   emojiAction_.get(),
        fullShapeAction_.get(),
    };
    for (Action *action : actions) {
      if (action != nullptr) {
        action->update(target);
      }
    }
    target->updateUserInterface(UserInterfaceComponent::StatusArea);
  }

  std::string composingDisplay(const ZheGuangState *state,
                               const zg::RimeSnapshot &snapshot,
                               const std::string &input,
                               bool *selectedOut = nullptr) const;
  bool linuxSkinEnabled() const {
    const std::string val = settings_.extraValue("linux_skin_enabled");
    return val == "true" || val == "1";
  }

  static std::filesystem::path fcitx5ThemesDir() {
    if (const char *xdg = std::getenv("XDG_DATA_HOME")) {
      if (xdg[0] != '\0') {
        return std::filesystem::path(xdg) / "fcitx5" / "themes";
      }
    }
    if (const char *home = std::getenv("HOME")) {
      if (home[0] != '\0') {
        return std::filesystem::path(home) / ".local" / "share" / "fcitx5" /
               "themes";
      }
    }
    return std::filesystem::path(".local") / "share" / "fcitx5" / "themes";
  }

  struct SkinThemeHints {
    int minContentEm = 0;
    int minRows = 0;
    bool isImageSkin = false;
  };
  struct CachedThemeHints {
    struct timespec stamp = {};
    bool valid = false;
    SkinThemeHints hints;
  };

  SkinThemeHints themeSkinHints(const char *themeName,
                                CachedThemeHints &cache) const {
    const std::filesystem::path themeDir = fcitx5ThemesDir() / themeName;
    const std::filesystem::path confPath = themeDir / "theme.conf";
    struct stat info {};
    if (::stat(confPath.c_str(), &info) != 0) {
      cache.valid = false;
      cache.hints = SkinThemeHints{};
      return SkinThemeHints{};
    }
    if (cache.valid && info.st_mtim.tv_sec == cache.stamp.tv_sec &&
        info.st_mtim.tv_nsec == cache.stamp.tv_nsec) {
      return cache.hints;
    }
    SkinThemeHints parsed;
    std::error_code ec;
    parsed.isImageSkin = std::filesystem::exists(themeDir / "panel.png", ec);
    std::ifstream in(confPath);
    std::string line;
    constexpr const char kMinEmPrefix[] = "# ZheGuangMinContentEm=";
    constexpr const char kMinRowsPrefix[] = "# ZheGuangMinRows=";
    constexpr size_t kMinEmPrefixLen = sizeof(kMinEmPrefix) - 1;
    constexpr size_t kMinRowsPrefixLen = sizeof(kMinRowsPrefix) - 1;
    while (std::getline(in, line)) {
      if (line.compare(0, kMinEmPrefixLen, kMinEmPrefix) == 0) {
        try {
          parsed.minContentEm =
              std::clamp(std::stoi(line.substr(kMinEmPrefixLen)), 0, 24);
        } catch (...) {
          parsed.minContentEm = 0;
        }
      } else if (line.compare(0, kMinRowsPrefixLen, kMinRowsPrefix) == 0) {
        try {
          parsed.minRows =
              std::clamp(std::stoi(line.substr(kMinRowsPrefixLen)), 0, 8);
        } catch (...) {
          parsed.minRows = 0;
        }
      } else if (!line.empty() && line[0] != '#') {
        break;
      }
    }
    cache.stamp = info.st_mtim;
    cache.valid = true;
    cache.hints = parsed;
    return parsed;
  }

  int horizontalSkinMinContentEm() const {
    if (!linuxSkinEnabled() ||
        settings_.extraValue("skin_orientation") == "vertical") {
      return 0;
    }
    return themeSkinHints("zheguang-light", primaryThemeHints_).minContentEm;
  }

  static std::string padToMinEm(const std::string &text, int minEm) {
    if (minEm <= 0) {
      return text;
    }
    double estEm = 0.0;
    for (unsigned char b : text) {
      if (b < 0x80) {
        estEm += 0.55;
      } else if ((b & 0xC0) != 0x80) {
        estEm += 1.0;
      }
    }
    const int deficit = static_cast<int>(std::ceil(minEm - estEm));
    if (deficit <= 0) {
      return text;
    }
    std::string out = text;
    out.reserve(out.size() + static_cast<size_t>(deficit) * 3);
    for (int i = 0; i < deficit; ++i) {
      out.append("\xe3\x80\x80");
    }
    return out;
  }

  enum class ClassicUiVariant { Primary, Vertical, Toast };

  SkinThemeHints activeSkinHints(ClassicUiVariant variant) const {
    if (variant == ClassicUiVariant::Vertical) {
      return themeSkinHints("zheguang-light-v", verticalThemeHints_);
    }
    if (variant == ClassicUiVariant::Toast) {
      return SkinThemeHints{};
    }
    return themeSkinHints("zheguang-light", primaryThemeHints_);
  }

  void syncClassicUiTheme(ClassicUiVariant want) {
    if (switchingClassicUiTheme_ || instance_ == nullptr) {
      return;
    }
    std::string targetTheme = "zheguang-light";
    if (want == ClassicUiVariant::Vertical) {
      std::error_code ec;
      const auto conf = fcitx5ThemesDir() / "zheguang-light-v" / "theme.conf";
      if (std::filesystem::exists(conf, ec)) {
        targetTheme = "zheguang-light-v";
      } else {
        want = ClassicUiVariant::Primary;
      }
    } else if (want == ClassicUiVariant::Toast) {
      std::error_code ec;
      const auto conf = fcitx5ThemesDir() / "zheguang-toast" / "theme.conf";
      if (std::filesystem::exists(conf, ec)) {
        targetTheme = "zheguang-toast";
      } else {
        want = ClassicUiVariant::Primary;
      }
    }
    if (want == activeClassicUiVariant_) {
      return;
    }
    auto *classicui = instance_->addonManager().addon("classicui", false);
    if (classicui == nullptr || classicui->getConfig() == nullptr) {
      return;
    }
    RawConfig raw;
    classicui->getConfig()->save(raw);
    const auto *curVal = raw.valueByPath("Theme");
    const std::string curTheme = curVal != nullptr ? *curVal : std::string();
    const bool isZheGuangTheme =
        curTheme == "zheguang-light" || curTheme == "zheguang-light-v" ||
        curTheme == "zheguang-toast";
    if (!isZheGuangTheme) {
      return;
    }
    if (curTheme != targetTheme) {
      raw.setValueByPath("Theme", targetTheme);
      raw.setValueByPath("DarkTheme", targetTheme);
      switchingClassicUiTheme_ = true;
      classicui->setConfig(raw);
      switchingClassicUiTheme_ = false;
    }
    activeClassicUiVariant_ = want;
  }

  CandidateLayoutHint candidateLayoutHint() const {
    if (!linuxSkinEnabled()) {
      return CandidateLayoutHint::NotSet;
    }
    return settings_.extraValue("skin_orientation") == "vertical"
               ? CandidateLayoutHint::Vertical
               : CandidateLayoutHint::Horizontal;
  }

  bool isVerticalCandidateList() const {
    if (linuxSkinEnabled()) {
      return settings_.extraValue("skin_orientation") == "vertical";
    }
    if (instance_ != nullptr) {
      if (auto *classicui = instance_->addonManager().addon("classicui", false);
          classicui != nullptr && classicui->getConfig() != nullptr) {
        RawConfig raw;
        classicui->getConfig()->save(raw);
        if (const auto *val = raw.valueByPath("Vertical Candidate List")) {
          return *val == "True" || *val == "true" || *val == "1";
        }
      }
    }
    return settings_.extraValue("skin_orientation") == "vertical";
  }

  std::string formatCandidateLabel(int oneBased) const {
    if (!linuxSkinEnabled()) {
      return std::to_string(oneBased);
    }
    std::string fmt = settings_.extraValue("skin_number_format");
    if (fmt.empty() || fmt == "auto") {
      fmt = settings_.extraValue("linux_resolved_number_format");
    }
    if (fmt == "none") {
      return {};
    }
    if (fmt == "dot") {
      return std::to_string(oneBased) + ". ";
    }
    if (fmt == "comma") {
      return std::to_string(oneBased) + "、";
    }
    return std::to_string(oneBased) + " ";
  }

  /** 按开关把预编辑文本放到文本框（clientPreedit）或候选框（preedit），另一处清空。 */
  void setPreeditDisplay(InputContext *ic, const std::string &display) {
    auto &panel = ic->inputPanel();
    if (display.empty()) {
      panel.setPreedit(Text());
      panel.setClientPreedit(Text());
      panel.setAuxUp(Text());
      return;
    }
    const bool useClient =
        settings_.embedPreedit &&
        ic->capabilityFlags().test(CapabilityFlag::Preedit);
    Text preedit;
    if (useClient) {
      preedit.append(display, TextFormatFlag::Underline);
      preedit.setCursor(static_cast<int>(display.size()));
      panel.setClientPreedit(preedit);
      panel.setPreedit(Text());
    } else {
      const bool skinned = linuxSkinEnabled();
      const int minEm =
          skinned
              ? themeSkinHints("zheguang-light", primaryThemeHints_).minContentEm
              : 0;
      const std::string finalDisplay = skinned ? padToMinEm(display, minEm) : display;
      const TextFormatFlags flags =
          skinned ? TextFormatFlag::HighLight : TextFormatFlag::NoFlag;
      preedit.append(finalDisplay, flags);
      if (!skinned) {
        preedit.setCursor(static_cast<int>(finalDisplay.size()));
      }
      panel.setPreedit(preedit);
      panel.setClientPreedit(Text());
      panel.setAuxUp(Text());
    }
  }

  void applyHorizontalSkinRowGuard(InputContext *ic, bool composing,
                                   bool hasCandidates) {
    auto &panel = ic->inputPanel();
    const SkinThemeHints hints =
        linuxSkinEnabled() ? themeSkinHints("zheguang-light", primaryThemeHints_)
                           : SkinThemeHints{};
    const bool userVertical =
        settings_.extraValue("skin_orientation") == "vertical";
    const bool useClient =
        settings_.embedPreedit &&
        ic->capabilityFlags().test(CapabilityFlag::Preedit);
    if (composing) {
      if (userVertical) {
        if (!useClient && !hasCandidates && hints.minRows > 1) {
          std::string lines;
          for (int i = 0; i < hints.minRows - 1; ++i) {
            if (i > 0) {
              lines.push_back('\n');
            }
            lines.append("\xe3\x80\x80");
          }
          panel.setAuxDown(Text(lines));
        } else {
          panel.setAuxDown(Text());
        }
        if (useClient && hasCandidates && hints.minContentEm > 0) {
          panel.setAuxUp(Text(padToMinEm("", hints.minContentEm)));
        } else {
          panel.setAuxUp(Text());
        }
      } else if (hints.minContentEm > 0) {
        if (!useClient && !hasCandidates) {
          panel.setAuxDown(Text("\xe3\x80\x80"));
        } else {
          panel.setAuxDown(Text());
        }
        if (useClient && hasCandidates) {
          panel.setAuxUp(Text(padToMinEm("", hints.minContentEm)));
        } else {
          panel.setAuxUp(Text());
        }
      } else {
        panel.setAuxDown(Text());
        panel.setAuxUp(Text());
      }
    } else {
      panel.setAuxDown(Text());
      panel.setAuxUp(Text());
    }
  }

  /** 换页或换候选后重画候选栏与预编辑。 */
  void update(InputContext *ic, ZheGuangState *state);

  /** 把 rime 里已经确定的上屏文字交给应用。 */
  void flushCommit(InputContext *ic, ZheGuangState *state);

  void handleKeyEvent(KeyEvent &event);
  bool selectSlot(InputContext *ic, ZheGuangState *state, int slot);
  /** 候选点击排到下一轮事件循环再处理（见实现里的注释）。 */
  void queueSelect(InputContext *ic, int slot);
  /** 候选右键菜单动作排到下一轮事件循环再处理。 */
  void queueCandidateAction(const TrackableObjectReference<InputContext> &icRef,
                            const std::string &word, int rimeIndex, int id);
  void performCandidateAction(InputContext *ic, const std::string &word,
                              int rimeIndex, int id);
  void blockWord(const std::string &word);
  void reviveBlocked(const std::string &text);
  /** 把首选词直接落定，不重建候选列表（组字中打标点用）。 */
  void commitFirstCandidate(InputContext *ic, ZheGuangState *state);
  void commitRaw(InputContext *ic, ZheGuangState *state);
  void commitComposing(InputContext *ic, ZheGuangState *state);
  void commitPreview(InputContext *ic, ZheGuangState *state);
  void commitPlainAndReset(InputContext *ic, ZheGuangState *state,
                           const std::string &text);
  void clearComposition(InputContext *ic, ZheGuangState *state);
  bool readsAsPinyin(const std::string &input) const;
  void insertText(InputContext *ic, const std::string &text);
  void handlePunctuation(InputContext *ic, ZheGuangState *state,
                         uint32_t sym);
  void toggleOption(InputContext *ic, ZheGuangState *state,
                    const std::string &name);
  void toggleAsciiModeByShortcut(InputContext *ic, ZheGuangState *state);
  void toggleFullShapeByShortcut(InputContext *ic, ZheGuangState *state);
  void toggleChinesePunctByShortcut(InputContext *ic, ZheGuangState *state);
  zg::Candidates probeCandidates(const std::string &code);
  zg::AssembleOptions assembleOptions(const std::string &input) const;
  static int64_t nowMs();
  void recordKey(const std::string &label, zg::StatsKeyKind kind);
  void recordKeySym(uint32_t sym);
  void recordCommit(const std::string &text, bool asWord);
  void flushStats();

  /** 起 15 秒一轮的空闲检查，判据在 core/auto_sync.h。 */
  void startAutoSyncTimer();
  /** 一轮空闲检查：收子进程、看本机词库变没变、该跑就起一个。 */
  bool autoSyncTick();
  /** 还有输入框在组字时不打扰。 */
  bool composingAnywhere();
  /** 记一次按键或切输入法，空闲计时从这里重新算。 */
  void noteActivity();
  /** 后台起一个 zheguang-sync，不占输入线程。 */
  void startAutoSync();
  /** 子进程退出了没有：看管道的写端关没关。 */
  bool autoSyncFinished();
  /** 关管道、顺手收尸。 */
  void stopAutoSync();
  /** 子进程收尾：同步真的成功了就按需重新部署。 */
  void finishAutoSync();

  /** 剪贴板同步：每 500ms 内存比对一次剪贴板，常驻单个 zheguang-sync clipboard-watch 进程。 */
  bool refreshSyncSettings();
  void startClipboardTimer();
  bool clipboardTick();
  void ensureClipboardWatcher();
  void signalClipboardPush(const std::string &text);
  void stopClipboardWatcher();
  InputContext *focusedIc();

  Instance *instance_;
  std::unique_ptr<FactoryFor<ZheGuangState>> stateFactory_;
  zg::Settings settings_;
  ZheGuangConfig config_;
  zg::TypingStatsSession statsSession_;
  struct timespec settingsStamp_ = {};
  bool hasLoadedSettings_ = false;
  uint64_t configGeneration_ = 0;
  bool autoSwitched_ = false;
  std::chrono::steady_clock::time_point tapModPressedAt_ = {};
  std::atomic<uint64_t> deployGeneration_{0};
  std::unique_ptr<HandlerTableEntry<EventHandler>> watchHandler_;
  std::unique_ptr<HandlerTableEntry<EventHandler>> uiWatchHandler_;
  ClassicUiVariant activeClassicUiVariant_ = ClassicUiVariant::Primary;
  bool switchingClassicUiTheme_ = false;
  mutable CachedThemeHints primaryThemeHints_;
  mutable CachedThemeHints verticalThemeHints_;
  std::unique_ptr<EventSourceTime> autoSyncTimer_;
  std::unique_ptr<EventSource> pendingSelect_;
  std::unique_ptr<EventSource> pendingCandidateAction_;
  bool autoSyncPending_ = true;
  bool autoSyncRunning_ = false;
  int autoSyncPipe_ = -1;
  std::atomic<bool> deployWanted_{false};
  std::atomic<bool> deployFullCheck_{false};
  std::atomic<bool> deployResetRuntime_{false};
  std::atomic<bool> deployRunning_{false};
  std::thread deployThread_;
  int commitsSinceGrammarTrim_ = 0;
  bool idleGrammarTrimmed_ = false;
  int settingsPollTick_ = 0;
  pid_t autoSyncPid_ = -1;
  int64_t autoSyncStartupMs_ = 0;
  int64_t autoSyncLastKeyMs_ = 0;
  int64_t autoSyncLastRunMs_ = 0;
  int64_t autoSyncStartedMs_ = 0;
  int64_t autoSyncChangeMs_ = 0;
  int64_t autoSyncTablesMs_ = 0;
  int64_t autoSyncStateMs_ = 0;
  std::unique_ptr<EventSourceTime> clipboardTimer_;
  bool clipboardInit_ = false;
  int clipboardWatchInFd_ = -1;
  pid_t clipboardPid_ = -1;
  pid_t stoppingClipboardPid_ = -1;
  int64_t clipboardLastSpawnMs_ = 0;
  std::string lastClipboard_;
  int64_t syncConfMtimeMs_ = -1;
  zg::SyncSettings syncSettings_;
  bool ready_ = false;
  bool asciiMode_ = false;
  bool doublePinyinSchema_ = false;
  uint32_t tapModSym_ = 0;
  int64_t probeSession_ = 0;
  std::string probeCacheKey_;
  zg::Candidates probeCacheValue_;
  std::unique_ptr<Menu> modeMenu_;
  std::unique_ptr<ZheGuangAction> modeAction_;
  std::unique_ptr<ZheGuangAction> modeAsciiAction_;
  std::unique_ptr<ZheGuangAction> modePinyinAction_;
  std::unique_ptr<ZheGuangAction> modeDoubleToggleAction_;
  std::unique_ptr<ZheGuangAction> modeFlypyAction_;
  std::unique_ptr<ZheGuangAction> modeZiranmaAction_;
  std::unique_ptr<ZheGuangAction> modeMicrosoftAction_;
  std::unique_ptr<ZheGuangAction> punctAction_;
  std::unique_ptr<ZheGuangAction> traditionalAction_;
  std::unique_ptr<ZheGuangAction> emojiAction_;
  std::unique_ptr<ZheGuangAction> fullShapeAction_;
};

bool debugKeys() {
  static const bool enabled = std::getenv("ZHEGUANG_DEBUG") != nullptr;
  return enabled;
}

zg::AssembleOptions ZheGuangEngine::assembleOptions(const std::string &input) const {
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
  options.blocked.insert(settings_.blockedWords.begin(),
                         settings_.blockedWords.end());
  return options;
}

bool ZheGuangEngine::readsAsPinyin(const std::string &input) const {
  // 手打的分隔符不算编码本身，判合法性时去掉
  if (doublePinyinSchema_) {
    return zg::readsDoublePinyin(input, settings_.schema);
  }
  return zg::strictPinyinSplits(zg::asciiLetters(input));
}

zg::Candidates ZheGuangEngine::probeCandidates(const std::string &code) {
  if (code == probeCacheKey_) {
    return probeCacheValue_;
  }
  zg::Candidates result;
  if (probeSession_ == 0) {
    probeSession_ = engine().createSession();
    if (probeSession_ != 0) {
      engine().selectSchema(probeSession_, settings_.schema);
      engine().setOption(probeSession_, "ascii_mode", false);
      engine().setOption(probeSession_, "traditional", settings_.traditional);
      engine().setOption(probeSession_, "emoji", settings_.emoji);
      engine().applyCorrectionProperties(probeSession_, settings_,
                                         doublePinyinSchema_, /*probe=*/true);
    }
  }
  if (probeSession_ != 0) {
    engine().clearComposition(probeSession_);
    for (char ch : code) {
      engine().processKey(probeSession_, static_cast<unsigned char>(ch), 0);
    }
    const auto snapshot = engine().snapshot(probeSession_, 12);
    for (const auto &item : snapshot.candidates) {
      zg::Candidate candidate;
      candidate.text = item.text;
      candidate.comment = item.comment;
      candidate.index = -1;
      result.push_back(candidate);
    }
    engine().clearComposition(probeSession_);
  }
  probeCacheKey_ = code;
  probeCacheValue_ = result;
  return result;
}

void ZheGuangEngine::insertText(InputContext *ic, const std::string &text) {
  if (text.empty()) {
    return;
  }
  ic->commitString(text);
  if (auto *state = ic->propertyFor(stateFactory_.get()); state != nullptr) {
    state->lastCommittedChunk += text;
    state->smartPunct.onTextCommitted(text);
  }
}

int64_t ZheGuangEngine::nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void ZheGuangEngine::recordKey(const std::string &label,
                               zg::StatsKeyKind kind) {
  if (!settings_.typingTodayEnabled && !settings_.typingAnalysisEnabled) {
    return;
  }
  statsSession_.key(label, nowMs(), kind, settings_.typingTodayEnabled,
                    settings_.typingAnalysisEnabled);
}

void ZheGuangEngine::recordKeySym(uint32_t sym) {
  if (sym == FcitxKey_BackSpace) {
    recordKey("⌫", zg::StatsKeyKind::Delete);
  } else if (sym == FcitxKey_space) {
    recordKey("空格", zg::StatsKeyKind::Other);
  } else if (sym == FcitxKey_Return || sym == FcitxKey_KP_Enter) {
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

void ZheGuangEngine::recordCommit(const std::string &text, bool asWord) {
  if (text.empty()) {
    return;
  }
  if (engine().externalGrammarActive()) {
    ++commitsSinceGrammarTrim_;
    if (commitsSinceGrammarTrim_ >= kGrammarTrimEveryCommits) {
      commitsSinceGrammarTrim_ = 0;
      engine().trimGrammarMemory(/*evictCache=*/false, kGrammarSoftCapMb);
    }
  }
  const bool trackWord = asWord && settings_.typingWordsEnabled;
  if (!trackWord && !settings_.typingTodayEnabled) {
    return;
  }
  statsSession_.commit(text, nowMs(), trackWord, settings_.typingTodayEnabled);
  flushStats();
}

void ZheGuangEngine::flushStats() {
  if (!statsSession_.hasPending()) {
    return;
  }
  maybeReloadSettings();
  const zg::TypingStatsRepository repo(zg::typingStatsDir());
  const std::string deviceName = zg::effectiveDeviceName(settings_);
  const std::string deviceId = zg::persistentDeviceId();
  for (const auto &batch : statsSession_.drain()) {
    repo.merge(batch, deviceName, deviceId);
  }
}

void ZheGuangEngine::startAutoSyncTimer() {
  autoSyncStartupMs_ = zg::monotonicMs();
  autoSyncLastKeyMs_ = autoSyncStartupMs_;
  autoSyncChangeMs_ = zg::newestChangeMs(zg::autoSyncWatchPaths());
  autoSyncTablesMs_ = zg::newestChangeMs(zg::rimeTablePaths());
  autoSyncTimer_ = instance_->eventLoop().addTimeEvent(
      CLOCK_MONOTONIC, fcitx::now(CLOCK_MONOTONIC) + kAutoSyncTickUsec, 0,
      [this](EventSourceTime *source, uint64_t usec) {
        FCITX_UNUSED(usec);
        // 定时源触发后会被关掉，要自己续下一轮
        source->setNextInterval(kAutoSyncTickUsec);
        source->setEnabled(true);
        return autoSyncTick();
      });
}

void ZheGuangEngine::noteActivity() {
  autoSyncLastKeyMs_ = zg::monotonicMs();
  idleGrammarTrimmed_ = false;
}

bool ZheGuangEngine::composingAnywhere() {
  bool composing = false;
  instance_->inputContextManager().foreachFocused(
      [this, &composing](InputContext *ic) {
        auto *state = ic->propertyFor(stateFactory_.get());
        if (state->session != 0 && !engine().input(state->session).empty()) {
          composing = true;
          return false;
        }
        return true;
      });
  return composing;
}

bool ZheGuangEngine::autoSyncTick() {
  FCITX_DEBUG() << "晢珖：自动同步心跳";
  if (autoSyncRunning_) {
    if (!autoSyncFinished()) {
      if (zg::monotonicMs() - autoSyncStartedMs_ < kAutoSyncMaxRunMs) {
        return true;
      }
      FCITX_WARN() << "晢珖：自动同步超时";
      stopAutoSync();
    } else {
      stopAutoSync();
      finishAutoSync();
    }
  }
  // 部署会锁住引擎，按键撞上会顿一下，所以只在闲下来做
  if (deployWanted_ && !deployRunning_ && !composingAnywhere() &&
      zg::monotonicMs() - autoSyncLastKeyMs_ >= kDeployIdleMs) {
    const bool fullCheck = deployFullCheck_.exchange(false);
    const bool resetRuntime = deployResetRuntime_.exchange(false);
    deployWanted_ = false;
    deployNow(fullCheck, resetRuntime);
  }
  // 大型外置语言模型：空闲满 15s 后主动释放 .gram 进程页表，降低空闲 RSS
  if (engine().externalGrammarActive() && !idleGrammarTrimmed_ &&
      !deployRunning_.load() && !composingAnywhere() &&
      zg::monotonicMs() - autoSyncLastKeyMs_ >= kGrammarIdleTrimMs) {
    engine().trimGrammarMemory(/*evictCache=*/false, /*minRssMb=*/0);
    idleGrammarTrimmed_ = true;
  }
  // 词表被设置界面或命令行重写过时，自己重新部署一次把新词读进来
  const int64_t tables = zg::newestChangeMs(zg::rimeTablePaths());
  if (tables != autoSyncTablesMs_) {
    autoSyncTablesMs_ = tables;
    requestDeploy();
  }
  refreshSyncSettings();
  if (!syncSettings_.enabled || syncSettings_.mode == "none") {
    autoSyncPending_ = false;
    return true;
  }
  const int64_t changed = zg::newestChangeMs(zg::autoSyncWatchPaths());
  if (changed != autoSyncChangeMs_) {
    autoSyncChangeMs_ = changed;
    autoSyncPending_ = true;
  }
  zg::AutoSyncInputs inputs;
  inputs.nowMs = zg::monotonicMs();
  inputs.lastKeyMs = autoSyncLastKeyMs_;
  inputs.lastRunMs = autoSyncLastRunMs_;
  inputs.startupMs = autoSyncStartupMs_;
  inputs.pending = autoSyncPending_;
  if (!zg::autoSyncDue(inputs) || composingAnywhere()) {
    return true;
  }
  startAutoSync();
  return true;
}

void ZheGuangEngine::startAutoSync() {
  const std::string binary = zg::syncBinaryPath();
  if (binary.empty()) {
    FCITX_WARN() << "晢珖：找不到 zheguang-sync，自动同步跳过";
    return;
  }
  autoSyncTablesMs_ = zg::newestChangeMs(zg::rimeTablePaths());
  autoSyncStateMs_ = zg::newestChangeMs({zg::syncStateFilePath()});
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) {
    FCITX_WARN() << "晢珖：自动同步建管道失败";
    return;
  }
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::close(fds[0]);
    ::setsid();
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    // 词表由插件自己部署，别让同步进程再部署一遍；写端留着，退出时父进程读得到 EOF
    ::execl(binary.c_str(), "zheguang-sync", "sync", "--no-deploy",
            static_cast<char *>(nullptr));
    ::_exit(127);
  }
  ::close(fds[1]);
  if (pid < 0) {
    ::close(fds[0]);
    FCITX_WARN() << "晢珖：自动同步起进程失败";
    return;
  }
  const int flags = ::fcntl(fds[0], F_GETFL, 0);
  ::fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
  autoSyncPipe_ = fds[0];
  autoSyncPid_ = pid;
  autoSyncRunning_ = true;
  autoSyncPending_ = false;
  autoSyncStartedMs_ = zg::monotonicMs();
  autoSyncLastRunMs_ = autoSyncStartedMs_;
  FCITX_INFO() << "晢珖：空闲，后台同步词库";
}

bool ZheGuangEngine::autoSyncFinished() {
  if (autoSyncPipe_ < 0) {
    return true;
  }
  char buffer = 0;
  const ssize_t got = ::read(autoSyncPipe_, &buffer, sizeof buffer);
  if (got >= 0) {
    // 0 是写端全关了（子进程退出）；子进程不该往管道里写东西，读到也算它结束
    return true;
  }
  return errno != EAGAIN && errno != EWOULDBLOCK;
}

void ZheGuangEngine::stopAutoSync() {
  if (autoSyncPipe_ >= 0) {
    ::close(autoSyncPipe_);
    autoSyncPipe_ = -1;
  }
  if (autoSyncPid_ > 0) {
    int status = 0;
    ::waitpid(autoSyncPid_, &status, WNOHANG);
    autoSyncPid_ = -1;
  }
  autoSyncRunning_ = false;
}

void ZheGuangEngine::finishAutoSync() {
  // 同步成功才会写状态文件，拿它判断这一轮成功没有
  const int64_t state = zg::newestChangeMs({zg::syncStateFilePath()});
  if (state == 0 || state == autoSyncStateMs_) {
    FCITX_WARN() << "晢珖：自动同步没成功，下次空闲再试";
    return;
  }
  const int64_t tables = zg::newestChangeMs(zg::rimeTablePaths());
  if (tables == autoSyncTablesMs_) {
    FCITX_INFO() << "晢珖：自动同步完成，词表没有变化";
    return;
  }
  autoSyncTablesMs_ = tables;
  FCITX_INFO() << "晢珖：自动同步完成，重新部署 rime";
  requestDeploy();
}

InputContext *ZheGuangEngine::focusedIc() {
  InputContext *found = nullptr;
  instance_->inputContextManager().foreachFocused([&found](InputContext *ic) {
    found = ic;
    return false;
  });
  return found != nullptr ? found
                          : instance_->inputContextManager().mostRecentInputContext();
}

bool ZheGuangEngine::refreshSyncSettings() {
  const int64_t mtime = zg::newestChangeMs({zg::syncConfigFilePath()});
  if (mtime == syncConfMtimeMs_) {
    return false;
  }
  syncConfMtimeMs_ = mtime;
  syncSettings_ = zg::loadSyncSettings();
  return true;
}

void ZheGuangEngine::startClipboardTimer() {
  clipboardTimer_ = instance_->eventLoop().addTimeEvent(
      CLOCK_MONOTONIC, fcitx::now(CLOCK_MONOTONIC) + kClipboardTickUsec, 0,
      [this](EventSourceTime *source, uint64_t usec) {
        FCITX_UNUSED(usec);
        source->setNextInterval(kClipboardTickUsec);
        source->setEnabled(true);
        return clipboardTick();
      });
}

bool ZheGuangEngine::clipboardTick() {
  // 每 ~1 秒静默检查一次 settings.conf 变更，让设置窗口切换语言模型/配置无需切窗即可热重载
  if ((++settingsPollTick_ % 2) == 0 && !composingAnywhere()) {
    maybeReloadSettings();
  }
  if (stoppingClipboardPid_ > 0) {
    int status = 0;
    const pid_t ended = ::waitpid(stoppingClipboardPid_, &status, WNOHANG);
    if (ended == stoppingClipboardPid_ || (ended < 0 && errno == ECHILD)) {
      stoppingClipboardPid_ = -1;
    }
  }
  if (clipboardPid_ > 0) {
    int status = 0;
    const pid_t ended = ::waitpid(clipboardPid_, &status, WNOHANG);
    if (ended == clipboardPid_ || (ended < 0 && errno == ECHILD)) {
      clipboardPid_ = -1;
      if (clipboardWatchInFd_ >= 0) {
        ::close(clipboardWatchInFd_);
        clipboardWatchInFd_ = -1;
      }
    }
  }
  const bool confChanged = refreshSyncSettings();
  if (!syncSettings_.clipboard || syncSettings_.mode == "none") {
    clipboardInit_ = false;
    stopClipboardWatcher();
    return true;
  }
  // sync.conf 刚改过（换账号/模式/密码），立刻重启监听进程使新配置立即生效
  if (confChanged && clipboardPid_ > 0) {
    stopClipboardWatcher();
  }
  ensureClipboardWatcher();
  if (auto *clipAddon = instance_->addonManager().addon("clipboard", true)) {
    const std::string current =
        clipAddon->call<fcitx::IClipboard::clipboard>(focusedIc());
    if (!clipboardInit_) {
      lastClipboard_ = current;
      clipboardInit_ = true;
    } else if (current != lastClipboard_) {
      lastClipboard_ = current;
      if (!current.empty() && current.size() <= 80000) {
        signalClipboardPush(current);
      }
    }
  }
  return true;
}

void ZheGuangEngine::ensureClipboardWatcher() {
  if (clipboardPid_ > 0 && clipboardWatchInFd_ >= 0) {
    return;
  }
  // 等上一轮刚关掉的监听进程退出后再起新的，避免双进程同时读写 state
  if (stoppingClipboardPid_ > 0) {
    int status = 0;
    const pid_t ended = ::waitpid(stoppingClipboardPid_, &status, WNOHANG);
    if (ended == stoppingClipboardPid_ || (ended < 0 && errno == ECHILD)) {
      stoppingClipboardPid_ = -1;
    } else {
      return;
    }
  }
  const int64_t now = zg::monotonicMs();
  if (clipboardLastSpawnMs_ > 0 &&
      now - clipboardLastSpawnMs_ < kClipboardRestartCooldownMs) {
    return;
  }
  const std::string binary = zg::syncBinaryPath();
  if (binary.empty()) {
    return;
  }
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) {
    return;
  }
  clipboardLastSpawnMs_ = now;
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::close(fds[1]);
    ::setsid();
    ::dup2(fds[0], STDIN_FILENO);
    if (fds[0] > STDIN_FILENO) {
      ::close(fds[0]);
    }
    const int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDOUT_FILENO);
      ::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        ::close(devnull);
      }
    }
    ::execl(binary.c_str(), "zheguang-sync", "clipboard-watch",
            static_cast<char *>(nullptr));
    ::_exit(127);
  }
  ::close(fds[0]);
  if (pid < 0) {
    ::close(fds[1]);
    return;
  }
  const int flags = ::fcntl(fds[1], F_GETFL, 0);
  ::fcntl(fds[1], F_SETFL, flags | O_NONBLOCK);
  clipboardWatchInFd_ = fds[1];
  clipboardPid_ = pid;
}

void ZheGuangEngine::signalClipboardPush(const std::string &text) {
  ensureClipboardWatcher();
  if (clipboardWatchInFd_ < 0) {
    return;
  }
  const std::string cmd =
      text.size() <= kInlinePushMaxBytes ? ("PUSH " + encodeBase64(text) + "\n") : "PUSH\n";
  const ssize_t written = ::write(clipboardWatchInFd_, cmd.data(), cmd.size());
  if (written < 0) {
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      stopClipboardWatcher();
    }
  } else if (static_cast<size_t>(written) < cmd.size()) {
    // 非阻塞管道只写了一半时，重启连接避免残行
    stopClipboardWatcher();
  }
}

void ZheGuangEngine::stopClipboardWatcher() {
  if (clipboardWatchInFd_ >= 0) {
    ::close(clipboardWatchInFd_);
    clipboardWatchInFd_ = -1;
  }
  if (clipboardPid_ > 0) {
    int status = 0;
    const pid_t ended = ::waitpid(clipboardPid_, &status, WNOHANG);
    if (ended == 0) {
      // 管道关闭后 JVM 会毫秒级退出，先记下 pid 等下一次 tick 回收，避免重启撞车
      if (stoppingClipboardPid_ > 0) {
        ::waitpid(stoppingClipboardPid_, &status, WNOHANG);
      }
      stoppingClipboardPid_ = clipboardPid_;
    }
    clipboardPid_ = -1;
  }
}

void ZheGuangEngine::flushCommit(InputContext *ic, ZheGuangState *state) {
  // selectCandidate 之后 rime 已经把 input 清空了，词面的音节边界只能用上屏前那份
  const std::string code = state->spelledInput;
  const std::string committed = engine().commit(state->session);
  if (!committed.empty()) {
    // 攒下的大写字母按它当初的位置夹进词面
    const std::string out = zg::splitByLiterals(committed, code, state->literals,
                                                doublePinyinSchema_);
    ic->commitString(out);
    state->lastCommittedChunk += out;
    state->smartPunct.onTextCommitted(out);
    recordCommit(committed, true);
    const std::string litText = zg::literalsText(state->literals);
    if (!litText.empty()) {
      recordCommit(litText, false);
    }
    state->literals.clear();
  }
}

void ZheGuangEngine::update(InputContext *ic, ZheGuangState *state) {
  auto &panel = ic->inputPanel();
  if (!state->englishWord.empty()) {
    state->assembled = zg::englishWordCandidates(
        state->englishWord, std::max(settings_.candidateLimit, 40));
    state->spelledInput = state->englishWord;
    const zg::CandidateCursor clamped = zg::clampCandidateCursor(
        {state->page, state->highlighted},
        static_cast<int>(state->assembled.size()), settings_.pageSize);
    state->page = clamped.page;
    state->highlighted = clamped.highlighted;
    setPreeditDisplay(ic, state->englishWord);
    auto candidateList = std::make_unique<CommonCandidateList>();
    candidateList->setPageSize(256);
    candidateList->setLayoutHint(candidateLayoutHint());
    std::vector<std::string> labels;
    const int begin = state->page * settings_.pageSize;
    const int end = std::min<int>(static_cast<int>(state->assembled.size()),
                                  begin + settings_.pageSize);
    for (int i = begin; i < end; ++i) {
      const auto &candidate = state->assembled[static_cast<size_t>(i)];
      Text text;
      text.append(candidate.text);
      Text comment;
      const int slot = i;
      candidateList->append<ZheGuangCandidateWord>(
          text, comment, candidate.text, candidate.index,
          [this, slot](InputContext *context) { queueSelect(context, slot); });
      labels.push_back(formatCandidateLabel(kSelectorBase + (i - begin)));
    }
    candidateList->setLabels(labels);
    if (candidateList->size() > 0) {
      setCandidateCursor(candidateList.get(), state->highlighted);
#if ZG_HAS_FCITX_CANDIDATE_ACTION
      auto icRef = ic->watch();
      candidateList->setActionableImpl(
          std::make_unique<ZheGuangCandidateActions>(
              [this, icRef](const std::string &word, int rimeIndex, int id) {
                queueCandidateAction(icRef, word, rimeIndex, id);
              }));
#endif
      panel.setCandidateList(std::move(candidateList));
    } else {
      panel.setCandidateList(nullptr);
    }
    applyHorizontalSkinRowGuard(
        ic, true,
        panel.candidateList() != nullptr && panel.candidateList()->size() > 0);
    ic->updatePreedit();
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    return;
  }
  const std::string input = engine().input(state->session);
  if (!input.empty()) {
    // 预留下一页所需条数；用户翻页接近末尾且引擎还有更多候选时自动扩容，保证单字可无限翻页
    const int expected = zg::expectedSyllables(input, doublePinyinSchema_);
    const int baseLimit =
        expected == 1 ? std::max(settings_.candidateLimit, 200)
                      : settings_.candidateLimit;
    if (state->spelledInput != input || state->fetchLimit < baseLimit) {
      state->fetchLimit = baseLimit;
    }
    const int needed = (state->page + 2) * settings_.pageSize;
    zg::RimeSnapshot snapshot;
    size_t prevCount = 0;
    bool firstLoop = true;
    bool demotedApplied = false;
    for (;;) {
      snapshot = engine().snapshot(state->session, state->fetchLimit);
      zg::Candidates raw;
      raw.reserve(snapshot.candidates.size());
      for (const auto &item : snapshot.candidates) {
        zg::Candidate candidate;
        candidate.text = item.text;
        candidate.comment = item.comment;
        candidate.index = item.index;
        raw.push_back(candidate);
      }
      zg::AssembleOptions options = assembleOptions(input);
      options.hasNativeCorrection = snapshot.hasNativeCorrection;
      // 用户词置顶：按气泡里还没选的那段编码查，已选的字不能算进去
      const std::set<std::string> fuzzyIds =
          settings_.fuzzyEnabled ? settings_.fuzzyRules : std::set<std::string>{};
      const std::string activeCode = zg::appendedCode(snapshot.preedit, input);
      const std::string currentSchema = engine().currentSchema(state->session);
      options.schema = currentSchema;
      options.uncommittedInput = activeCode;
      options.fuzzyRules = fuzzyIds;
      options.priorityWords = zg::UserWords::instance().priorityFor(
          activeCode, currentSchema, fuzzyIds);
      if (settings_.mixedInput) {
        options.learnedEnglish = zg::EnglishLearned::instance().candidates(
            zg::asciiLetters(activeCode));
      }
      options.demoted = state->demote.activeDemoted();
      demotedApplied = false;
      options.demotedApplied = &demotedApplied;
      zg::Candidates nextAssembled = zg::assemble(
          raw, input, options,
          [this](const std::string &code) { return probeCandidates(code); });
      const bool hitLimit =
          static_cast<int>(snapshot.candidates.size()) >= state->fetchLimit;
      const bool grew = firstLoop || nextAssembled.size() > prevCount;
      prevCount = nextAssembled.size();
      firstLoop = false;
      state->assembled = std::move(nextAssembled);
      if (!hitLimit ||
          static_cast<int>(state->assembled.size()) >= needed) {
        break;
      }
      // 翻倍读取后有效候选没再增长：单音节或已进入单字段说明单字全部读完，其余只剩被裁剪的超长词
      const int activeExpected =
          zg::expectedSyllables(activeCode, doublePinyinSchema_);
      const bool hasSingle = std::any_of(
          state->assembled.begin(), state->assembled.end(),
          [](const zg::Candidate &item) {
            return zg::utf8Length(item.text) == 1 &&
                   zg::hanCount(item.text) == 1;
          });
      if (!grew &&
          (activeExpected <= 1 || hasSingle || state->fetchLimit >= 4096)) {
        break;
      }
      state->fetchLimit *= 2;
    }
    state->demote.setApplied(demotedApplied);
    state->spelledInput = input;
    const zg::CandidateCursor clamped = zg::clampCandidateCursor(
        {state->page, state->highlighted},
        static_cast<int>(state->assembled.size()), settings_.pageSize);
    state->page = clamped.page;
    state->highlighted = clamped.highlighted;

    bool selected = false;
    const std::string display =
        composingDisplay(state, snapshot, input, &selected);
    // 已选片段被退格或换方案撤掉时，攒下的学习状态一起清掉
    if (!selected) {
      clearPicked(state);
    }
    setPreeditDisplay(ic, display);

    auto candidateList = std::make_unique<CommonCandidateList>();
    candidateList->setPageSize(256);
    candidateList->setLayoutHint(candidateLayoutHint());
    std::vector<std::string> labels;
    const int begin = state->page * settings_.pageSize;
    const int end = std::min<int>(static_cast<int>(state->assembled.size()),
                                  begin + settings_.pageSize);
    for (int i = begin; i < end; ++i) {
      const auto &candidate = state->assembled[static_cast<size_t>(i)];
      Text text;
      text.append(candidate.text);
      Text comment;
      if (settings_.showPinyin && !candidate.comment.empty()) {
        comment.append(candidate.comment);
      }
      const int slot = i;
      candidateList->append<ZheGuangCandidateWord>(
          text, comment, candidate.text, candidate.index,
          [this, slot](InputContext *context) { queueSelect(context, slot); });
      labels.push_back(formatCandidateLabel(kSelectorBase + (i - begin)));
    }
    candidateList->setLabels(labels);
    if (candidateList->size() > 0) {
      // 光标默认是 -1（谁都不高亮）；按当前页高亮下标设置光标
      setCandidateCursor(candidateList.get(), state->highlighted);
#if ZG_HAS_FCITX_CANDIDATE_ACTION
      auto icRef = ic->watch();
      candidateList->setActionableImpl(
          std::make_unique<ZheGuangCandidateActions>(
              [this, icRef](const std::string &word, int rimeIndex, int id) {
                queueCandidateAction(icRef, word, rimeIndex, id);
              }));
#endif
      panel.setCandidateList(std::move(candidateList));
    } else {
      panel.setCandidateList(nullptr);
    }
    applyHorizontalSkinRowGuard(
        ic, true,
        panel.candidateList() != nullptr && panel.candidateList()->size() > 0);
    ic->updatePreedit();
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    return;
  }

  if (!state->literals.empty()) {
    // 没有编码、气泡里只有攒下的原文：把这段原文画出来，候选栏收起来
    const std::string display = zg::insertLiterals(input, state->literals);
    setPreeditDisplay(ic, display);
    panel.setCandidateList(nullptr);
    state->assembled.clear();
    state->page = 0;
    state->highlighted = 0;
    applyHorizontalSkinRowGuard(ic, true, false);
    ic->updatePreedit();
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    return;
  }

  // 不在组字：没有候选，把候选栏收起来
  state->assembled.clear();
  state->page = 0;
  state->highlighted = 0;
  state->fetchLimit = 0;
  state->spelledInput.clear();
  state->literals.clear();
  clearPicked(state);
  setPreeditDisplay(ic, "");
  panel.setCandidateList(nullptr);
  applyHorizontalSkinRowGuard(ic, false, false);
  ic->updatePreedit();
  ic->updateUserInterface(UserInterfaceComponent::InputPanel);
}

void ZheGuangEngine::queueSelect(InputContext *ic, int slot) {
  InputContext *target = resolveIc(ic);
  if (target == nullptr) {
    return;
  }
  // select() 是在候选列表内部被调用的，同步重建列表会把正在执行的那颗候选一起析构掉，
  // 所以这里只排一个 defer 事件，等这一轮事件循环回去之后再选。
  // 必须保存返回的 EventSource，丢弃会在本句结束时立刻析构并取消回调。
  auto reference = target->watch();
  pendingSelect_ = instance_->eventLoop().addDeferEvent(
      [this, reference, slot](EventSource *) -> bool {
        auto *context = reference.get();
        if (context != nullptr) {
          try {
            selectSlot(context, nullptr, slot);
          } catch (const std::exception &error) {
            FCITX_ERROR() << "晢珖：选词时出错 " << error.what();
          } catch (...) {
            FCITX_ERROR() << "晢珖：选词时出现未知错误";
          }
        }
        return false;  // 一次性事件，跑完就停用
      });
}

void ZheGuangEngine::queueCandidateAction(
    const TrackableObjectReference<InputContext> &icRef,
    const std::string &word, int rimeIndex, int id) {
  pendingCandidateAction_ = instance_->eventLoop().addDeferEvent(
      [this, icRef, word, rimeIndex, id](EventSource *) -> bool {
        auto *context = icRef.get();
        if (context != nullptr) {
          try {
            performCandidateAction(context, word, rimeIndex, id);
          } catch (const std::exception &error) {
            FCITX_ERROR() << "晢珖：处理候选菜单时出错 " << error.what();
          } catch (...) {
            FCITX_ERROR() << "晢珖：处理候选菜单时出现未知错误";
          }
        }
        pendingCandidateAction_.reset();
        return false;
      });
}

void ZheGuangEngine::performCandidateAction(InputContext *ic,
                                            const std::string &word,
                                            int rimeIndex, int id) {
  if (ic == nullptr || id != kCandidateActionDelete) {
    return;
  }
  auto *state = ic->propertyFor(stateFactory_.get());
  if (state == nullptr ||
      (state->englishWord.empty() &&
       (state->session == 0 || engine().input(state->session).empty()))) {
    return;
  }
  const CandidateDeleteKind kind = classifyCandidateForDelete(word);
  if (!kind.actionable) {
    return;
  }
  if (kind.isEnglishLearned) {
    zg::EnglishLearned::instance().remove(word, /*persist=*/true);
  }
  if (kind.isUserWord) {
    if (kind.blockable) {
      blockWord(kind.target);
    }
    if (rimeIndex >= 0) {
      engine().deleteCandidate(state->session, rimeIndex);
    }
    zg::UserWords::instance().remove(kind.target, /*persist=*/true);
    if (word != kind.target) {
      zg::UserWords::instance().remove(word, /*persist=*/true);
    }
  } else if (kind.blockable) {
    blockWord(kind.target);
  }
  state->fetchLimit = 0;
  update(ic, state);
}

void ZheGuangEngine::blockWord(const std::string &word) {
  if (word.empty()) {
    return;
  }
  if (std::find(settings_.blockedWords.begin(), settings_.blockedWords.end(),
                word) == settings_.blockedWords.end()) {
    settings_.blockedWords.push_back(word);
    saveSettings();
  }
}

void ZheGuangEngine::reviveBlocked(const std::string &text) {
  if (settings_.blockedWords.empty() || text.empty()) {
    return;
  }
  const std::string target = zg::HanVariant::instance().toSimplified(text);
  if (!isDeletableWord(target)) {
    return;
  }
  auto it = std::find(settings_.blockedWords.begin(),
                      settings_.blockedWords.end(), target);
  if (it != settings_.blockedWords.end()) {
    settings_.blockedWords.erase(it);
    saveSettings();
  }
}

void ZheGuangEngine::commitFirstCandidate(InputContext *ic,
                                          ZheGuangState *state) {
  if (ic == nullptr || state == nullptr) {
    return;
  }
  if (!state->englishWord.empty()) {
    const int pageSize = std::max(1, settings_.pageSize);
    const int slot = state->assembled.empty()
                         ? 0
                         : std::clamp(state->page * pageSize + state->highlighted,
                                      0,
                                      static_cast<int>(state->assembled.size()) - 1);
    const std::string text =
        !state->assembled.empty()
            ? state->assembled[static_cast<size_t>(slot)].text
            : state->englishWord;
    ic->commitString(text);
    state->lastCommittedChunk += text;
    state->smartPunct.onTextCommitted(text);
    recordCommit(text, true);
    if (zg::EnglishLearned::isPureEnglish(text)) {
      zg::EnglishLearned::instance().learn(text);
    }
    state->demote.onNonTopCommit();
    state->directEnglish.reset();
    state->englishWord.clear();
    state->assembled.clear();
    state->page = 0;
    state->highlighted = 0;
    state->fetchLimit = 0;
    state->spelledInput.clear();
    state->literals.clear();
    clearPicked(state);
    ic->inputPanel().reset();
    ic->updatePreedit();
    return;
  }
  if (state->assembled.empty()) {
    return;
  }
  const int pageSize = std::max(1, settings_.pageSize);
  const int slot = std::clamp(state->page * pageSize + state->highlighted, 0,
                              static_cast<int>(state->assembled.size()) - 1);
  const zg::Candidate first = state->assembled[static_cast<size_t>(slot)];
  state->spelledInput = engine().input(state->session);
  bool splitWord = false;
  const std::string trailing =
      tailLiteralsOf(state->spelledInput, state->literals, &splitWord);
  if (first.index >= 0) {
    engine().selectCandidate(state->session, first.index);
  } else {
    // 注入的候选不在 rime 候选里：已选的字和攒下的原文都要跟着出去
    const std::string full = injectedText(state->session, first.text, state->literals);
    ic->commitString(full);
    state->lastCommittedChunk += full;
    state->smartPunct.onTextCommitted(full);
    recordCommit(first.text, true);
    const std::string litText = zg::literalsText(state->literals);
    if (!litText.empty()) {
      recordCommit(litText, false);
    }
    state->literals.clear();
    engine().clearComposition(state->session);
  }
  flushCommit(ic, state);
  if (first.index >= 0 && state->session != 0 &&
      !engine().input(state->session).empty()) {
    engine().commitComposition(state->session);
    flushCommit(ic, state);
    if (!engine().input(state->session).empty()) {
      engine().clearComposition(state->session);
    }
  }
  reviveBlocked(state->pickedText + first.text);
  if (!splitWord && state->pickedText.empty() &&
      zg::EnglishLearned::isPureEnglish(first.text)) {
    zg::EnglishLearned::instance().learn(first.text);
  }
  state->directEnglish.reset();
  if (slot == 0 && !splitWord && !first.text.empty()) {
    state->demote.onTopCommit(first.text, trailing);
  } else {
    state->demote.onNonTopCommit();
  }
  state->assembled.clear();
  state->page = 0;
  state->highlighted = 0;
  state->fetchLimit = 0;
  state->spelledInput.clear();
  state->literals.clear();
  clearPicked(state);
  ic->inputPanel().reset();
  ic->updatePreedit();
}

bool ZheGuangEngine::selectSlot(InputContext *ic, ZheGuangState *state,
                                int slot) {
  if (ic == nullptr) {
    return false;
  }
  auto *current = ic->propertyFor(stateFactory_.get());
  ZheGuangState *active = state != nullptr ? state : current;
  if (slot < 0 || slot >= static_cast<int>(active->assembled.size())) {
    return false;
  }
  if (!active->englishWord.empty()) {
    const std::string text =
        active->assembled[static_cast<size_t>(slot)].text;
    ic->commitString(text);
    active->lastCommittedChunk += text;
    active->smartPunct.onTextCommitted(text);
    recordCommit(text, true);
    if (zg::EnglishLearned::isPureEnglish(text)) {
      zg::EnglishLearned::instance().learn(text);
    }
    active->demote.onNonTopCommit();
    active->directEnglish.reset();
    active->englishWord.clear();
    active->assembled.clear();
    active->page = 0;
    active->highlighted = 0;
    active->fetchLimit = 0;
    active->spelledInput.clear();
    active->literals.clear();
    clearPicked(active);
    ic->inputPanel().reset();
    ic->updatePreedit();
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    return true;
  }
  // slot 是装配后列表里的绝对序号（按键那边已按当前页换算过）
  const zg::Candidate candidate = active->assembled[static_cast<size_t>(slot)];
  const std::string selectedPinyin = pinyinOfComment(candidate.comment);
  active->spelledInput = engine().input(active->session);
  bool splitWord = false;
  const std::string trailing =
      tailLiteralsOf(active->spelledInput, active->literals, &splitWord);
  const std::string currentSchema = engine().currentSchema(active->session);
  if (candidate.index >= 0) {
    engine().selectCandidate(active->session, candidate.index);
  } else {
    // 注入的候选不在 rime 候选里：已选的字和攒下的原文都要跟着出去
    const std::string full =
        injectedText(active->session, candidate.text, active->literals);
    ic->commitString(full);
    active->lastCommittedChunk += full;
    active->smartPunct.onTextCommitted(full);
    recordCommit(candidate.text, true);
    const std::string litText = zg::literalsText(active->literals);
    if (!litText.empty()) {
      recordCommit(litText, false);
    }
    active->literals.clear();
    engine().clearComposition(active->session);
  }
  flushCommit(ic, active);
  if (engine().input(active->session).empty()) {
    const bool hadPicked = !active->pickedText.empty();
    reviveBlocked(active->pickedText + candidate.text);
    if (hadPicked) {
      if (!selectedPinyin.empty()) {
        std::string composed = active->pickedText + candidate.text;
        std::string composedPinyin = active->pickedPinyin;
        if (!composedPinyin.empty()) {
          composedPinyin.push_back(' ');
        }
        composedPinyin += selectedPinyin;
        zg::UserWords::instance().learnPinyin(
            composed, composedPinyin, /*wasFirstSlot=*/false, /*persist=*/true);
      }
      if (isHanWord(candidate.text) && !selectedPinyin.empty()) {
        zg::UserWords::instance().learnPinyin(
            candidate.text, selectedPinyin, slot == 0, true);
      }
      clearPicked(active);
    } else if (isHanWord(candidate.text) && !selectedPinyin.empty()) {
      if (!zg::UserWords::instance().learnPinyin(
              candidate.text, selectedPinyin, slot == 0, true)) {
        // 注释不是完整拼音（例如自定义短语只给编码）时退回按输入码解析
        zg::UserWords::instance().learn(candidate.text, active->spelledInput,
                                        currentSchema, slot == 0);
      }
    } else {
      zg::UserWords::instance().learn(candidate.text, active->spelledInput,
                                      currentSchema, slot == 0);
    }
    if (!splitWord && !hadPicked &&
        zg::EnglishLearned::isPureEnglish(candidate.text)) {
      zg::EnglishLearned::instance().learn(candidate.text);
    }
    active->directEnglish.reset();
    if (slot == 0 && !splitWord && !candidate.text.empty()) {
      active->demote.onTopCommit(candidate.text, trailing);
    } else {
      active->demote.onNonTopCommit();
    }
    active->assembled.clear();
    active->page = 0;
    active->highlighted = 0;
    active->fetchLimit = 0;
    active->spelledInput.clear();
    active->literals.clear();
    ic->inputPanel().reset();
    ic->updatePreedit();
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
  } else {
    // 部分选字时先把这段文字与拼音攒起来，整串选完再学成一个词
    if (isHanWord(candidate.text) && !selectedPinyin.empty()) {
      appendPicked(active, candidate.text, selectedPinyin);
      if (zg::utf8Length(candidate.text) == 1) {
        zg::UserWords::instance().learnPinyin(
            candidate.text, selectedPinyin, slot == 0, true);
      }
    }
    // 部分选字后候选整批换成剩余编码的，页码与读取上限跟着复位
    active->page = 0;
    active->highlighted = 0;
    active->fetchLimit = 0;
    update(ic, active);
  }
  return true;
}

std::string ZheGuangEngine::composingDisplay(const ZheGuangState *state,
                                             const zg::RimeSnapshot &snapshot,
                                             const std::string &input,
                                             bool *selectedOut) const {
  if (input.empty()) {
    if (selectedOut != nullptr) {
      *selectedOut = false;
    }
    return zg::literalsText(state->literals);
  }
  // 只有部分选字时 preedit 才带汉字；平时按 input 的键位安放大写字母
  bool selected = false;
  for (const std::string &ch : zg::utf8Split(snapshot.preedit)) {
    if (zg::isHan(zg::utf8Codepoint(ch))) {
      selected = true;
      break;
    }
  }
  if (selectedOut != nullptr) {
    *selectedOut = selected;
  }
  const bool latinPreedit =
      !selected && settings_.mixedInput && !readsAsPinyin(input) &&
      !state->assembled.empty() &&
      zg::isLatinText(state->assembled.front().text);
  const std::string formatted = zg::formatPreedit(
      snapshot.preedit, input, doublePinyinSchema_, latinPreedit);
  if (selected) {
    return formatted + zg::literalsText(state->literals);
  }
  return zg::insertLiterals(formatted, state->literals);
}

void ZheGuangEngine::commitPlainAndReset(InputContext *ic, ZheGuangState *state,
                                         const std::string &text) {
  if (state->session != 0) {
    flushCommit(ic, state);
    engine().clearComposition(state->session);
  }
  insertText(ic, text);
  recordCommit(text, false);
  state->demote.onNonTopCommit();
  state->directEnglish.reset();
  state->englishWord.clear();
  state->literals.clear();
  state->spelledInput.clear();
  state->assembled.clear();
  state->page = 0;
  state->highlighted = 0;
  state->fetchLimit = 0;
  clearPicked(state);
  ic->inputPanel().reset();
  ic->updatePreedit();
  ic->updateUserInterface(UserInterfaceComponent::InputPanel);
}

void ZheGuangEngine::commitRaw(InputContext *ic, ZheGuangState *state) {
  if (!state->englishWord.empty()) {
    const std::string text = state->englishWord;
    state->englishWord.clear();
    if (zg::EnglishLearned::isPureEnglish(text)) {
      zg::EnglishLearned::instance().learn(text);
    }
    commitPlainAndReset(ic, state, text);
    return;
  }
  const zg::RimeSnapshot snapshot =
      state->session != 0 ? engine().snapshot(state->session, 1)
                          : zg::RimeSnapshot{};
  // 部分选字时 preedit 里带着已确定的字（如「你hao」），直接用它才对
  bool hasHan = false;
  for (const auto &ch : zg::utf8Split(snapshot.preedit)) {
    if (zg::isHan(zg::utf8Codepoint(ch))) {
      hasHan = true;
      break;
    }
  }
  const std::string rawInput =
      state->session != 0 ? engine().input(state->session) : std::string();
  const std::string basis =
      hasHan && !snapshot.preedit.empty() ? snapshot.preedit : rawInput;
  std::string cleaned;
  for (char ch : basis) {
    if (ch != '\'' && ch != ' ') {
      cleaned.push_back(ch);
    }
  }
  // 组字原文与攒下的大写按位置一起上屏
  const std::string rawOut = zg::insertLiterals(cleaned, state->literals);
  if (!hasHan && state->pickedText.empty()) {
    const std::string learned = state->directEnglish.consumeWithRaw(rawOut);
    if (!learned.empty()) {
      zg::EnglishLearned::instance().learn(learned);
    }
  } else {
    state->directEnglish.reset();
  }
  commitPlainAndReset(ic, state, rawOut);
}

void ZheGuangEngine::commitComposing(InputContext *ic, ZheGuangState *state) {
  if (ic == nullptr || state == nullptr) {
    return;
  }
  if (!state->englishWord.empty()) {
    commitRaw(ic, state);
    return;
  }
  const std::string input =
      state->session != 0 ? engine().input(state->session) : std::string();
  const zg::RimeSnapshot snapshot =
      state->session != 0 ? engine().snapshot(state->session, 1)
                          : zg::RimeSnapshot{};
  const std::string out = composingDisplay(state, snapshot, input);
  commitPlainAndReset(ic, state, out);
}

void ZheGuangEngine::commitPreview(InputContext *ic, ZheGuangState *state) {
  if (ic == nullptr || state == nullptr) {
    return;
  }
  if (!state->assembled.empty()) {
    commitFirstCandidate(ic, state);
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    return;
  }
  if (state->session != 0) {
    const std::string input = engine().input(state->session);
    if (!input.empty()) {
      const zg::RimeSnapshot snapshot = engine().snapshot(state->session, 1);
      if (!snapshot.commitPreview.empty()) {
        state->spelledInput = input;
        if (engine().commitComposition(state->session)) {
          flushCommit(ic, state);
          if (engine().input(state->session).empty()) {
            state->assembled.clear();
            state->page = 0;
            state->highlighted = 0;
            state->fetchLimit = 0;
            state->spelledInput.clear();
            state->literals.clear();
            clearPicked(state);
            ic->inputPanel().reset();
            ic->updatePreedit();
            ic->updateUserInterface(UserInterfaceComponent::InputPanel);
            return;
          }
        }
      }
    }
  }
  commitRaw(ic, state);
}

void ZheGuangEngine::clearComposition(InputContext *ic, ZheGuangState *state) {
  flushCommit(ic, state);
  engine().clearComposition(state->session);
  state->demote.clearPending();
  state->directEnglish.reset();
  state->englishWord.clear();
  state->literals.clear();
  state->spelledInput.clear();
  state->assembled.clear();
  state->page = 0;
  state->highlighted = 0;
  state->fetchLimit = 0;
  clearPicked(state);
  ic->inputPanel().reset();
  ic->updatePreedit();
  ic->updateUserInterface(UserInterfaceComponent::InputPanel);
}

void ZheGuangEngine::handlePunctuation(InputContext *ic, ZheGuangState *state,
                                       uint32_t sym) {
  const bool hasSession = state != nullptr && state->session != 0;
  // 英文模式（ascii_mode）下标点原样上屏：不转中文、也不做成对补全
  const bool asciiMode =
      hasSession && engine().getOption(state->session, "ascii_mode");
  const bool composing =
      (state != nullptr && !state->englishWord.empty()) ||
      (hasSession && !engine().input(state->session).empty());
  bool committedFirst = false;
  std::string justCommitted;
  if (state != nullptr) {
    state->lastCommittedChunk.clear();
  }
  if (composing || !state->literals.empty()) {
    // 组字中（或气泡里只有攒下的原文时）打标点：先把词落定，再补标点
    if (!state->assembled.empty()) {
      commitFirstCandidate(ic, state);
      committedFirst = true;
    } else {
      commitRaw(ic, state);
    }
    if (state != nullptr) {
      justCommitted = state->lastCommittedChunk;
    }
  } else if (state != nullptr) {
    const std::string flushed = state->directEnglish.onKeySym(sym);
    if (!flushed.empty()) {
      zg::EnglishLearned::instance().learn(flushed);
    }
  }
  const std::string symbol(1, static_cast<char>(sym));
  std::vector<std::string> surroundingChars;
  size_t surroundingCursor = 0;
  bool surroundingValid = false;
  std::string surroundingPrev;
  if (const auto &surrounding = ic->surroundingText(); surrounding.isValid()) {
    surroundingValid = true;
    surroundingChars = zg::utf8Split(surrounding.text());
    surroundingCursor = surrounding.cursor();
    if (surroundingCursor > 0 && surroundingCursor <= surroundingChars.size()) {
      surroundingPrev = surroundingChars[surroundingCursor - 1];
    }
  }
  const std::string jumpTarget =
      sym == '"' ? "”"
                 : (sym == '\'' ? "’" : zg::convertPunctuation(symbol, true));
  if (!asciiMode && settings_.chinesePunct &&
      zg::isClosingPunct(jumpTarget) &&
      surroundingCursor < surroundingChars.size() &&
      surroundingChars[surroundingCursor] == jumpTarget) {
    // 光标后正好是这个右半边：只把光标跳过去，不再插入
    if (state != nullptr) {
      state->smartPunct.onPunctuationCommitted(jumpTarget);
      if (committedFirst) {
        state->demote.appendTrailing(jumpTarget);
      } else {
        state->demote.onNonTopCommit();
      }
    }
    ic->forwardKey(Key(FcitxKey_Right));
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    return;
  }
  // 英文或数字后的常见标点自动保持半角（如 www. / 11.23 / 1,000 / http:）；
  // 若用户刚退格删除了自动半角标点，则抑制本次自动转换、恢复中文标点。
  const bool suppressQuoteHalf =
      (sym == '\'' && !settings_.autoPair && state != nullptr &&
       state->closeSingleQuote);
  const bool keepHalf =
      !asciiMode && settings_.chinesePunct && !suppressQuoteHalf &&
      (state != nullptr
           ? state->smartPunct.shouldKeepHalf(sym, justCommitted,
                                              surroundingValid, surroundingPrev)
           : (zg::isContextAsciiPunct(sym) &&
              zg::endsWithAsciiAlphaNum(!justCommitted.empty()
                                            ? justCommitted
                                            : surroundingPrev)));
  zg::PunctuationResult output = zg::punctuationOutput(
      symbol, asciiMode || keepHalf, settings_.chinesePunct, settings_.autoPair);
  if (state != nullptr && !asciiMode && !keepHalf && settings_.chinesePunct &&
      !settings_.autoPair) {
    if (sym == '"') {
      output.text = state->closeDoubleQuote ? "”" : "“";
      state->closeDoubleQuote = !state->closeDoubleQuote;
    } else if (sym == '\'') {
      output.text = state->closeSingleQuote ? "’" : "‘";
      state->closeSingleQuote = !state->closeSingleQuote;
    }
  }
  if (settings_.fullShape && !keepHalf) {
    output.text = zg::toFullWidth(output.text);
  }
  insertText(ic, output.text);
  recordCommit(output.text, false);
  if (state != nullptr) {
    if (committedFirst) {
      state->demote.appendTrailing(output.text);
    } else {
      state->demote.onNonTopCommit();
    }
  }
  ic->updateUserInterface(UserInterfaceComponent::InputPanel);
}

void ZheGuangEngine::toggleOption(InputContext *ic, ZheGuangState *state,
                                  const std::string &name) {
  if (!state->session) {
    return;
  }
  const bool value = !engine().getOption(state->session, name);
  engine().setOption(state->session, name, value);
  if (name == "ascii_mode") {
    asciiMode_ = value;
    state->demote.reset();
    state->smartPunct.clearSuppression();
  }
  ic->updateUserInterface(UserInterfaceComponent::InputPanel);
}

void ZheGuangEngine::toggleAsciiModeByShortcut(InputContext *ic,
                                               ZheGuangState *state) {
  // 切语言前先把打了一半的编码和攒下的原文落字，否则会续进旧组字
  if (!state->englishWord.empty() || !engine().input(state->session).empty() ||
      !state->literals.empty()) {
    commitRaw(ic, state);
  }
  toggleOption(ic, state, "ascii_mode");
  state->page = 0;
  state->highlighted = 0;
  update(ic, state);
  updateStatusArea(ic);
  instance_->showInputMethodInformation(ic);
}

void ZheGuangEngine::toggleFullShapeByShortcut(InputContext *ic,
                                               ZheGuangState *state) {
  settings_.fullShape = !settings_.fullShape;
  saveSettings();
  if (state->session != 0) {
    engine().setOption(state->session, "full_shape", settings_.fullShape);
  }
  state->demote.reset();
  update(ic, state);
  updateStatusArea(ic);
  instance_->showInputMethodInformation(ic);
}

void ZheGuangEngine::toggleChinesePunctByShortcut(InputContext *ic,
                                                  ZheGuangState *state) {
  settings_.chinesePunct = !settings_.chinesePunct;
  saveSettings();
  state->demote.reset();
  updateStatusArea(ic);
  instance_->showInputMethodInformation(ic);
}

void ZheGuangEngine::keyEvent(const InputMethodEntry &entry, KeyEvent &event) {
  FCITX_UNUSED(entry);
  try {
    handleKeyEvent(event);
  } catch (const std::exception &error) {
    // 插件里抛出去会让整个输入法进程退出，这里吞掉并留日志
    FCITX_ERROR() << "晢珖：处理按键时出错 " << error.what();
  } catch (...) {
    FCITX_ERROR() << "晢珖：处理按键时出现未知错误";
  }
}

void ZheGuangEngine::handleKeyEvent(KeyEvent &event) {
  noteActivity();
  maybeReloadSettings();
  if (event.isRelease()) {
    // 单按修饰键切中英：抬起时还没有别的键按过才算单击
    if (tapModSym_ != 0 && event.key().sym() == tapModSym_) {
      const uint32_t releasedSym = tapModSym_;
      tapModSym_ = 0;
      const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - tapModPressedAt_)
                            .count();
      auto *ic = event.inputContext();
      auto *state = ic->propertyFor(stateFactory_.get());
      // 短按才算「单击修饰键」，按住不放是要打大写或组合键
      if (held <= 500 &&
          zg::matchesSoloModifierTapX11(settings_.asciiModeShortcut,
                                        releasedSym) &&
          ensureSession(state)) {
        toggleAsciiModeByShortcut(ic, state);
        event.filterAndAccept();
      }
    }
    return;
  }
  auto *ic = event.inputContext();
  auto *state = ic->propertyFor(stateFactory_.get());
  if (!ensureSession(state)) {
    return;
  }
  // 非组字时按会话检查部署代次、配置代次与实际方案，防止多窗口或部署后漂移回全拼
  if (state->englishWord.empty() && engine().input(state->session).empty() &&
      state->literals.empty()) {
    if (syncSessionSchema(state, "key")) {
      state->page = 0;
      state->highlighted = 0;
    }
  }
  const Key key = event.key();
  const uint32_t sym = key.sym();
  const KeyStates states = key.states();
  const bool ctrl = states.test(KeyState::Ctrl);
  const bool alt = states.test(KeyState::Alt);
  const bool super = states.test(KeyState::Super);
  const bool shift = states.test(KeyState::Shift);

  // 单按修饰键（Shift / Ctrl）按下追踪，必须先于组合键分支以免 Ctrl 按下被提前 return
  if (sym == FcitxKey_Shift_L || sym == FcitxKey_Shift_R) {
    if (ctrl || alt || super) {
      tapModSym_ = 0;
    } else if (tapModSym_ == 0) {
      tapModSym_ = sym;
      tapModPressedAt_ = std::chrono::steady_clock::now();
    } else if (tapModSym_ != sym) {
      tapModSym_ = 0;
    }
    return;
  }
  if (sym == FcitxKey_Control_L || sym == FcitxKey_Control_R) {
    if (shift || alt || super) {
      tapModSym_ = 0;
    } else if (tapModSym_ == 0) {
      tapModSym_ = sym;
      tapModPressedAt_ = std::chrono::steady_clock::now();
    } else if (tapModSym_ != sym) {
      tapModSym_ = 0;
    }
    return;
  }
  tapModSym_ = 0;

  const bool composingForPaging =
      !state->englishWord.empty() || !engine().input(state->session).empty() ||
      !state->literals.empty();
  if (composingForPaging) {
    if (zg::matchesPagingShortcutListX11(settings_.pagePrevShortcuts, ctrl, alt,
                                         shift, super, sym)) {
      if (state->page > 0) {
        --state->page;
        state->highlighted = 0;
        update(ic, state);
      }
      event.filterAndAccept();
      return;
    }
    if (zg::matchesPagingShortcutListX11(settings_.pageNextShortcuts, ctrl, alt,
                                         shift, super, sym)) {
      if ((state->page + 1) * settings_.pageSize <
          static_cast<int>(state->assembled.size())) {
        ++state->page;
        state->highlighted = 0;
        update(ic, state);
      }
      event.filterAndAccept();
      return;
    }
  }

  // 开关类组合键（以及 Shift+Space）自己拦下来，其余带修饰的组合都让路
  const bool isShiftSpace = !ctrl && !alt && !super && shift && sym == FcitxKey_space;
  if (ctrl || alt || super || isShiftSpace) {
    if (zg::matchesShortcutX11(settings_.asciiModeShortcut, ctrl, alt, shift,
                               super, sym)) {
      toggleAsciiModeByShortcut(ic, state);
      event.filterAndAccept();
      return;
    }
    if (zg::matchesShortcutX11(settings_.traditionalShortcut, ctrl, alt,
                               shift, super, sym)) {
      const bool traditional = !engine().getOption(state->session, "traditional");
      engine().setOption(state->session, "traditional", traditional);
      // 记进设置，换输入框、重开键盘都还是这个字形
      settings_.traditional = traditional;
      saveSettings();
      probeCacheKey_.clear();
      probeCacheValue_.clear();
      if (probeSession_ != 0) {
        engine().setOption(probeSession_, "traditional", traditional);
      }
      state->demote.reset();
      update(ic, state);
      updateStatusArea(ic);
      instance_->showInputMethodInformation(ic);
      event.filterAndAccept();
      return;
    }
    if (zg::matchesShortcutX11(settings_.fullShapeShortcut, ctrl, alt, shift,
                               super, sym)) {
      toggleFullShapeByShortcut(ic, state);
      event.filterAndAccept();
      return;
    }
    if (zg::matchesShortcutX11(settings_.chinesePunctShortcut, ctrl, alt, shift,
                               super, sym)) {
      toggleChinesePunctByShortcut(ic, state);
      event.filterAndAccept();
      return;
    }
    if ((!state->englishWord.empty() || !engine().input(state->session).empty()) &&
        !state->assembled.empty()) {
      const std::string &delSpec = settings_.deleteCandidateShortcut;
      bool matchedDelete = false;
      int localIndex = 0;
      if (delSpec == "both" || delSpec == "ctrl_digits") {
        if (ctrl && !alt && !super && !shift) {
          if (sym >= FcitxKey_1 && sym <= FcitxKey_9) {
            matchedDelete = true;
            localIndex = static_cast<int>(sym - FcitxKey_1);
          } else if (delSpec == "both" && sym == FcitxKey_Delete) {
            matchedDelete = true;
            if (auto candList = ic->inputPanel().candidateList()) {
              if (candList->cursorIndex() >= 0) {
                localIndex = candList->cursorIndex();
              }
            }
          }
        }
      } else if (zg::matchesShortcutX11(delSpec, ctrl, alt, shift, super, sym)) {
        matchedDelete = true;
        if (auto candList = ic->inputPanel().candidateList()) {
          if (candList->cursorIndex() >= 0) {
            localIndex = candList->cursorIndex();
          }
        }
      }
      if (matchedDelete) {
        if (localIndex >= 0 && localIndex < settings_.pageSize) {
          const int slot = state->page * settings_.pageSize + localIndex;
          if (slot >= 0 && slot < static_cast<int>(state->assembled.size())) {
            const auto cand = state->assembled[static_cast<size_t>(slot)];
            performCandidateAction(ic, cand.text, cand.index,
                                   kCandidateActionDelete);
          }
        }
        event.filterAndAccept();
        return;
      }
    }
    if (ctrl || alt || super) {
      if (ctrl && !alt && !super && sym == FcitxKey_BackSpace &&
          engine().input(state->session).empty() &&
          state->literals.empty()) {
        // Ctrl+Backspace 整词删除：直接把刚上屏的首位词记为已退掉，并抑制下一次自动英文标点
        state->demote.onBackspaceWholeWord();
        state->smartPunct.onBackspace();
      } else if (!isModifierKey(sym)) {
        state->demote.reset();
        state->smartPunct.reset();
        state->directEnglish.reset();
      }
      return;
    }
  }

  const std::string input = engine().input(state->session);
  const bool englishWordNow = !state->englishWord.empty();
  const Key rawKey = event.rawKey();
  const bool rawShift = shift || rawKey.states().test(KeyState::Shift);
  const bool capsLocked = rawKey.states().test(KeyState::CapsLock);
  const int pageSize = settings_.pageSize;
  const int total = static_cast<int>(state->assembled.size());

  zg::KeyInput probe;
  probe.kind = keyKindOf(sym);
  probe.sym = sym;
  probe.composing = englishWordNow || !input.empty() || !state->literals.empty();
  probe.onlyLiterals = !englishWordNow && input.empty() && !state->literals.empty();
  probe.englishWordMode = englishWordNow;
  probe.capitalEnglishCompose = settings_.capitalEnglishCompose;
  probe.capsLock = capsLocked;
  probe.asciiMode = engine().getOption(state->session, "ascii_mode");
  probe.hasCandidates = !state->assembled.empty();
  probe.hasNextPage = (state->page + 1) * pageSize < total;
  probe.hasPrevPage = state->page > 0;
  probe.verticalCandidates = isVerticalCandidateList();
  probe.highlightedSlot = state->highlighted;
  probe.shift = rawShift;
  // 微软双拼的 -ing 挂在分号上
  probe.semicolonInCode = settings_.schema == "zheguang_microsoft";
  const zg::KeyDecision decision = zg::decideKey(probe);
  if (debugKeys()) {
    FCITX_INFO() << "晢珖键：sym=" << sym << " kind=" << static_cast<int>(probe.kind)
               << " composing=" << probe.composing << " ascii=" << probe.asciiMode
                 << " total=" << total << " page=" << state->page
                 << " action=" << static_cast<int>(decision.action);
  }

  // 首字母大写触发的英文单词模式：不经过 rime，原样累积大小写字母并提供英文候选补全
  if (decision.action == zg::KeyAction::Compose) {
    char typedLetter = '\0';
    if (sym >= 'A' && sym <= 'Z') {
      typedLetter = static_cast<char>(sym);
    } else if (sym >= 'a' && sym <= 'z') {
      typedLetter = (rawShift && !capsLocked)
                        ? static_cast<char>(sym - 'a' + 'A')
                        : static_cast<char>(sym);
    }
    if (englishWordNow) {
      recordKeySym(sym);
      if (sym == FcitxKey_BackSpace) {
        state->englishWord.pop_back();
        state->page = 0;
        state->highlighted = 0;
        update(ic, state);
        event.filterAndAccept();
        return;
      }
      if (typedLetter != '\0') {
        if (state->englishWord.size() < zg::EnglishLearned::kMaxLength) {
          state->englishWord.push_back(typedLetter);
        }
        state->demote.onComposingInput();
        state->smartPunct.onComposingInput();
        state->page = 0;
        state->highlighted = 0;
        update(ic, state);
        event.filterAndAccept();
        return;
      }
    } else if (input.empty() && state->literals.empty() &&
               settings_.capitalEnglishCompose &&
               typedLetter >= 'A' && typedLetter <= 'Z') {
      recordKeySym(sym);
      state->englishWord.assign(1, typedLetter);
      state->directEnglish.reset();
      state->demote.onComposingInput();
      state->smartPunct.onComposingInput();
      state->page = 0;
      state->highlighted = 0;
      update(ic, state);
      event.filterAndAccept();
      return;
    }
  }

  // 组字中打大写：rime 的 speller 只认小写，收下来当组字里的原文，上屏时跟着出去；
  // 没在组字时若关闭「首字母大写进入英文单词模式」或 CapsLock，decideKey 已派给 ForwardAscii 直接落屏
  const bool composingNow = !input.empty() || !state->literals.empty();
  const bool upperLetter =
      (sym >= 'A' && sym <= 'Z') ||
      (rawShift && !capsLocked && sym >= 'a' && sym <= 'z');
  if (decision.action == zg::KeyAction::Compose && upperLetter &&
      composingNow) {
    // 记下打进它之前按了几个键，继续打时新字母才会出现在它右边
    zg::Literal literal;
    literal.keys = zg::keyCount(input);
    literal.text = std::string(1, sym >= 'A' && sym <= 'Z'
                                     ? static_cast<char>(sym)
                                     : static_cast<char>(sym - 'a' + 'A'));
    if (debugKeys()) {
      FCITX_INFO() << "晢珖：攒下原文 '" << literal.text << "' keys=" << literal.keys;
    }
    state->demote.onComposingInput();
    state->smartPunct.onComposingInput();
    state->literals.push_back(std::move(literal));
    recordKeySym(sym);
    state->page = 0;
    state->highlighted = 0;
    update(ic, state);
    event.filterAndAccept();
    return;
  }

  // 退格从最右边往左删：编码退回到大写字母的位置才轮到删它
  if (decision.action == zg::KeyAction::Compose && sym == FcitxKey_BackSpace &&
      zg::deletesLiteral(input, state->literals)) {
    state->literals.pop_back();
    recordKeySym(sym);
    state->page = 0;
    state->highlighted = 0;
    update(ic, state);
    event.filterAndAccept();
    return;
  }

  switch (decision.action) {
    case zg::KeyAction::Ignore:
      recordKeySym(sym);
      if (!probe.composing) {
        if (sym == FcitxKey_BackSpace) {
          state->demote.onBackspaceChars(1);
          state->smartPunct.onBackspace();
          state->directEnglish.onBackspace();
        } else if (!isModifierKey(sym)) {
          state->demote.reset();
          state->smartPunct.onPassThroughKey(sym);
          const std::string flushed = state->directEnglish.onKeySym(sym);
          if (!flushed.empty()) {
            zg::EnglishLearned::instance().learn(flushed);
          }
        }
      }
      if (!probe.composing && settings_.fullShape) {
        if (sym == FcitxKey_space) {
          const std::string fw = zg::toFullWidth(" ");
          insertText(ic, fw);
          recordCommit(fw, false);
          event.filterAndAccept();
          return;
        }
        if (sym >= 0x21 && sym <= 0x7E) {
          const std::string fw =
              zg::toFullWidth(std::string(1, static_cast<char>(sym)));
          insertText(ic, fw);
          recordCommit(fw, false);
          event.filterAndAccept();
          return;
        }
      }
      return;
    case zg::KeyAction::Swallow:
      event.filterAndAccept();
      return;
    case zg::KeyAction::ForwardAscii: {
      recordKeySym(sym);
      // 英文模式原样交给应用，大写的键符与 Shift 由 core 算，别传丢
      const Key raw = event.rawKey();
      const zg::AsciiKey out = zg::forwardAsciiKey(
          sym, raw.states().test(KeyState::Shift),
          raw.states().test(KeyState::CapsLock));
      if (!probe.composing) {
        if (sym == FcitxKey_BackSpace) {
          state->demote.onBackspaceChars(1);
          state->smartPunct.onBackspace();
          state->directEnglish.onBackspace();
        } else if (!isModifierKey(sym)) {
          state->demote.reset();
          state->smartPunct.onPassThroughKey(out.sym);
          const std::string flushed = state->directEnglish.onKeySym(out.sym);
          if (!flushed.empty()) {
            zg::EnglishLearned::instance().learn(flushed);
          }
        }
      }
      if (settings_.fullShape && out.sym >= 0x20 && out.sym <= 0x7E) {
        const std::string fw =
            zg::toFullWidth(std::string(1, static_cast<char>(out.sym)));
        insertText(ic, fw);
        recordCommit(fw, false);
        event.filterAndAccept();
        return;
      }
      KeyStates outStates = raw.states();
      if (out.shift) {
        outStates |= KeyState::Shift;
      }
      ic->forwardKey(
          Key(static_cast<KeySym>(out.sym), outStates, raw.code()));
      event.filterAndAccept();
      return;
    }
    case zg::KeyAction::SelectSlot:
      recordKeySym(sym);
      // 每页条数小于 9 时，超出本页的数字键没有对应候选：吃掉，
      // 不能算进下一页去选一条屏幕上没标号的词
      if (decision.slot >= pageSize) {
        event.filterAndAccept();
        return;
      }
      // 页码越界时 selectSlot 返回 false，但这个键仍然要吃掉，不能漏进文档
      selectSlot(ic, state, state->page * pageSize + decision.slot);
      event.filterAndAccept();
      return;
    case zg::KeyAction::CommitRaw:
      recordKeySym(sym);
      commitRaw(ic, state);
      event.filterAndAccept();
      return;
    case zg::KeyAction::ClearComposition:
      clearComposition(ic, state);
      event.filterAndAccept();
      return;
    case zg::KeyAction::NextPage:
      if (debugKeys()) {
        FCITX_INFO() << "晢珖：翻到第 " << state->page + 2 << " 页（共 "
                     << (total + pageSize - 1) / pageSize << " 页）";
      }
      ++state->page;
      state->highlighted = 0;
      update(ic, state);
      event.filterAndAccept();
      return;
    case zg::KeyAction::PrevPage:
      --state->page;
      state->highlighted = 0;
      update(ic, state);
      event.filterAndAccept();
      return;
    case zg::KeyAction::NextCandidate:
    case zg::KeyAction::PrevCandidate: {
      zg::CandidateCursor cursor{state->page, state->highlighted};
      const int delta =
          (decision.action == zg::KeyAction::NextCandidate) ? 1 : -1;
      if (zg::moveCandidateCursor(cursor, delta, total, pageSize)) {
        state->page = cursor.page;
        state->highlighted = cursor.highlighted;
        update(ic, state);
      }
      event.filterAndAccept();
      return;
    }
    case zg::KeyAction::Punctuation:
      recordKeySym(sym);
      handlePunctuation(ic, state, sym);
      event.filterAndAccept();
      return;
    case zg::KeyAction::Compose: {
      recordKeySym(sym);
      if (sym != FcitxKey_BackSpace) {
        state->demote.onComposingInput();
        state->smartPunct.onComposingInput();
      }
      const int mask = shift ? 1 : 0;
      if (engine().processKey(state->session, static_cast<int>(sym), mask)) {
        // 组字内容变了，候选回到第一页
        state->page = 0;
        state->highlighted = 0;
        update(ic, state);
        event.filterAndAccept();
      } else if (!probe.composing && sym == FcitxKey_BackSpace) {
        // 中文非组字态下 decideKey 把退格派进 Compose，引擎不处理时在这里记退格降权与标点恢复
        state->demote.onBackspaceChars(1);
        state->smartPunct.onBackspace();
      }
      return;
    }
  }
}

class ZheGuangEngineFactory : public AddonFactory {
 public:
  AddonInstance *create(AddonManager *manager) override {
    return new ZheGuangEngine(manager->instance());
  }
};

}  // namespace

#ifdef FCITX_ADDON_FACTORY_V2
FCITX_ADDON_FACTORY_V2(zheguang, ZheGuangEngineFactory);
#else
FCITX_ADDON_FACTORY(ZheGuangEngineFactory);
#endif
