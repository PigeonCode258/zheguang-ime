// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

// 按键分派：桌面端「按下这个键该干什么」的判据，插件与测试共用。
#ifndef ZG_CORE_KEYS_H_
#define ZG_CORE_KEYS_H_

#include <cstdint>
#include <string>

namespace zg {

/** 按键归到哪一类，插件把 fcitx5 的键翻译成这个再来问。 */
enum class KeyKind {
  None,
  Letter,       // a-z / A-Z
  Digit,        // 1-9（选词）；0 不算
  Space,
  Enter,
  Backspace,
  Escape,
  Tab,          // 组字中吃掉（桌面用户按 Tab 是想挑下一条候选，不能插制表符）
  PageNext,     // - / PageDown / Down
  PagePrev,     // = / PageUp / Up
  Left,         // ←
  Right,        // →
  Up,           // ↑
  Down,         // ↓
  Punctuation,  // 其余可打印标点
};

enum class KeyAction {
  Ignore,          // 交还应用
  Compose,         // 喂给引擎组字
  SelectSlot,      // 选当前页第几格
  CommitRaw,       // 组字原文上屏
  ClearComposition,// 清空组字
  NextPage,
  PrevPage,
  NextCandidate,   // 候选游标后移（跨页自动翻到下一页第 0 项）
  PrevCandidate,   // 候选游标前移（跨页自动翻到上一页末项）
  Punctuation,     // 落标点（组字中先落字）
  ForwardAscii,    // 英文模式下原样交给应用
  Swallow,         // 吃掉这个键但不做事（组字中的翻页键没有下一页时）
};

struct KeyInput {
  KeyKind kind = KeyKind::None;
  std::uint32_t sym = 0;      // 原始键符，Digit 用得上
  bool composing = false;     // 引擎里有没有组字（含攒下的原文）
  bool asciiMode = false;     // 英文模式
  bool hasCandidates = true;  // 当前有没有候选（决定空格干什么）
  bool semicolonInCode = false;  // 当前方案把分号当编码键（微软双拼的 -ing）
  bool hasPrevPage = false;
  bool hasNextPage = false;
  bool verticalCandidates = false;  // 候选列表是否为垂直排布
  int highlightedSlot = 0;          // 当前页高亮的候选格号（0 起）
  bool onlyLiterals = false;  // 没有编码、气泡里只有攒下的原文
  bool englishWordMode = false;  // 当前正处于首字母大写触发的英文单词组字态
  bool capitalEnglishCompose = false;  // 开关：中文模式下 Shift+字母是否进入英文单词模式
  bool capsLock = false;
  bool shift = false;
  bool ctrl = false;
  bool alt = false;
  bool super = false;
};

struct KeyDecision {
  KeyAction action = KeyAction::Ignore;
  int slot = 0;  // SelectSlot 用：当前页里的格号（0 起）
};

struct CandidateCursor {
  int page = 0;
  int highlighted = 0;
};

/** 把候选页码与页内高亮位置夹紧到合法范围。 */
CandidateCursor clampCandidateCursor(CandidateCursor cursor, int total,
                                     int pageSize);

/** 按步长移动候选游标（页首/页尾自动跨页），返回是否发生位移。 */
bool moveCandidateCursor(CandidateCursor &cursor, int delta, int total,
                         int pageSize);

KeyDecision decideKey(const KeyInput &input);

/** 英文模式原样交给应用的那个键。 */
struct AsciiKey {
  std::uint32_t sym = 0;
  bool shift = false;  // 交还时要不要带上 Shift 修饰
};

/**
 * 算出直通键的键符与大写标记。
 *
 * 大写要同时带大写键符与 Shift：前端有的按键符出字，有的按修饰状态出字。
 */
AsciiKey forwardAsciiKey(std::uint32_t sym, bool shift, bool capsLock);

}  // namespace zg

#endif  // ZG_CORE_KEYS_H_
