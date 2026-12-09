#pragma once

#include <cmath>
#include <string>
#include <vector>

namespace everythingplayer::lyrics {

/** Lyrics text is handled as UTF-16 so lengths, indexing and regex classes match the JS original */
using U16 = std::u16string;

U16 toU16(const std::string& utf8);
std::string toU8(const U16& text);

/** JS `\s` (and what `String.prototype.trim` removes) */
bool isSpace(char16_t c);
U16 trim(const U16& text);
/** `text.split(/\s+/)`, empty pieces included */
std::vector<U16> splitSpace(const U16& text);
/** `text.split(/\s+/).filter(Boolean)` */
std::vector<U16> splitWords(const U16& text);
/** `text.match(/\S+\s*\/g) ?? []` */
std::vector<U16> wordTokens(const U16& text);
/** `text.split(' ')` */
std::vector<U16> splitOnSpace(const U16& text);
U16 join(const std::vector<U16>& parts, char16_t separator);
/** `text.replace(/\([^)]*\)/g, ' ')` */
U16 withoutParenGroups(const U16& text);
/** `/\([^)]*\)/.test(text)` */
bool hasParenGroup(const U16& text);

/** One of the CJK ranges the aligner counts a syllable per character for */
bool isCjk(char16_t c);
bool isHeader(const U16& line);

/** `word.toLowerCase().normalize('NFD')`, accents removed, kept to [a-z0-9] */
std::string bareFold(const U16& word);
/** `word.normalize('NFD')`, accents removed, lowercased, ’ as ', with \x01 for anything outside [a-z0-9'] */
std::string letterFold(const U16& word);

/** `Math.round` */
inline double jsRound(double x) {
  if (!std::isfinite(x)) return x;
  double r = std::floor(x);
  return x - r >= 0.5 ? r + 1 : r;
}

} // namespace everythingplayer::lyrics
