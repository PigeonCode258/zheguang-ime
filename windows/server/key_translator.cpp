// SPDX-FileCopyrightText: 2026 7yunluo
// SPDX-License-Identifier: GPL-3.0-or-later

#include "key_translator.h"

#include "win32_compat.h"

namespace zg::server {
namespace {

constexpr uint32_t kSymBackSpace = 0xFF08u;
constexpr uint32_t kSymTab = 0xFF09u;
constexpr uint32_t kSymReturn = 0xFF0Du;
constexpr uint32_t kSymEscape = 0xFF1Bu;
constexpr uint32_t kSymPageUp = 0xFF55u;
constexpr uint32_t kSymPageDown = 0xFF56u;
constexpr uint32_t kSymLeft = 0xFF51u;
constexpr uint32_t kSymUp = 0xFF52u;
constexpr uint32_t kSymRight = 0xFF53u;
constexpr uint32_t kSymDown = 0xFF54u;

zg::KeyKind classifyPrintableAscii(uint32_t ch) {
  if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
    return zg::KeyKind::Letter;
  }
  if (ch >= '0' && ch <= '9') {
    return zg::KeyKind::Digit;
  }
  if (ch == ' ') {
    return zg::KeyKind::Space;
  }
  return isPunctuationChar(ch) ? zg::KeyKind::Punctuation : zg::KeyKind::None;
}

uint16_t inferWinVkFromChar(uint16_t ch) {
  if (ch >= 'a' && ch <= 'z') {
    return static_cast<uint16_t>(ch - 'a' + 'A');
  }
  if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
    return ch;
  }
  switch (ch) {
    case ' ': return VK_SPACE;
    case '\t': return VK_TAB;
    case '-':
    case '_': return VK_OEM_MINUS;
    case '=':
    case '+': return VK_OEM_PLUS;
    case '[':
    case '{': return VK_OEM_4;
    case ']':
    case '}': return VK_OEM_6;
    case ';':
    case ':': return VK_OEM_1;
    case '\'':
    case '"': return VK_OEM_7;
    case ',':
    case '<': return VK_OEM_COMMA;
    case '.':
    case '>': return VK_OEM_PERIOD;
    case '/':
    case '?': return VK_OEM_2;
    case '\\':
    case '|': return VK_OEM_5;
    case '`':
    case '~': return VK_OEM_3;
    default: return 0;
  }
}

}  // namespace

bool isPunctuationChar(uint32_t sym) {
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

TranslatedKey translateKey(const zg::ipc::WireKeyEvent& ev) {
  TranslatedKey out;
  out.shift = (ev.mods & zg::ipc::kModShift) != 0;
  out.ctrl = (ev.mods & zg::ipc::kModCtrl) != 0;
  out.alt = (ev.mods & zg::ipc::kModAlt) != 0;
  out.super = (ev.mods & zg::ipc::kModSuper) != 0;
  out.capsLock = (ev.mods & zg::ipc::kModCapsLock) != 0;
  out.isKeyUp = (ev.mods & zg::ipc::kModKeyUp) != 0;
  out.isShiftTap = (ev.mods & zg::ipc::kModShiftTap) != 0;
  out.isCtrlTap = (ev.mods & zg::ipc::kModCtrlTap) != 0;
  out.isShiftKey = (ev.charCode == 0) &&
                   (ev.vkCode == VK_SHIFT || ev.vkCode == VK_LSHIFT || ev.vkCode == VK_RSHIFT);
  out.isCtrlKey = (ev.charCode == 0) &&
                  (ev.vkCode == VK_CONTROL || ev.vkCode == VK_LCONTROL || ev.vkCode == VK_RCONTROL);
  out.vkCode = ev.vkCode;
  if (out.vkCode == 0) {
    out.vkCode = inferWinVkFromChar(ev.charCode);
  }

  if (out.isShiftKey || out.isShiftTap || out.isCtrlKey || out.isCtrlTap) {
    return out;
  }

  // Inspect printable ASCII charCode FIRST (0x20..0x7E) so probes setting vkCode = char[0]
  // (e.g., 'n' == 0x6E == VK_DECIMAL) are never misclassified as Win32 VK_* codes.
  if (ev.charCode >= 0x20u && ev.charCode <= 0x7Eu) {
    out.sym = ev.charCode;
    out.kind = classifyPrintableAscii(ev.charCode);
    return out;
  }

  // Non-printable / control / navigation keys fall back to Win32 vkCode.
  switch (ev.vkCode) {
    case VK_BACK:
      out.sym = kSymBackSpace;
      out.kind = zg::KeyKind::Backspace;
      return out;
    case VK_RETURN:
      out.sym = kSymReturn;
      out.kind = zg::KeyKind::Enter;
      return out;
    case VK_ESCAPE:
      out.sym = kSymEscape;
      out.kind = zg::KeyKind::Escape;
      return out;
    case VK_TAB:
      out.sym = kSymTab;
      out.kind = zg::KeyKind::Tab;
      return out;
    case VK_SPACE:
      out.sym = ' ';
      out.kind = zg::KeyKind::Space;
      return out;
    case VK_NEXT:
      out.sym = kSymPageDown;
      out.kind = zg::KeyKind::None;
      return out;
    case VK_DOWN:
      out.sym = kSymDown;
      out.kind = zg::KeyKind::Down;
      return out;
    case VK_PRIOR:
      out.sym = kSymPageUp;
      out.kind = zg::KeyKind::None;
      return out;
    case VK_UP:
      out.sym = kSymUp;
      out.kind = zg::KeyKind::Up;
      return out;
    case VK_LEFT:
      out.sym = kSymLeft;
      out.kind = zg::KeyKind::Left;
      return out;
    case VK_RIGHT:
      out.sym = kSymRight;
      out.kind = zg::KeyKind::Right;
      return out;
    case VK_HOME:
    case VK_END:
      out.sym = 0;
      out.kind = zg::KeyKind::None;
      return out;
    case VK_OEM_PLUS:
      out.sym = out.shift ? '+' : '=';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_MINUS:
      out.sym = out.shift ? '_' : '-';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_1:
      out.sym = out.shift ? ':' : ';';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_COMMA:
      out.sym = out.shift ? '<' : ',';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_PERIOD:
      out.sym = out.shift ? '>' : '.';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_2:
      out.sym = out.shift ? '?' : '/';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_3:
      out.sym = out.shift ? '~' : '`';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_4:
      out.sym = out.shift ? '{' : '[';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_5:
      out.sym = out.shift ? '|' : '\\';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_6:
      out.sym = out.shift ? '}' : ']';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    case VK_OEM_7:
      out.sym = out.shift ? '"' : '\'';
      out.kind = zg::KeyKind::Punctuation;
      return out;
    default:
      break;
  }

  if (ev.vkCode >= 0x30u && ev.vkCode <= 0x39u && !out.shift) {
    out.sym = ev.vkCode;
    out.kind = zg::KeyKind::Digit;
    return out;
  }
  if (ev.vkCode >= VK_NUMPAD0 && ev.vkCode <= VK_NUMPAD9) {
    out.sym = '0' + (ev.vkCode - VK_NUMPAD0);
    out.kind = zg::KeyKind::Digit;
    return out;
  }
  if (ev.vkCode >= 'A' && ev.vkCode <= 'Z' && !out.ctrl && !out.alt && !out.super) {
    const bool upper = (out.shift != out.capsLock);
    out.sym = upper ? ev.vkCode : (ev.vkCode - 'A' + 'a');
    out.kind = zg::KeyKind::Letter;
    return out;
  }

  return out;
}

}  // namespace zg::server
