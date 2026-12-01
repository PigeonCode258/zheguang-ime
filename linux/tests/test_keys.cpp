// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

// 按键分派判据：组字中选词 / 翻页 / 原文上屏 / 英文模式直通。
#include <cstdio>
#include <string>

#include "keys.h"

namespace {

int failures = 0;

void check(const std::string &name, bool ok) {
  if (!ok) {
    std::printf("FAIL %s\n", name.c_str());
    ++failures;
  }
}

zg::KeyInput input(zg::KeyKind kind, std::uint32_t sym = 0) {
  zg::KeyInput key;
  key.kind = kind;
  key.sym = sym;
  return key;
}

}  // namespace

int main() {
  using zg::KeyAction;
  using zg::KeyKind;

  {  // 组字中按数字选词
    auto key = input(KeyKind::Digit, '3');
    key.composing = true;
    auto decision = zg::decideKey(key);
    check("数字选词", decision.action == KeyAction::SelectSlot && decision.slot == 2);
  }
  {  // 组字中空格选当前高亮项（默认第 0 格，游标移动后按 highlightedSlot 选）
    auto key = input(KeyKind::Space);
    key.composing = true;
    auto decision = zg::decideKey(key);
    check("空格选首选", decision.action == KeyAction::SelectSlot && decision.slot == 0);
    key.highlightedSlot = 2;
    decision = zg::decideKey(key);
    check("空格选当前高亮格", decision.action == KeyAction::SelectSlot && decision.slot == 2);
  }
  {  // 组字中回车原文上屏
    auto key = input(KeyKind::Enter);
    key.composing = true;
    check("回车原文", zg::decideKey(key).action == KeyAction::CommitRaw);
  }
  {  // 组字中 Esc 清空
    auto key = input(KeyKind::Escape);
    key.composing = true;
    check("Esc 清空", zg::decideKey(key).action == KeyAction::ClearComposition);
  }
  {  // 翻页：有下一页就翻，没有也要吃掉（不能掉到应用里变成符号）
    auto key = input(KeyKind::PageNext);
    key.composing = true;
    key.hasNextPage = false;
    check("没有下一页时吃掉", zg::decideKey(key).action == KeyAction::Swallow);
    key.hasNextPage = true;
    check("有下一页才翻", zg::decideKey(key).action == KeyAction::NextPage);
  }
  {  // 组字中打标点：先落字
    auto key = input(KeyKind::Punctuation, ',');
    key.composing = true;
    check("组字中标点", zg::decideKey(key).action == KeyAction::Punctuation);
  }
  {  // 组字中 0 与 Tab 吃掉，不能漏进文档
    auto zero = input(KeyKind::Digit, '0');
    zero.composing = true;
    check("0 吃掉", zg::decideKey(zero).action == KeyAction::Swallow);
    auto tab = input(KeyKind::Tab);
    tab.composing = true;
    check("Tab 吃掉", zg::decideKey(tab).action == KeyAction::Swallow);
  }
  {  // 组字中空格没候选就按原文上屏
    auto key = input(KeyKind::Space);
    key.composing = true;
    key.hasCandidates = false;
    check("空格没候选上屏原文", zg::decideKey(key).action == KeyAction::CommitRaw);
  }
  {  // 组字中 ' 是分音节符，进引擎
    auto key = input(KeyKind::Punctuation, '\'');
    key.composing = true;
    check("分音节符进引擎", zg::decideKey(key).action == KeyAction::Compose);
    auto semi = input(KeyKind::Punctuation, ';');
    semi.composing = true;
    check("分号默认是标点", zg::decideKey(semi).action == KeyAction::Punctuation);
    semi.semicolonInCode = true;
    check("微软双拼分号进引擎", zg::decideKey(semi).action == KeyAction::Compose);
  }
  {  // 组字中退格交给引擎
    auto key = input(KeyKind::Backspace);
    key.composing = true;
    check("组字中退格", zg::decideKey(key).action == KeyAction::Compose);
  }
  {  // 中文非组字态下，Shift 大写或 CapsLock 字母直接直通不进组字态；小写正常组字；组字中大写仍进组字
    auto lower = input(KeyKind::Letter, 'a');
    check("中文非组字小写进组字", zg::decideKey(lower).action == KeyAction::Compose);

    auto shiftUpper = input(KeyKind::Letter, 'A');
    shiftUpper.shift = true;
    check("中文非组字 Shift+A 直通", zg::decideKey(shiftUpper).action == KeyAction::ForwardAscii);

    auto shiftLowerSym = input(KeyKind::Letter, 'a');
    shiftLowerSym.shift = true;
    check("中文非组字 Shift+a 直通", zg::decideKey(shiftLowerSym).action == KeyAction::ForwardAscii);

    auto capsUpper = input(KeyKind::Letter, 'A');
    check("中文非组字 CapsLock A 直通", zg::decideKey(capsUpper).action == KeyAction::ForwardAscii);

    shiftUpper.composing = true;
    check("中文组字中 Shift+A 仍进组字", zg::decideKey(shiftUpper).action == KeyAction::Compose);
  }
  {  // 开启「首字母大写进入英文单词模式」：Shift+字母进入组字态（含 fcitx5 归一化后 shift=false 的 'A'），CapsLock 仍直通；英文单词组字中 ' 与 ; 当标点
    auto shiftA = input(KeyKind::Letter, 'A');
    shiftA.shift = true;
    shiftA.capitalEnglishCompose = true;
    check("开开关时 Shift+A 进英文单词组字", zg::decideKey(shiftA).action == KeyAction::Compose);

    auto normalizedA = input(KeyKind::Letter, 'A');
    normalizedA.shift = false;
    normalizedA.capsLock = false;
    normalizedA.capitalEnglishCompose = true;
    check("fcitx5 归一化后 sym='A' shift=false 也进英文单词组字",
          zg::decideKey(normalizedA).action == KeyAction::Compose);

    auto capsA = input(KeyKind::Letter, 'A');
    capsA.capsLock = true;
    capsA.capitalEnglishCompose = true;
    check("开开关时 CapsLock A 仍直通", zg::decideKey(capsA).action == KeyAction::ForwardAscii);

    auto quoteInEng = input(KeyKind::Punctuation, '\'');
    quoteInEng.composing = true;
    quoteInEng.englishWordMode = true;
    check("英文单词组字中撇号当标点", zg::decideKey(quoteInEng).action == KeyAction::Punctuation);

    auto semiInEng = input(KeyKind::Punctuation, ';');
    semiInEng.composing = true;
    semiInEng.semicolonInCode = true;
    semiInEng.englishWordMode = true;
    check("英文单词组字中微软分号当标点", zg::decideKey(semiInEng).action == KeyAction::Punctuation);
  }
  {  // 英文模式字母直通，但组字中不直通
    auto key = input(KeyKind::Letter, 'a');
    key.asciiMode = true;
    check("英文直通", zg::decideKey(key).action == KeyAction::ForwardAscii);
    key.composing = true;
    check("英文组字中不直通", zg::decideKey(key).action == KeyAction::Compose);
  }
  {  // 修饰键组合不处理
    auto key = input(KeyKind::Letter, 'f');
    key.ctrl = true;
    check("Ctrl 组合让路", zg::decideKey(key).action == KeyAction::Ignore);
  }
  {  // 不在组字的普通标点照样落字
    check("普通标点", zg::decideKey(input(KeyKind::Punctuation, ','))
                          .action == KeyAction::Punctuation);
  }
  {  // 只有攒下的原文时没有候选可选，数字照常交给应用
    auto key = input(KeyKind::Digit, '2');
    key.composing = true;
    key.onlyLiterals = true;
    check("只有原文时数字不选词", zg::decideKey(key).action == KeyAction::Ignore);
    key.onlyLiterals = false;
    check("有编码时数字选词", zg::decideKey(key).action == KeyAction::SelectSlot);
  }
  {  // 只有攒下的原文时，空格/回车把原文上屏、退格删它
    auto space = input(KeyKind::Space);
    space.composing = true;
    space.onlyLiterals = true;
    space.hasCandidates = false;
    check("只有原文时空格落字",
          zg::decideKey(space).action == KeyAction::CommitRaw);
    auto enter = input(KeyKind::Enter);
    enter.composing = true;
    enter.onlyLiterals = true;
    check("只有原文时回车落字",
          zg::decideKey(enter).action == KeyAction::CommitRaw);
    auto back = input(KeyKind::Backspace);
    back.composing = true;
    back.onlyLiterals = true;
    check("只有原文时退格交给引擎",
          zg::decideKey(back).action == KeyAction::Compose);
  }
  {  // 英文模式交还应用的键：大写要带大写键符 + Shift
    auto plain = zg::forwardAsciiKey('a', false, false);
    check("小写原样", plain.sym == 'a' && !plain.shift);
    auto upper = zg::forwardAsciiKey('A', true, false);
    check("大写补 Shift", upper.sym == 'A' && upper.shift);
    auto lowerWithShift = zg::forwardAsciiKey('b', true, false);
    check("小写键符 + Shift 落成大写",
          lowerWithShift.sym == 'B' && lowerWithShift.shift);
    auto upperNoState = zg::forwardAsciiKey('A', false, false);
    check("没有 Shift 状态的大写键符也补 Shift",
          upperNoState.sym == 'A' && upperNoState.shift);
    auto capsUpper = zg::forwardAsciiKey('A', false, true);
    check("Caps Lock 大写原样", capsUpper.sym == 'A' && !capsUpper.shift);
    auto capsShift = zg::forwardAsciiKey('a', true, true);
    check("Caps Lock + Shift 反向落成小写",
          capsShift.sym == 'a' && capsShift.shift);
    auto digit = zg::forwardAsciiKey('1', false, false);
    check("数字原样", digit.sym == '1' && !digit.shift);
  }
  {  // 方向键选词：非组字透传；横向左右选词/上下吞键；垂直上下选词/左右吞键；Shift或无候选吞键
    check("非组字左键直通", zg::decideKey(input(KeyKind::Left)).action == KeyAction::Ignore);
    check("非组字右键直通", zg::decideKey(input(KeyKind::Right)).action == KeyAction::Ignore);
    check("非组字上键直通", zg::decideKey(input(KeyKind::Up)).action == KeyAction::Ignore);
    check("非组字下键直通", zg::decideKey(input(KeyKind::Down)).action == KeyAction::Ignore);

    auto hLeft = input(KeyKind::Left);
    hLeft.composing = true;
    hLeft.verticalCandidates = false;
    check("横向左键前移", zg::decideKey(hLeft).action == KeyAction::PrevCandidate);
    auto hRight = input(KeyKind::Right);
    hRight.composing = true;
    hRight.verticalCandidates = false;
    check("横向右键后移", zg::decideKey(hRight).action == KeyAction::NextCandidate);
    auto hUp = input(KeyKind::Up);
    hUp.composing = true;
    hUp.verticalCandidates = false;
    check("横向上键吞掉", zg::decideKey(hUp).action == KeyAction::Swallow);
    auto hDown = input(KeyKind::Down);
    hDown.composing = true;
    hDown.verticalCandidates = false;
    check("横向下键吞掉", zg::decideKey(hDown).action == KeyAction::Swallow);

    auto vUp = input(KeyKind::Up);
    vUp.composing = true;
    vUp.verticalCandidates = true;
    check("垂直上键前移", zg::decideKey(vUp).action == KeyAction::PrevCandidate);
    auto vDown = input(KeyKind::Down);
    vDown.composing = true;
    vDown.verticalCandidates = true;
    check("垂直下键后移", zg::decideKey(vDown).action == KeyAction::NextCandidate);
    auto vLeft = input(KeyKind::Left);
    vLeft.composing = true;
    vLeft.verticalCandidates = true;
    check("垂直左键吞掉", zg::decideKey(vLeft).action == KeyAction::Swallow);
    auto vRight = input(KeyKind::Right);
    vRight.composing = true;
    vRight.verticalCandidates = true;
    check("垂直右键吞掉", zg::decideKey(vRight).action == KeyAction::Swallow);

    auto noCands = input(KeyKind::Right);
    noCands.composing = true;
    noCands.hasCandidates = false;
    check("组字无候选方向键吞掉", zg::decideKey(noCands).action == KeyAction::Swallow);

    auto shiftArrow = input(KeyKind::Right);
    shiftArrow.composing = true;
    shiftArrow.shift = true;
    check("组字 Shift+方向键吞掉", zg::decideKey(shiftArrow).action == KeyAction::Swallow);
  }
  {  // 候选游标夹紧与跨页移动
    const auto clampedEmpty = zg::clampCandidateCursor({2, 3}, 0, 5);
    check("空列表游标归零", clampedEmpty.page == 0 && clampedEmpty.highlighted == 0);

    const auto clampedTail = zg::clampCandidateCursor({1, 4}, 7, 5);
    check("末页越界高亮夹紧", clampedTail.page == 1 && clampedTail.highlighted == 1);

    const auto clampedPageOob = zg::clampCandidateCursor({5, 2}, 7, 5);
    check("越界页码回首页", clampedPageOob.page == 0 && clampedPageOob.highlighted == 2);

    zg::CandidateCursor cur{0, 0};
    check("首页首项前移不越界", !zg::moveCandidateCursor(cur, -1, 7, 5) && cur.page == 0 && cur.highlighted == 0);
    check("页内后移", zg::moveCandidateCursor(cur, 1, 7, 5) && cur.page == 0 && cur.highlighted == 1);
    cur = {0, 4};
    check("页尾后移自动翻到下一页第0项", zg::moveCandidateCursor(cur, 1, 7, 5) && cur.page == 1 && cur.highlighted == 0);
    check("跨页前移回到上一页末项", zg::moveCandidateCursor(cur, -1, 7, 5) && cur.page == 0 && cur.highlighted == 4);
    cur = {1, 1};
    check("末页末项后移不越界", !zg::moveCandidateCursor(cur, 1, 7, 5) && cur.page == 1 && cur.highlighted == 1);
  }

  if (failures == 0) {
    std::printf("OK: 按键分派用例全部通过\n");
  }
  return failures == 0 ? 0 : 1;
}
