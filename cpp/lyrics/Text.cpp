#include "Text.hpp"
#include "FoldTables.hpp"

#include <algorithm>
#include <iterator>

// No fused multiply-adds: results must round exactly like the JS original
#pragma STDC FP_CONTRACT OFF

namespace everythingplayer::lyrics {

U16 toU16(const std::string& utf8) {
  U16 out;
  out.reserve(utf8.size());
  size_t i = 0;
  const size_t n = utf8.size();
  while (i < n) {
    unsigned char c = static_cast<unsigned char>(utf8[i]);
    char32_t cp;
    size_t extra;
    if (c < 0x80) {
      cp = c;
      extra = 0;
    } else if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1F;
      extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0F;
      extra = 2;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07;
      extra = 3;
    } else {
      out.push_back(0xFFFD);
      i++;
      continue;
    }
    bool ok = true;
    for (size_t k = 1; k <= extra; k++) {
      if (i + k >= n || (static_cast<unsigned char>(utf8[i + k]) & 0xC0) != 0x80) {
        ok = false;
        break;
      }
      cp = (cp << 6) | (static_cast<unsigned char>(utf8[i + k]) & 0x3F);
    }
    if (!ok) {
      out.push_back(0xFFFD);
      i++;
      continue;
    }
    i += extra + 1;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    } else {
      out.push_back(static_cast<char16_t>(cp));
    }
  }
  return out;
}

std::string toU8(const U16& text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); i++) {
    char32_t cp = text[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (text[i + 1] - 0xDC00);
      i++;
    } else if (cp >= 0xD800 && cp <= 0xDFFF) {
      cp = 0xFFFD;
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

bool isSpace(char16_t c) {
  switch (c) {
    case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x20: case 0xA0: case 0x1680:
    case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
      return true;
    default:
      return c >= 0x2000 && c <= 0x200A;
  }
}

U16 trim(const U16& text) {
  size_t a = 0;
  size_t b = text.size();
  while (a < b && isSpace(text[a])) a++;
  while (b > a && isSpace(text[b - 1])) b--;
  return text.substr(a, b - a);
}

std::vector<U16> splitSpace(const U16& text) {
  std::vector<U16> out;
  U16 piece;
  size_t i = 0;
  while (i < text.size()) {
    if (isSpace(text[i])) {
      out.push_back(piece);
      piece.clear();
      while (i < text.size() && isSpace(text[i])) i++;
    } else {
      piece.push_back(text[i++]);
    }
  }
  out.push_back(piece);
  return out;
}

std::vector<U16> splitWords(const U16& text) {
  std::vector<U16> out;
  for (auto& piece : splitSpace(text)) {
    if (!piece.empty()) out.push_back(std::move(piece));
  }
  return out;
}

std::vector<U16> wordTokens(const U16& text) {
  std::vector<U16> out;
  size_t i = 0;
  while (i < text.size()) {
    if (isSpace(text[i])) {
      i++;
      continue;
    }
    size_t start = i;
    while (i < text.size() && !isSpace(text[i])) i++;
    while (i < text.size() && isSpace(text[i])) i++;
    out.push_back(text.substr(start, i - start));
  }
  return out;
}

std::vector<U16> splitOnSpace(const U16& text) {
  std::vector<U16> out;
  U16 piece;
  for (char16_t c : text) {
    if (c == u' ') {
      out.push_back(piece);
      piece.clear();
    } else {
      piece.push_back(c);
    }
  }
  out.push_back(piece);
  return out;
}

U16 join(const std::vector<U16>& parts, char16_t separator) {
  U16 out;
  for (size_t i = 0; i < parts.size(); i++) {
    if (i > 0) out.push_back(separator);
    out += parts[i];
  }
  return out;
}

U16 withoutParenGroups(const U16& text) {
  U16 out;
  size_t i = 0;
  while (i < text.size()) {
    if (text[i] == u'(') {
      size_t close = text.find(u')', i + 1);
      if (close != U16::npos) {
        out.push_back(u' ');
        i = close + 1;
        continue;
      }
    }
    out.push_back(text[i++]);
  }
  return out;
}

bool hasParenGroup(const U16& text) {
  size_t open = text.find(u'(');
  return open != U16::npos && text.find(u')', open + 1) != U16::npos;
}

bool isCjk(char16_t c) {
  return (c >= 0x3040 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) ||
         (c >= 0xAC00 && c <= 0xD7AF) || (c >= 0xF900 && c <= 0xFAFF);
}

bool isHeader(const U16& line) {
  U16 t = trim(line);
  if (t.size() < 2 || t.front() != u'[' || t.back() != u']') return false;
  for (size_t i = 1; i + 1 < t.size(); i++) {
    if (t[i] == u']') return false;
  }
  return true;
}

namespace {

template <size_t N>
const char* lookup(const FoldEntry (&table)[N], char32_t cp) {
  auto it = std::lower_bound(std::begin(table), std::end(table), cp,
                             [](const FoldEntry& e, char32_t value) { return e.cp < value; });
  return it != std::end(table) && it->cp == cp ? it->fold : nullptr;
}

template <typename Emit>
void forEachCodePoint(const U16& text, Emit emit) {
  for (size_t i = 0; i < text.size(); i++) {
    char32_t cp = text[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (text[i + 1] - 0xDC00);
      i++;
    }
    emit(cp);
  }
}

} // namespace

std::string bareFold(const U16& word) {
  std::string out;
  forEachCodePoint(word, [&](char32_t cp) {
    if (cp < 0x80) {
      char c = static_cast<char>(cp);
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out.push_back(c);
      return;
    }
    if (const char* fold = lookup(kBareFold, cp)) {
      for (const char* p = fold; *p; p++) {
        if (*p != '\x01') out.push_back(*p);
      }
    }
  });
  return out;
}

std::string letterFold(const U16& word) {
  std::string out;
  forEachCodePoint(word, [&](char32_t cp) {
    if (cp < 0x80) {
      char c = static_cast<char>(cp);
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      out.push_back((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '\'' ? c : '\x01');
      return;
    }
    if (cp >= kRemovedMarkLo && cp <= kRemovedMarkHi) return;
    const char* fold = lookup(kLetterFold, cp);
    out += fold ? fold : "\x01";
  });
  return out;
}

} // namespace everythingplayer::lyrics
