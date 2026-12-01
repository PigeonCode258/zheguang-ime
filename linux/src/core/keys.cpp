// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/keys.h"

#include <algorithm>

namespace zg {

CandidateCursor clampCandidateCursor(CandidateCursor cursor, int total,
                                     int pageSize) {
  if (total <= 0) {
    return CandidateCursor{0, 0};
  }
  const int safePageSize = pageSize > 0 ? pageSize : 1;
  const int maxPage = (total - 1) / safePageSize;
  int page = cursor.page;
  if (page < 0 || page > maxPage) {
    page = 0;
  }
  const int pageCount = std::min(safePageSize, total - page * safePageSize);
  const int highlighted =
      std::clamp(cursor.highlighted, 0, std::max(0, pageCount - 1));
  return CandidateCursor{page, highlighted};
}

bool moveCandidateCursor(CandidateCursor &cursor, int delta, int total,
                         int pageSize) {
  if (total <= 0) {
    const bool changed = cursor.page != 0 || cursor.highlighted != 0;
    cursor = CandidateCursor{0, 0};
    return changed;
  }
  const int safePageSize = pageSize > 0 ? pageSize : 1;
  const CandidateCursor clamped = clampCandidateCursor(cursor, total, safePageSize);
  const int curGlobal = clamped.page * safePageSize + clamped.highlighted;
  const int nextGlobal = std::clamp(curGlobal + delta, 0, total - 1);
  const CandidateCursor next{nextGlobal / safePageSize,
                             nextGlobal % safePageSize};
  const bool changed =
      next.page != cursor.page || next.highlighted != cursor.highlighted;
  cursor = next;
  return changed;
}

KeyDecision decideKey(const KeyInput &input) {
  KeyDecision decision;
  // 修饰键组合一律交给别人（简繁这类开关由插件自己拦）
  if (input.ctrl || input.alt || input.super) {
    return decision;
  }
  if (input.asciiMode && !input.composing) {
    if (input.kind == KeyKind::Letter || input.kind == KeyKind::Digit) {
      decision.action = KeyAction::ForwardAscii;
    }
    return decision;
  }
  if (input.composing) {
    switch (input.kind) {
      case KeyKind::Digit:
        if (input.onlyLiterals) {
          // 只有攒下的原文时没有候选可选，数字照常交给应用
          return decision;
        }
        if (input.sym >= '1' && input.sym <= '9') {
          decision.action = KeyAction::SelectSlot;
          decision.slot = static_cast<int>(input.sym - '1');
        } else {
          // 组字中 0 没有用处，但不能漏进文档
          decision.action = KeyAction::Swallow;
        }
        return decision;
      case KeyKind::Space:
        // 组字中空格一律落字：有候选选当前高亮项，没候选按原文上屏
        decision.action = input.hasCandidates ? KeyAction::SelectSlot
                                              : KeyAction::CommitRaw;
        if (input.hasCandidates) {
          decision.slot =
              input.highlightedSlot >= 0 ? input.highlightedSlot : 0;
        }
        return decision;
      case KeyKind::Tab:
        // 桌面用户按 Tab 是想挑候选，绝不能往正文里插制表符
        decision.action = KeyAction::Swallow;
        return decision;
      case KeyKind::Enter:
        decision.action = KeyAction::CommitRaw;
        return decision;
      case KeyKind::Escape:
        decision.action = KeyAction::ClearComposition;
        return decision;
      case KeyKind::PageNext:
        // 组字中翻页键一律吃掉，没有下一页也不许掉到应用里变成符号
        decision.action = input.hasNextPage ? KeyAction::NextPage
                                           : KeyAction::Swallow;
        return decision;
      case KeyKind::PagePrev:
        decision.action = input.hasPrevPage ? KeyAction::PrevPage
                                           : KeyAction::Swallow;
        return decision;
      case KeyKind::Left:
      case KeyKind::Right:
      case KeyKind::Up:
      case KeyKind::Down:
        if (input.shift || !input.hasCandidates) {
          decision.action = KeyAction::Swallow;
          return decision;
        }
        if (!input.verticalCandidates) {
          if (input.kind == KeyKind::Left) {
            decision.action = KeyAction::PrevCandidate;
          } else if (input.kind == KeyKind::Right) {
            decision.action = KeyAction::NextCandidate;
          } else {
            decision.action = KeyAction::Swallow;
          }
        } else {
          if (input.kind == KeyKind::Up) {
            decision.action = KeyAction::PrevCandidate;
          } else if (input.kind == KeyKind::Down) {
            decision.action = KeyAction::NextCandidate;
          } else {
            decision.action = KeyAction::Swallow;
          }
        }
        return decision;
      case KeyKind::Punctuation:
        // 组字中 ' 是分音节符、微软双拼的 ; 是 -ing 的韵母键，都交给引擎；
        // 英文单词组字态下标点直接落字再补标点，不把 ' 和 ; 当拼音码
        if (!input.englishWordMode &&
            (input.sym == '\'' ||
             (input.sym == ';' && input.semicolonInCode))) {
          decision.action = KeyAction::Compose;
          return decision;
        }
        decision.action = KeyAction::Punctuation;
        return decision;
      case KeyKind::Letter:
      case KeyKind::Backspace:
        decision.action = KeyAction::Compose;
        return decision;
      default:
        return decision;
    }
  }
  switch (input.kind) {
    case KeyKind::Letter: {
      // 中文非组字态下，Shift 打出的大写字母在开关开启时进入英文单词组字态；
      // 注意 fcitx5 的 event.key() 会把 Shift 从可打印大写键符里剥掉（sym='A'、shift=false），
      // 所以非 CapsLock 下的 'A'..'Z' 同样视为 Shift 大写；CapsLock 或开关关闭时仍直接交还应用
      const bool shiftUpper =
          !input.capsLock &&
          ((input.sym >= 'A' && input.sym <= 'Z') ||
           (input.shift && input.sym >= 'a' && input.sym <= 'z'));
      if (input.capitalEnglishCompose && shiftUpper) {
        decision.action = KeyAction::Compose;
        return decision;
      }
      const bool upperOrShifted =
          (input.sym >= 'A' && input.sym <= 'Z') ||
          (input.shift && input.sym >= 'a' && input.sym <= 'z');
      decision.action =
          upperOrShifted ? KeyAction::ForwardAscii : KeyAction::Compose;
      return decision;
    }
    case KeyKind::Backspace:
      decision.action = KeyAction::Compose;
      return decision;
    case KeyKind::Punctuation:
      decision.action = KeyAction::Punctuation;
      return decision;
    default:
      return decision;
  }
}

AsciiKey forwardAsciiKey(std::uint32_t sym, bool shift, bool capsLock) {
  AsciiKey out;
  out.sym = sym;
  out.shift = shift;
  // Caps Lock 已经把字落成大写（按住 Shift 时反而落成小写），原样交还
  if (capsLock) {
    return out;
  }
  if (sym >= 'a' && sym <= 'z' && shift) {
    out.sym = sym - 'a' + 'A';
    out.shift = true;
    return out;
  }
  if (sym >= 'A' && sym <= 'Z') {
    out.shift = true;
  }
  return out;
}

}  // namespace zg