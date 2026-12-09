#include "Lyrics.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

// No fused multiply-adds: results must round exactly like the JS original
#pragma STDC FP_CONTRACT OFF

namespace everythingplayer::lyrics::letters {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

const double STAR_LOG_P = std::log(0.5);
struct Costs {
  double star_cost;
  double silence_cost;
};
constexpr Costs WHOLE_SONG = {0.5, 2};
constexpr Costs CHUNKED = {0.2, 2};
constexpr double VOICED = 0.2;
constexpr double QUIET = 0.05;
constexpr int QUIET_FRAMES = 25;
constexpr double CLOCK_STEP_MS = 100;
constexpr double WHISPER_MARGIN_S = 0.4;
constexpr double REPEAT_MARGIN_S = 0.9;
constexpr double PACE_WEIGHT = 1.5;
constexpr int MIN_RUN = 3;
constexpr size_t MIN_PAIR_LETTERS = 9;
constexpr double MIN_PAIR_PROB = 0.65;
constexpr double SIMILAR_WORD = 80;
constexpr double SIMILAR_LINE = 85;
constexpr double DISAGREE_S = 1;

constexpr double MIN_AGREEING = 0.75;
constexpr double MIN_HEARD = 0.45;
constexpr double MAX_WEAK = 0.8;
constexpr double WEAK_CONFIDENCE = 0.1;
constexpr double LINE_MARGIN_S = 0.75;

const std::unordered_map<std::string, std::string>& numbers() {
  static const std::unordered_map<std::string, std::string> table = {
      {"0", "zero"}, {"1", "one"}, {"2", "two"}, {"3", "three"}, {"4", "four"}, {"5", "five"}, {"6", "six"},
      {"7", "seven"}, {"8", "eight"}, {"9", "nine"}, {"10", "ten"}, {"11", "eleven"}, {"12", "twelve"},
      {"13", "thirteen"}, {"14", "fourteen"}, {"15", "fifteen"}, {"16", "sixteen"}, {"17", "seventeen"},
      {"18", "eighteen"}, {"19", "nineteen"}, {"20", "twenty"}, {"30", "thirty"}, {"40", "forty"},
      {"50", "fifty"}, {"60", "sixty"}, {"70", "seventy"}, {"80", "eighty"}, {"90", "ninety"},
      {"100", "hundred"}, {"1000", "thousand"}};
  return table;
}

const std::unordered_map<std::string, std::string>& colloquial() {
  static const std::unordered_map<std::string, std::string> table = {
      {"gonna", "going"}, {"wanna", "want"},  {"gotta", "got"},     {"tryna", "trying"},
      {"kinda", "kind"},  {"sorta", "sort"},  {"outta", "out"},     {"cuz", "because"},
      {"cause", "because"}, {"bout", "about"}, {"til", "until"}};
  return table;
}

const std::unordered_set<std::string>& vocables() {
  static const std::unordered_set<std::string> set = {
      "aw", "ah",  "aah", "oh",   "ooh",  "ohh", "oo",  "ooo", "la",  "na",  "da",      "mm",
      "mmm", "hmm", "uh", "ay",   "ayy",  "ayo", "hey", "woah", "whoa", "wo", "ha",     "eh",
      "yeah", "yea", "ya", "yah", "huh",  "ooh-ooh", "doo", "ba", "woo", "mhm"};
  return set;
}

const std::string& equiv(const std::string& word) {
  auto it = colloquial().find(word);
  return it != colloquial().end() ? it->second : word;
}

bool isAlnum(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

std::string bareLetters(const std::string& letters) {
  std::string out;
  for (char c : letters) {
    if (c != '\'') out.push_back(c);
  }
  return out;
}

/** Similarity 0-100: twice the longest common subsequence over the total length */
double ratio(const std::string& a, const std::string& b) {
  if (a.size() + b.size() == 0) return 100;
  std::vector<uint16_t> previous(b.size() + 1, 0);
  std::vector<uint16_t> current(b.size() + 1, 0);
  for (size_t i = 1; i <= a.size(); i++) {
    for (size_t j = 1; j <= b.size(); j++) {
      current[j] = a[i - 1] == b[j - 1] ? previous[j - 1] + 1 : std::max(previous[j], current[j - 1]);
    }
    std::swap(previous, current);
  }
  return (200.0 * previous[b.size()]) / static_cast<double>(a.size() + b.size());
}

std::vector<std::string> splitBy(const std::string& text, char separator) {
  std::vector<std::string> out;
  std::string piece;
  for (char c : text) {
    if (c == separator) {
      out.push_back(piece);
      piece.clear();
    } else {
      piece.push_back(c);
    }
  }
  out.push_back(piece);
  return out;
}

std::string joinLetters(const std::vector<U16>& words) {
  std::string out;
  for (size_t i = 0; i < words.size(); i++) {
    if (i > 0) out.push_back(' ');
    out += lettersOf(words[i]);
  }
  return out;
}

bool allVocable(const std::vector<U16>& words) {
  return std::all_of(words.begin(), words.end(), isVocable);
}

struct Word {
  U16 text;
  int line;
};

struct Lyrics {
  std::vector<U16> lines;
  std::vector<Word> words;
  std::vector<std::string> letters;
  std::set<int> vocal_lines;
  std::map<int, int> first;
  std::vector<std::string> line_letters;
};

Lyrics lyricsOf(const U16& plain) {
  Lyrics lyrics;
  for (auto& line : align::sungLines(plain)) lyrics.lines.push_back(std::move(line.text));
  for (int l = 0; l < static_cast<int>(lyrics.lines.size()); l++) {
    if (allVocable(splitWords(lyrics.lines[l]))) lyrics.vocal_lines.insert(l);
  }
  for (int l = 0; l < static_cast<int>(lyrics.lines.size()); l++) {
    bool vocal = lyrics.vocal_lines.count(l) > 0;
    for (auto& text : splitWords(lyrics.lines[l])) lyrics.words.push_back({vocal ? U16() : std::move(text), l});
  }
  for (const auto& w : lyrics.words) lyrics.letters.push_back(lettersOf(w.text));
  for (int i = 0; i < static_cast<int>(lyrics.words.size()); i++) {
    if (!lyrics.letters[i].empty() && !lyrics.first.count(lyrics.words[i].line)) {
      lyrics.first[lyrics.words[i].line] = i;
    }
  }
  for (const auto& line : lyrics.lines) lyrics.line_letters.push_back(joinLetters(splitWords(line)));
  return lyrics;
}

/** `atob`: forgiving about ASCII whitespace and missing padding, throwing on anything else */
std::vector<uint8_t> decodeBase64(const std::string& text) {
  std::string data;
  for (char c : text) {
    if (c != ' ' && c != '\t' && c != '\n' && c != '\f' && c != '\r') data.push_back(c);
  }
  if (data.size() % 4 == 0) {
    for (int k = 0; k < 2 && !data.empty() && data.back() == '='; k++) data.pop_back();
  }
  if (data.size() % 4 == 1) throw std::invalid_argument("invalid base64");
  std::vector<uint8_t> out;
  out.reserve(data.size() * 3 / 4);
  uint32_t buffer = 0;
  int bits = 0;
  for (char c : data) {
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
    else if (c >= '0' && c <= '9') v = c - '0' + 52;
    else if (c == '+') v = 62;
    else if (c == '/') v = 63;
    else throw std::invalid_argument("invalid base64");
    buffer = (buffer << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
    }
  }
  return out;
}

double percentile90(const std::vector<double>& values) {
  if (values.empty()) return 0;
  std::vector<double> sorted = values;
  std::sort(sorted.begin(), sorted.end());
  double position = 0.9 * static_cast<double>(sorted.size() - 1);
  size_t i = static_cast<size_t>(std::floor(position));
  return i + 1 < sorted.size() ? sorted[i] + (sorted[i + 1] - sorted[i]) * (position - static_cast<double>(i))
                               : sorted[i];
}

/** Seconds of singing up to a time, so instrumental breaks cost nothing when judging pace */
struct Clock {
  double step_s = 0;
  int n = 0;
  std::vector<double> cum;
  /** Where singing starts after at least 0.3 s of quiet */
  std::vector<double> starts;
  /** End of the last sung passage */
  double last = 0;

  double at(double t) const {
    double k = std::min(static_cast<double>(n), std::max(0.0, std::floor(t / step_s)));
    return cum[static_cast<size_t>(k)];
  }

  /** The first time the clock reaches `c` */
  double timeOf(double c) const {
    int lo = 0;
    int hi = n + 1;
    while (lo < hi) {
      int mid = (lo + hi) >> 1;
      if (cum[mid] < c) lo = mid + 1;
      else hi = mid;
    }
    return lo * step_s;
  }
};

Clock clockOf(const std::vector<double>& rms, double frame_s) {
  Clock clock;
  int group = std::max(1, static_cast<int>(jsRound(CLOCK_STEP_MS / 1000 / frame_s)));
  clock.step_s = group * frame_s;
  const int n = static_cast<int>(rms.size()) / group;
  clock.n = n;
  std::vector<double> level(n);
  for (int k = 0; k < n; k++) {
    double sum = 0;
    for (int t = k * group; t < (k + 1) * group; t++) sum += rms[t] * rms[t];
    level[k] = std::sqrt(sum / group);
  }
  double p90 = percentile90(level);
  std::vector<bool> on(n);
  for (int k = 0; k < n; k++) on[k] = level[k] > VOICED * p90;
  clock.cum.assign(n + 1, 0);
  for (int k = 0; k < n; k++) clock.cum[k + 1] = clock.cum[k] + (on[k] ? clock.step_s : 0);
  auto quiet = [&](int k) { return k >= 2 && !on[k] && !on[k - 1] && !on[k - 2]; };
  for (int k = 1; k < n; k++) {
    if (on[k] && quiet(k - 1)) clock.starts.push_back(k * clock.step_s);
  }
  int last_on = -1;
  for (int k = n - 1; k >= 0; k--) {
    if (on[k]) {
      last_on = k;
      break;
    }
  }
  clock.last = (last_on >= 0 ? last_on + 1 : n) * clock.step_s;
  return clock;
}

struct Heard {
  std::string letters;
  double start_s;
  double probability;
};

struct Repeat {
  double start_s;
  double end_s;
  double lag_s;
};

struct Evidence {
  int frames = 0;
  double frame_s = 0;
  double duration_s = 0;
  /** Letter log-probabilities, frame-major, `alphabet.size()` per frame */
  std::vector<float> log_p;
  int width = 0;
  std::unordered_map<char, int> column;
  std::vector<uint8_t> voiced;
  std::vector<uint8_t> quiet;
  Clock clock;
  std::vector<Heard> heard;
  std::vector<double> downbeats_s;
  std::vector<Repeat> repeats;
};

std::optional<Evidence> evidenceOf(const Alignment& alignment) {
  const U16& alphabet = alignment.alphabet;
  auto letters = decodeBase64(alignment.letters);
  auto loudness = decodeBase64(alignment.loudness);
  const int frames = static_cast<int>(loudness.size());
  if (frames == 0 || letters.size() != static_cast<size_t>(frames) * alphabet.size() || alphabet.empty() ||
      alphabet[0] != u'-') {
    return std::nullopt;
  }
  Evidence ev;
  ev.frames = frames;
  ev.width = static_cast<int>(alphabet.size());
  ev.log_p.resize(letters.size());
  for (size_t i = 0; i < letters.size(); i++) {
    ev.log_p[i] = static_cast<float>(-static_cast<double>(letters[i]) / alignment.letter_scale);
  }
  std::vector<double> rms(frames);
  for (int t = 0; t < frames; t++) {
    double x = loudness[t] / 127.5;
    rms[t] = x * x;
  }
  double p90 = percentile90(rms);
  ev.voiced.assign(frames, 0);
  ev.quiet.assign(frames, 0);
  const int half = QUIET_FRAMES >> 1;
  double window = 0;
  for (int t = 0; t < std::min(frames, half); t++) window += rms[t];
  for (int t = 0; t < frames; t++) {
    if (t + half < frames) window += rms[t + half];
    if (t - half - 1 >= 0) window -= rms[t - half - 1];
    ev.voiced[t] = rms[t] > VOICED * p90 ? 1 : 0;
    ev.quiet[t] = window / QUIET_FRAMES < QUIET * p90 ? 1 : 0;
  }
  ev.frame_s = alignment.frame_ms / 1000;
  ev.duration_s = alignment.duration_ms / 1000;
  for (size_t i = 0; i < alphabet.size(); i++) {
    if (alphabet[i] < 0x80) ev.column[static_cast<char>(alphabet[i])] = static_cast<int>(i);
  }
  ev.clock = clockOf(rms, ev.frame_s);
  for (const auto& w : alignment.words) ev.heard.push_back({lettersOf(w.text), w.start_ms / 1000, w.probability});
  for (double ms : alignment.downbeats_ms) ev.downbeats_s.push_back(ms / 1000);
  for (const auto& r : alignment.repeats) ev.repeats.push_back({r.start_ms / 1000, r.end_ms / 1000, r.lag_ms / 1000});
  return ev;
}

/** Emissions with the star column added: free in quiet, `star_cost` per frame of singing; letters cost `silence_cost` in near silence */
std::vector<float> emissions(const Evidence& ev, Costs cost) {
  const int width = ev.width + 1;
  std::vector<float> out(static_cast<size_t>(ev.frames) * width);
  for (int t = 0; t < ev.frames; t++) {
    double silent = ev.quiet[t] ? cost.silence_cost : 0;
    size_t row = static_cast<size_t>(t) * width;
    size_t source = static_cast<size_t>(t) * (width - 1);
    out[row] = ev.log_p[source];
    for (int c = 1; c < width - 1; c++) out[row + c] = static_cast<float>(ev.log_p[source + c] - silent);
    out[row + width - 1] = static_cast<float>(STAR_LOG_P - (ev.voiced[t] ? cost.star_cost : 0));
  }
  return out;
}

struct Span {
  int start;
  int end;
  double score;
};

/**
 * CTC forced alignment (Viterbi) of `tokens` over frames [from, to) of `emis`; star tokens absorb unmatched audio.
 * Returns each token's [first frame, last frame] and mean probability, or nothing when the frames are too few.
 */
std::optional<std::vector<Span>> forceAlign(const std::vector<float>& emis, int width, int from, int to,
                                            const std::vector<int>& tokens) {
  const int frames = to - from;
  const int L = static_cast<int>(tokens.size());
  const int S = 2 * L + 1;
  if (L == 0 || 2 * L + 1 > frames) return std::nullopt;
  std::vector<int> label(S);
  for (int s = 0; s < S; s++) label[s] = s % 2 == 0 ? 0 : tokens[(s - 1) >> 1];
  std::vector<uint8_t> can_skip(S, 0);
  for (int s = 3; s < S; s += 2) can_skip[s] = label[s] != label[s - 2] ? 1 : 0;
  std::vector<double> previous(S, -kInf);
  std::vector<double> current(S);
  std::vector<uint8_t> back(static_cast<size_t>(frames) * S, 0);
  auto e = [&](int frame, int column) { return static_cast<double>(emis[static_cast<size_t>(frame) * width + column]); };
  previous[0] = e(from, label[0]);
  previous[1] = e(from, label[1]);
  for (int t = 1; t < frames; t++) {
    const int lo = std::max(0, S - 2 * (frames - t));
    const int hi = std::min(S, 2 * t + 2);
    std::fill(current.begin(), current.end(), -kInf);
    for (int s = lo; s < hi; s++) {
      double best = previous[s];
      uint8_t from_s = 0;
      if (s > 0 && previous[s - 1] > best) {
        best = previous[s - 1];
        from_s = 1;
      }
      if (can_skip[s] && previous[s - 2] > best) {
        best = previous[s - 2];
        from_s = 2;
      }
      if (best == -kInf) continue;
      current[s] = best + e(from + t, label[s]);
      back[static_cast<size_t>(t) * S + s] = from_s;
    }
    std::swap(previous, current);
  }
  int s = previous[S - 1] >= previous[S - 2] ? S - 1 : S - 2;
  if (previous[s] == -kInf) return std::nullopt;
  struct Acc {
    int start = -1;
    int end = -1;
    double score = 0;
    int n = 0;
  };
  std::vector<Acc> spans(L);
  for (int t = frames - 1; t >= 0; t--) {
    if (s % 2 == 1) {
      auto& span = spans[(s - 1) >> 1];
      if (span.end < 0) span.end = t;
      span.start = t;
      span.score += std::exp(e(from + t, label[s]));
      span.n++;
    }
    if (t > 0) s -= back[static_cast<size_t>(t) * S + s];
  }
  std::vector<Span> out;
  for (const auto& span : spans) out.push_back({span.start, span.end, span.n > 0 ? span.score / span.n : 0});
  return out;
}

using Times = std::vector<std::optional<double>>;

/** Each word's first and last frame (or seconds) and its letters' mean probability; empty for words not aligned */
struct WordTimes {
  Times onset;
  Times end;
  Times confidence;
};

/** Aligns words [from, to) over frames [f0, f1), a star between lines */
WordTimes alignWords(const Evidence& ev, const std::vector<float>& emis, const std::vector<Word>& words,
                     const std::vector<std::string>& letters, int from, int to, int f0, int f1) {
  const int width = ev.width + 1;
  const int star = width - 1;
  std::vector<int> tokens = {star};
  std::vector<int> owner = {-1};
  std::optional<int> previous_line;
  for (int i = from; i < to; i++) {
    const auto& text = letters[i];
    if (text.empty()) continue;
    int line = words[i].line;
    if (previous_line && line != *previous_line) {
      tokens.push_back(star);
      owner.push_back(-1);
    }
    previous_line = line;
    for (char c : text) {
      auto it = ev.column.find(c);
      tokens.push_back(it != ev.column.end() ? it->second : 0);
      owner.push_back(i);
    }
  }
  if (owner.back() != -1) {
    tokens.push_back(star);
    owner.push_back(-1);
  }
  WordTimes out{Times(to - from), Times(to - from), Times(to - from)};
  bool any = std::any_of(owner.begin(), owner.end(), [](int o) { return o >= 0; });
  auto spans = any ? forceAlign(emis, width, f0, f1, tokens) : std::nullopt;
  if (!spans) return out;
  std::map<int, std::vector<double>> scores;
  for (size_t k = 0; k < spans->size(); k++) {
    int i = owner[k];
    if (i < 0) continue;
    const auto& span = (*spans)[k];
    if (!out.onset[i - from]) out.onset[i - from] = f0 + span.start;
    out.end[i - from] = f0 + span.end + 1;
    scores[i].push_back(span.score);
  }
  for (const auto& [i, list] : scores) {
    double sum = 0;
    for (double x : list) sum += x;
    out.confidence[i - from] = sum / static_cast<double>(list.size());
  }
  return out;
}

/** (word, seconds, weight, margin in seconds) */
struct Point {
  int word;
  double t;
  double weight;
  double margin;
};

int letteredCount(const Lyrics& lyrics, int a, int b) {
  int count = 0;
  for (int i = std::max(0, a); i < std::min(b, static_cast<int>(lyrics.letters.size())); i++) {
    if (!lyrics.letters[i].empty()) count++;
  }
  return count;
}

/**
 * Word times in seconds, aligning each chunk between consecutive anchors against its own audio (plus the anchors' margins).
 * With a clock, the open-ended first and last chunks only get as much singing time as their words need at a slow pace.
 */
WordTimes chunkAlign(const Evidence& ev, const std::vector<float>& emis, const Lyrics& lyrics,
                     const std::vector<Point>& anchors, bool bounded) {
  const int n = static_cast<int>(lyrics.words.size());
  const auto& clock = ev.clock;
  const double duration_s = ev.duration_s;
  const double frame_s = ev.frame_s;
  double head = 0;
  double tail = duration_s;
  if (bounded && !anchors.empty()) {
    auto need = [&](int k) { return std::max(12.0, (2.5 * k * clock.at(duration_s)) / std::max(1, n)); };
    const auto& first = anchors.front();
    const auto& last = anchors.back();
    head = clock.timeOf(std::max(0.0, clock.at(first.t) - need(letteredCount(lyrics, 0, first.word))));
    tail = std::max(last.t, clock.timeOf(clock.at(last.t) + need(letteredCount(lyrics, last.word, n))) + 1);
    head = std::min(head, first.t);
  }
  std::vector<Point> bounds;
  bounds.push_back({0, head, 0, 0});
  bounds.insert(bounds.end(), anchors.begin(), anchors.end());
  bounds.push_back({n, std::min(duration_s, tail), 0, 0});
  WordTimes out{Times(n), Times(n), Times(n)};
  for (size_t k = 0; k + 1 < bounds.size(); k++) {
    const auto& a = bounds[k];
    const auto& b = bounds[k + 1];
    if (b.word <= a.word) continue;
    int f0 = static_cast<int>(std::max(0.0, std::trunc((a.t - a.margin) / frame_s)));
    int f1 = static_cast<int>(std::min(static_cast<double>(ev.frames), std::trunc((b.t + b.margin) / frame_s) + 1));
    if (f1 - f0 > 4) {
      auto chunk = alignWords(ev, emis, lyrics.words, lyrics.letters, a.word, b.word, f0, f1);
      for (size_t j = 0; j < chunk.onset.size(); j++) {
        if (!chunk.onset[j]) continue;
        out.onset[a.word + j] = *chunk.onset[j] * frame_s;
        out.end[a.word + j] = *chunk.end[j] * frame_s;
        out.confidence[a.word + j] = chunk.confidence[j];
      }
    }
    std::vector<int> lettered;
    for (int i = a.word; i < b.word; i++) {
      if (!lyrics.letters[i].empty()) lettered.push_back(i);
    }
    if (!lettered.empty() && std::all_of(lettered.begin(), lettered.end(), [&](int i) { return !out.onset[i]; })) {
      const double count = static_cast<double>(lettered.size());
      for (size_t j = 0; j < lettered.size(); j++) {
        int i = lettered[j];
        out.onset[i] = a.t + ((b.t - a.t) * static_cast<double>(j)) / count;
        out.end[i] = a.t + ((b.t - a.t) * static_cast<double>(j + 1)) / count;
        out.confidence[i] = 0;
      }
    }
  }
  return out;
}

struct LineStarts {
  Times starts;
  std::vector<double> confidence;
};

LineStarts lineStarts(const Lyrics& lyrics, const Times& onset, const Times& confidence) {
  LineStarts out;
  for (int l = 0; l < static_cast<int>(lyrics.lines.size()); l++) {
    std::optional<double> start;
    double sum = 0;
    int count = 0;
    for (size_t i = 0; i < lyrics.words.size(); i++) {
      if (lyrics.words[i].line != l || !onset[i]) continue;
      if (!start) start = onset[i];
      if (confidence[i]) {
        sum += *confidence[i];
        count++;
      }
    }
    out.starts.push_back(start);
    out.confidence.push_back(count > 0 ? sum / count : 0);
  }
  return out;
}

struct WordMatcher {
  std::map<std::pair<std::string, std::string>, bool> memo;

  bool operator()(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    if (equiv(a) == equiv(b)) return true;
    if (a.size() <= 3 || b.size() <= 3) return false;
    auto key = std::make_pair(a, b);
    auto it = memo.find(key);
    if (it != memo.end()) return it->second;
    bool r = ratio(a, b) >= SIMILAR_WORD;
    memo.emplace(std::move(key), r);
    return r;
  }
};

/**
 * Runs of MIN_RUN or more heard words matching consecutive lyric words. A run that fits several places in the lyrics
 * (a repeated chorus) is offered at each, its weight split between them.
 */
std::vector<Point> whisperPoints(const Evidence& ev, const Lyrics& lyrics) {
  std::vector<std::string> h;
  for (const auto& w : ev.heard) h.push_back(bareLetters(w.letters));
  std::vector<std::string> L;
  for (const auto& l : lyrics.letters) L.push_back(bareLetters(l));
  WordMatcher match;
  std::vector<std::pair<int, std::vector<std::pair<int, int>>>> by_heard;
  for (int i = 0; i < static_cast<int>(h.size()); i++) {
    for (int p = 0; p < static_cast<int>(L.size()); p++) {
      if (!match(h[i], L[p]) || (i > 0 && p > 0 && match(h[i - 1], L[p - 1]))) continue;
      int k = 0;
      while (i + k < static_cast<int>(h.size()) && p + k < static_cast<int>(L.size()) && match(h[i + k], L[p + k])) k++;
      bool pair_ok = k == 2 && L[p].size() + L[p + 1].size() >= MIN_PAIR_LETTERS &&
                     (ev.heard[i].probability + ev.heard[i + 1].probability) / 2 >= MIN_PAIR_PROB;
      if (k >= MIN_RUN || pair_ok) {
        if (by_heard.empty() || by_heard.back().first != i) by_heard.push_back({i, {}});
        by_heard.back().second.emplace_back(p, k);
      }
    }
  }
  std::vector<Point> points;
  for (const auto& [i, places] : by_heard) {
    for (const auto& [p, k] : places) {
      double w = 0;
      for (int j = 0; j < k; j++) w += ev.heard[i + j].probability;
      w /= static_cast<double>(places.size());
      for (int j = 0; j < k; j++) {
        points.push_back({p + j, ev.heard[i + j].start_s, (w / k) * (1 + 0.2 * k), WHISPER_MARGIN_S});
      }
    }
  }
  return points;
}

struct TextRepeat {
  int a;
  int b;
  int n;
};

/** Lines a..a+n-1 sung again as b..b+n-1 (fuzzy line match), runs of two lines or more */
std::vector<TextRepeat> textRepeats(const Lyrics& lyrics) {
  const int n = static_cast<int>(lyrics.lines.size());
  std::vector<std::vector<uint8_t>> same(n, std::vector<uint8_t>(n, 0));
  for (int a = 0; a < n; a++) {
    for (int b = a + 1; b < n; b++) {
      const auto& x = lyrics.line_letters[a];
      const auto& y = lyrics.line_letters[b];
      same[a][b] = !x.empty() && !y.empty() && ratio(x, y) >= SIMILAR_LINE ? 1 : 0;
    }
  }
  std::vector<TextRepeat> out;
  for (int a = 0; a < n; a++) {
    for (int b = a + 1; b < n; b++) {
      if (!same[a][b] || (a > 0 && same[a - 1][b - 1])) continue;
      int k = 0;
      while (a + k < b && b + k < n && same[a + k][b + k]) k++;
      if (k >= 2) out.push_back({a, b, k});
    }
  }
  return out;
}

/**
 * Whisper anchors copied across repeats: an anchor in one occurrence of a repeated lyric block lands at the same
 * place in the other, shifted by the lag of a repeated vocal passage that covers it.
 */
std::vector<Point> repeatPoints(const Evidence& ev, const Lyrics& lyrics, const std::vector<Point>& points) {
  std::vector<Point> out;
  for (const auto& [a, b, n] : textRepeats(lyrics)) {
    for (const auto& point : points) {
      int line = lyrics.words[point.word].line;
      const int pairs[2][3] = {{a, b, 1}, {b, a, -1}};
      for (const auto& [from, to, sign] : pairs) {
        if (line < from || line >= from + n) continue;
        int target_line = to + (line - from);
        auto own = lyrics.first.find(line);
        int offset = point.word - (own != lyrics.first.end() ? own->second : point.word);
        auto target = lyrics.first.find(target_line);
        if (target == lyrics.first.end()) continue;
        int q = target->second;
        if (q + offset >= static_cast<int>(lyrics.words.size()) || lyrics.words[q + offset].line != target_line) continue;
        for (const auto& r : ev.repeats) {
          double lo = sign > 0 ? r.start_s - 1 : r.start_s + r.lag_s - 1;
          double hi = sign > 0 ? r.end_s + 1 : r.end_s + r.lag_s + 1;
          if (lo <= point.t && point.t <= hi) {
            out.push_back({q + offset, point.t + sign * r.lag_s, 0.6 * point.weight, REPEAT_MARGIN_S});
          }
        }
      }
    }
  }
  return out;
}

/** `x - y`, with NaN as 0, for a JS comparator chain */
double cmp(double x, double y) {
  double d = x - y;
  return std::isnan(d) ? 0 : d;
}

/**
 * The heaviest chain of points increasing in word and time at a plausible rate. Each step pays for how far its pace
 * (seconds of singing per word) is from the song's average, so a chorus heard once attaches to the occurrence that
 * keeps the pace even.
 */
std::vector<Point> chain(const Evidence& ev, const std::vector<Point>& raw, int n_words) {
  std::vector<Point> points;
  for (const auto& p : raw) {
    bool seen = std::any_of(points.begin(), points.end(), [&](const Point& q) {
      return q.word == p.word && q.t == p.t && q.weight == p.weight && q.margin == p.margin;
    });
    if (!seen) points.push_back(p);
  }
  std::stable_sort(points.begin(), points.end(), [](const Point& x, const Point& y) {
    double c = cmp(x.t, y.t);
    if (c == 0) c = x.word - y.word;
    if (c == 0) c = cmp(y.weight, x.weight);
    return c < 0;
  });
  if (points.empty()) return {};
  const auto& clock = ev.clock;
  const double duration_s = ev.duration_s;
  const double rate = clock.at(duration_s) / std::max(1, n_words);
  auto pace = [&](double pa, double ta, double pb, double tb) {
    return PACE_WEIGHT * std::abs(std::log((clock.at(tb) - clock.at(ta) + 2) / ((pb - pa) * rate + 2)));
  };
  const size_t count = points.size();
  std::vector<double> best(count);
  std::vector<int> previous(count, -1);
  for (size_t j = 0; j < count; j++) {
    const auto& pj = points[j];
    best[j] = pj.weight - pace(0, 0, pj.word, pj.t);
    for (size_t i = 0; i < j; i++) {
      const auto& pi = points[i];
      int dp = pj.word - pi.word;
      double dt = pj.t - pi.t;
      if (dp <= 0 || dt <= 0.08 * dp || dt > 3 * dp + 45) continue;
      double c = best[i] + pj.weight - pace(pi.word, pi.t, pj.word, pj.t);
      if (c > best[j]) {
        best[j] = c;
        previous[j] = static_cast<int>(i);
      }
    }
  }
  int j = 0;
  double top = -kInf;
  for (size_t k = 0; k < count; k++) {
    double final_score = best[k] - pace(points[k].word, points[k].t, n_words, duration_s);
    if (final_score > top) {
      top = final_score;
      j = static_cast<int>(k);
    }
  }
  std::vector<Point> path;
  for (; j >= 0; j = previous[j]) path.push_back(points[j]);
  std::reverse(path.begin(), path.end());
  std::set<int> words;
  std::vector<Point> out;
  for (const auto& p : path) {
    if (words.insert(p.word).second) out.push_back(p);
  }
  return out;
}

/**
 * Vocable-only lines go where singing starts again between the lines around them (snapped to a near downbeat),
 * else on downbeats spread evenly between those lines.
 */
Times placeVocalLines(const Evidence& ev, const Lyrics& lyrics, const Times& starts) {
  Times out = starts;
  const auto& db = ev.downbeats_s;
  auto on_downbeat = [&](double t, double a, double b) {
    if (db.empty()) return t;
    double d = db[0];
    for (double x : db) {
      if (std::abs(x - t) < std::abs(d - t)) d = x;
    }
    return a < d && d < b && std::abs(d - t) < 0.6 ? d : t;
  };
  const int n = static_cast<int>(out.size());
  for (int l = 0; l < n;) {
    if (!lyrics.vocal_lines.count(l) || out[l]) {
      l++;
      continue;
    }
    int j = l;
    while (j < n && lyrics.vocal_lines.count(j)) j++;
    const int k = j - l;
    std::optional<double> before;
    for (int q = l - 1; q >= 0 && !before; q--) before = out[q];
    std::optional<double> after;
    for (int q = j; q < n && !after; q++) after = out[q];
    const double end = ev.clock.last;
    const double a = before ? *before : std::max(0.0, ((after && *after != 0) ? *after : end) - 4 * (k + 1));
    const double b = after ? *after : end;
    std::vector<double> targets;
    for (int q = 0; q < k; q++) targets.push_back(a + ((b - a) * (q + 1)) / (k + 1));
    std::vector<double> candidates;
    for (double t : ev.clock.starts) {
      if (a + 1 < t && t < b - 0.5) candidates.push_back(t);
    }
    if (static_cast<int>(candidates.size()) >= k) {
      std::vector<double> picked;
      int lo = 0;
      for (int q = 0; q < k; q++) {
        double t = targets[q];
        int hi = static_cast<int>(candidates.size()) - (k - q - 1);
        int c = lo;
        for (int x = lo; x < hi; x++) {
          if (std::abs(candidates[x] - t) < std::abs(candidates[c] - t)) c = x;
        }
        picked.push_back(candidates[c]);
        lo = c + 1;
      }
      targets = picked;
    }
    for (int q = 0; q < k; q++) out[l + q] = on_downbeat(targets[q], a, b);
    l = j;
  }
  return out;
}

std::vector<std::string> spaceWords(const std::string& line_letters) {
  std::vector<std::string> out;
  for (const auto& w : splitBy(line_letters, ' ')) {
    std::string bare = bareLetters(w);
    if (!bare.empty()) out.push_back(std::move(bare));
  }
  return out;
}

/** Share of line l's words (`line_letters`) Whisper heard while that line was (per these starts) being sung */
double heardShare(const Evidence& ev, const std::vector<std::string>& line_letters, const Times& starts, int l,
                  const std::vector<std::string>* core_letters = nullptr) {
  if (!starts[l]) return 0;
  const double s = *starts[l];
  double next = s + 6;
  for (size_t q = l + 1; q < starts.size(); q++) {
    if (starts[q] && *starts[q] > s) {
      next = *starts[q];
      break;
    }
  }
  const double until = std::min(next, s + 12) + 1;
  std::vector<std::string> window;
  for (const auto& w : ev.heard) {
    if (s - 1 <= w.start_s && w.start_s < until) window.push_back(bareLetters(w.letters));
  }
  auto words = spaceWords(line_letters[l]);
  if (words.empty() || window.empty()) return 0;
  auto count_hits = [&](const std::vector<std::string>& list) {
    if (list.empty()) return 0.0;
    size_t hit = 0;
    for (const auto& x : list) {
      bool found = std::any_of(window.begin(), window.end(), [&](const std::string& w) {
        return x == w || equiv(x) == equiv(w) || (x.size() > 3 && ratio(x, w) >= SIMILAR_WORD);
      });
      if (found) hit++;
    }
    return static_cast<double>(hit) / static_cast<double>(list.size());
  };
  double full = count_hits(words);
  if (core_letters && !(*core_letters)[l].empty()) {
    auto core = spaceWords((*core_letters)[l]);
    if (!core.empty() && core.size() < words.size()) return std::max(full, count_hits(core));
  }
  return full;
}

/**
 * `whole`'s line starts, except blocks of lines where `chunked` disagrees by more than DISAGREE_S and Whisper heard
 * those lines' words better at `chunked`'s times.
 */
Times arbitrate(const Evidence& ev, const Lyrics& lyrics, const Times& whole, const Times& chunked) {
  Times out = whole;
  const int n = static_cast<int>(whole.size());
  auto apart = [&](int l) { return whole[l] && chunked[l] && std::abs(*whole[l] - *chunked[l]) > DISAGREE_S; };
  for (int l = 0; l < n;) {
    if (!apart(l)) {
      l++;
      continue;
    }
    int j = l;
    while (j < n && apart(j)) j++;
    double whole_heard = 0;
    double chunked_heard = 0;
    for (int q = l; q < j; q++) {
      whole_heard += heardShare(ev, lyrics.line_letters, whole, q);
      chunked_heard += heardShare(ev, lyrics.line_letters, chunked, q);
    }
    if (chunked_heard > whole_heard) {
      for (int q = l; q < j; q++) out[q] = chunked[q];
    }
    l = j;
  }
  return out;
}

struct Solved {
  Parsed lyrics;
  bool confident = false;
  Lyrics text;
  /** Word times from the pass each line's start was taken from */
  WordTimes words;
  Evidence ev;
};

std::optional<Solved> solve(const U16& plain, const Alignment& alignment) {
  auto evidence = evidenceOf(alignment);
  if (!evidence) return std::nullopt;
  Solved solved;
  solved.ev = std::move(*evidence);
  const Evidence& ev = solved.ev;
  solved.text = lyricsOf(plain);
  const Lyrics& lyrics = solved.text;
  std::vector<int> sung;
  for (int l = 0; l < static_cast<int>(lyrics.lines.size()); l++) {
    if (!lyrics.vocal_lines.count(l)) sung.push_back(l);
  }
  if (sung.size() < 2) return std::nullopt;
  const double sung_count = static_cast<double>(sung.size());

  auto whole_words = chunkAlign(ev, emissions(ev, WHOLE_SONG), lyrics, {}, false);
  auto whole_lines = lineStarts(lyrics, whole_words.onset, whole_words.confidence);
  auto whole = placeVocalLines(ev, lyrics, whole_lines.starts);

  auto heard = whisperPoints(ev, lyrics);
  auto raw = heard;
  auto repeated = repeatPoints(ev, lyrics, heard);
  raw.insert(raw.end(), repeated.begin(), repeated.end());
  auto anchors = chain(ev, raw, static_cast<int>(lyrics.words.size()));
  auto chunked_words = chunkAlign(ev, emissions(ev, CHUNKED), lyrics, anchors, true);
  auto chunked_lines = lineStarts(lyrics, chunked_words.onset, chunked_words.confidence);
  auto chunked = placeVocalLines(ev, lyrics, chunked_lines.starts);

  auto starts = arbitrate(ev, lyrics, whole, chunked);
  int compared = 0;
  int agree = 0;
  for (int l : sung) {
    if (!whole[l] || !chunked[l]) continue;
    compared++;
    if (std::abs(*whole[l] - *chunked[l]) <= DISAGREE_S) agree++;
  }
  double agreeing = compared == 0 ? 0 : static_cast<double>(agree) / compared;
  std::vector<std::string> core_letters;
  for (const auto& line : lyrics.lines) core_letters.push_back(joinLetters(splitWords(withoutParenGroups(line))));
  double heard_sum = 0;
  for (int l : sung) heard_sum += heardShare(ev, lyrics.line_letters, starts, l, &core_letters);
  double heard_mean = heard_sum / sung_count;
  int weak_count = 0;
  for (int l : sung) {
    double c = starts[l] != whole[l] ? chunked_lines.confidence[l] : whole_lines.confidence[l];
    if (c < WEAK_CONFIDENCE) weak_count++;
  }
  double weak = weak_count / sung_count;
  std::set<int> anchored_lines;
  for (const auto& a : anchors) anchored_lines.insert(lyrics.words[a.word].line);
  double anchored_share = static_cast<double>(anchored_lines.size()) / sung_count;
  solved.confident = (agreeing >= MIN_AGREEING && heard_mean >= MIN_HEARD && weak <= MAX_WEAK) ||
                     (heard_mean >= 0.55 && (agreeing >= 0.45 || anchored_share >= 0.35) && weak <= 0.85);

  const int n = static_cast<int>(starts.size());
  std::vector<double> filled(n);
  for (int l = 0; l < n; l++) {
    std::optional<double> s = starts[l];
    for (int q = l - 1; q >= 0 && !s; q--) s = starts[q];
    for (int q = l; q < n && !s; q++) s = starts[q];
    filled[l] = s.value_or(0);
  }
  for (int l = 1; l < n; l++) filled[l] = std::max(filled[l], filled[l - 1]);

  solved.lyrics.sync_type = SyncType::Line;
  for (int l = 0; l < n; l++) {
    solved.lyrics.lines.push_back({lyrics.lines[l], jsRound(std::max(0.0, filled[l]) * 1000), std::nullopt, std::nullopt});
  }
  const size_t words = lyrics.words.size();
  solved.words = {Times(words), Times(words), Times(words)};
  for (size_t i = 0; i < words; i++) {
    int line = lyrics.words[i].line;
    const auto& from = starts[line] != whole[line] ? chunked_words : whole_words;
    solved.words.onset[i] = from.onset[i];
    solved.words.end[i] = from.end[i];
    solved.words.confidence[i] = from.confidence[i];
  }
  return solved;
}

struct WordTime {
  std::optional<double> start;
  std::optional<double> end;
  std::optional<double> confidence;
};

/**
 * A line's words as segments (text keeps its trailing space), from each word's times in seconds; words without
 * letters join the word before them. Each word lasts until the next starts. Nothing when the line's letters were
 * barely found.
 */
std::optional<std::vector<Segment>> segmentsOf(const U16& text, const std::vector<WordTime>& times) {
  auto tokens = wordTokens(trim(text));
  size_t found = 0;
  double confidence = 0;
  for (const auto& t : times) {
    if (t.start && t.end) {
      found++;
      confidence += t.confidence.value_or(0);
    }
  }
  if (tokens.size() != times.size() || found == 0) return std::nullopt;
  if (confidence / static_cast<double>(found) < WEAK_CONFIDENCE) return std::nullopt;
  struct Timed {
    U16 text;
    double start;
    double end;
  };
  std::vector<Timed> words;
  U16 pending;
  for (size_t i = 0; i < tokens.size(); i++) {
    const auto& [start, end, _] = times[i];
    if (!start || !end) {
      if (!words.empty()) words.back().text += tokens[i];
      else pending += tokens[i];
      continue;
    }
    double previous = words.empty() ? -kInf : words.back().start;
    words.push_back({pending + tokens[i], std::max(*start, previous), *end});
    pending.clear();
  }
  std::vector<Segment> out;
  for (size_t i = 0; i < words.size(); i++) {
    double start_ms = jsRound(words[i].start * 1000);
    double end_ms = i + 1 < words.size() ? jsRound(words[i + 1].start * 1000)
                                         : jsRound(std::max(words[i].end, words[i].start) * 1000);
    out.push_back({words[i].text, start_ms, std::max(start_ms, end_ms)});
  }
  return out;
}

/** Extends a line's last word end across held singing in `ev.voiced` (before the next line starts). */
double extendLineEnd(const Evidence& ev, double raw_end_s, double limit_s) {
  double max_end = std::min(limit_s, raw_end_s + 2.5);
  int f = static_cast<int>(std::max(0.0, std::floor(raw_end_s / ev.frame_s)));
  int stop = static_cast<int>(std::min(static_cast<double>(ev.frames), std::ceil(max_end / ev.frame_s)));
  int dips = 0;
  int last_voiced = f;
  for (; f < stop; f++) {
    if (ev.voiced[f]) {
      dips = 0;
      last_voiced = f + 1;
    } else if (++dips > 2) {
      break;
    }
  }
  return std::max(raw_end_s, std::min(limit_s, last_voiced * ev.frame_s));
}

/** Last segment's end pushed across held singing, up to `limit_s` */
void extendSegments(const Evidence& ev, std::vector<Segment>& segments, double limit_s) {
  auto& last = segments.back();
  double raw_end = last.end_ms.value_or(last.start_ms);
  double extended = jsRound(extendLineEnd(ev, raw_end / 1000, limit_s) * 1000);
  if (extended > raw_end) last.end_ms = extended;
}

/** Syllable-weighted fallback word segments when the alignment missed one line inside a confident word-synced song. */
std::optional<std::vector<Segment>> syllableSegmentsInSpan(const U16& text, double start_ms, double end_ms) {
  auto tokens = wordTokens(trim(text));
  if (tokens.empty()) return std::nullopt;
  std::vector<double> weights;
  double total = 0;
  for (const auto& t : tokens) {
    weights.push_back(std::max(0.5, align::wordSyllables(t)));
    total += weights.back();
  }
  double safe_end = std::max(start_ms + 100, end_ms);
  double acc = 0;
  std::vector<Segment> out;
  for (size_t i = 0; i < tokens.size(); i++) {
    double s = jsRound(start_ms + ((safe_end - start_ms) * acc) / total);
    acc += weights[i];
    double e = jsRound(start_ms + ((safe_end - start_ms) * acc) / total);
    out.push_back({tokens[i], s, std::max(s, e)});
  }
  return out;
}

std::vector<WordTime> secondsOf(const Evidence& ev, const WordTimes& times, size_t count) {
  std::vector<WordTime> out;
  for (size_t i = 0; i < count; i++) {
    out.push_back({times.onset[i] ? std::optional<double>(*times.onset[i] * ev.frame_s) : std::nullopt,
                   times.end[i] ? std::optional<double>(*times.end[i] * ev.frame_s) : std::nullopt,
                   times.confidence[i]});
  }
  return out;
}

std::vector<Word> lineZeroWords(const std::vector<U16>& tokens) {
  std::vector<Word> words;
  for (const auto& t : tokens) words.push_back({t, 0});
  return words;
}

/** Aligns core words (without parenthesized adlibs) when full-line alignment fails, keeping segments matching `text`. */
std::optional<std::vector<Segment>> alignWithoutAdlibs(const Evidence& ev, const std::vector<float>& emis,
                                                       const U16& text, int f0, int f1) {
  if (!hasParenGroup(text)) return std::nullopt;
  auto tokens = wordTokens(trim(text));
  if (tokens.empty()) return std::nullopt;
  int depth = 0;
  std::vector<size_t> core_idx;
  for (size_t i = 0; i < tokens.size(); i++) {
    const auto& tok = tokens[i];
    int opens = static_cast<int>(std::count(tok.begin(), tok.end(), u'('));
    int closes = static_cast<int>(std::count(tok.begin(), tok.end(), u')'));
    bool inside = depth > 0 || trim(tok).rfind(u"(", 0) == 0;
    depth = std::max(0, depth + opens - closes);
    if (!inside && !lettersOf(tok).empty()) core_idx.push_back(i);
  }
  if (core_idx.empty() || core_idx.size() == tokens.size()) return std::nullopt;
  std::vector<U16> core_tokens;
  std::vector<std::string> core_letters;
  for (size_t i : core_idx) {
    core_tokens.push_back(tokens[i]);
    core_letters.push_back(lettersOf(tokens[i]));
  }
  auto times = alignWords(ev, emis, lineZeroWords(core_tokens), core_letters, 0, static_cast<int>(core_tokens.size()),
                          f0, f1);
  auto core_times = secondsOf(ev, times, core_tokens.size());
  std::vector<WordTime> full_times(tokens.size());
  for (size_t ci = 0; ci < core_idx.size(); ci++) full_times[core_idx[ci]] = core_times[ci];
  return segmentsOf(text, full_times);
}

/** Estimates global offset (seconds) between Whisper words and line-synced start times when consistent. */
double estimateLineOffset(const Evidence& ev, const std::vector<double>& starts_s,
                          const std::vector<std::string>& line_letters) {
  std::vector<double> diffs;
  for (size_t k = 0; k < starts_s.size(); k++) {
    double s = starts_s[k];
    std::vector<std::string> words;
    for (const auto& w : splitBy(line_letters[k], ' ')) {
      std::string bare = bareLetters(w);
      if (bare.size() >= 4) words.push_back(std::move(bare));
    }
    if (words.empty()) continue;
    const auto& first = words[0];
    for (const auto& w : ev.heard) {
      if (std::abs(w.start_s - s) <= 2.5 && ratio(bareLetters(w.letters), first) >= SIMILAR_WORD) {
        diffs.push_back(w.start_s - s);
        break;
      }
    }
  }
  if (diffs.size() < 4) return 0;
  std::sort(diffs.begin(), diffs.end());
  double med = diffs[diffs.size() >> 1];
  return std::abs(med) <= 2.5 ? med : 0;
}

} // namespace

std::string lettersOf(const U16& word) {
  std::string w = letterFold(word);
  size_t a = 0;
  size_t b = w.size();
  while (a < b && !isAlnum(w[a])) a++;
  while (b > a && !isAlnum(w[b - 1])) b--;
  auto number = numbers().find(w.substr(a, b - a));
  if (number != numbers().end()) return number->second;
  std::string out;
  for (char c : w) {
    if ((c >= 'a' && c <= 'z') || c == '\'') out.push_back(c);
  }
  a = 0;
  b = out.size();
  while (a < b && out[a] == '\'') a++;
  while (b > a && out[b - 1] == '\'') b--;
  return out.substr(a, b - a);
}

bool isVocable(const U16& word) {
  std::string w = lettersOf(word);
  if (w.empty() || vocables().count(w)) return true;
  if (w.size() < 3) return false;
  std::set<char> distinct(w.begin(), w.end());
  return distinct.size() <= 2 && std::all_of(w.begin(), w.end(), [](char c) {
           return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'h' || c == 'm' || c == 'y';
         });
}

std::optional<Parsed> lineSync(const U16& plain, const Alignment& alignment) {
  auto solved = solve(plain, alignment);
  if (!solved || !solved->confident) return std::nullopt;
  return std::move(solved->lyrics);
}

std::optional<Parsed> wordSync(const U16& plain, const Alignment& alignment) {
  auto solved = solve(plain, alignment);
  if (!solved || !solved->confident) return std::nullopt;
  const auto& placement = solved->lyrics;
  const auto& lyrics = solved->text;
  const auto& words = solved->words;
  const auto& ev = solved->ev;
  const size_t n = placement.lines.size();
  std::vector<std::optional<std::vector<Segment>>> raw_segments(n);
  for (size_t l = 0; l < n; l++) {
    if (lyrics.vocal_lines.count(static_cast<int>(l))) continue;
    const auto& line = placement.lines[l];
    std::vector<WordTime> times;
    for (size_t i = 0; i < lyrics.words.size(); i++) {
      if (lyrics.words[i].line != static_cast<int>(l)) continue;
      times.push_back({lyrics.letters[i].empty() ? std::nullopt : words.onset[i], words.end[i], words.confidence[i]});
    }
    auto segments = segmentsOf(line.text, times);
    if (!segments) continue;
    double line_start = *line.start_ms;
    if (segments->front().start_ms < line_start) {
      if (line_start - segments->front().start_ms > 500) continue;
      for (auto& seg : *segments) {
        seg.start_ms = std::max(line_start, seg.start_ms);
        if (seg.end_ms) seg.end_ms = std::max(seg.start_ms, *seg.end_ms);
      }
    }
    double next_start_s = l + 1 < n ? *placement.lines[l + 1].start_ms / 1000 : ev.duration_s;
    extendSegments(ev, *segments, next_start_s);
    raw_segments[l] = std::move(segments);
  }
  bool has_worded = std::any_of(raw_segments.begin(), raw_segments.end(), [](const auto& s) { return s.has_value(); });
  Parsed out;
  out.lines = placement.lines;
  bool any_segments = false;
  for (size_t l = 0; l < n; l++) {
    if (lyrics.vocal_lines.count(static_cast<int>(l))) continue;
    const auto& line = placement.lines[l];
    auto segments = std::move(raw_segments[l]);
    if (!segments && has_worded) {
      double next_ms = l + 1 < n ? *placement.lines[l + 1].start_ms : jsRound(ev.duration_s * 1000);
      double est_end = std::min(next_ms, *line.start_ms + std::max(500.0, align::lineSyllables(line.text) * 250));
      segments = syllableSegmentsInSpan(line.text, *line.start_ms, est_end);
    }
    if (segments) {
      out.lines[l].segments = std::move(segments);
      any_segments = true;
    }
  }
  out.sync_type = any_segments ? SyncType::Word : SyncType::Line;
  return out;
}

std::optional<Parsed> wordSyncLines(const Parsed& lyrics, const Alignment& alignment) {
  if (lyrics.sync_type != SyncType::Line) return std::nullopt;
  auto evidence = evidenceOf(alignment);
  if (!evidence) return std::nullopt;
  const Evidence& ev = *evidence;
  std::vector<size_t> timed;
  for (size_t i = 0; i < lyrics.lines.size(); i++) {
    const auto& line = lyrics.lines[i];
    if (line.start_ms && !isHeader(line.text) && !trim(line.text).empty()) timed.push_back(i);
  }
  std::vector<std::string> line_letters;
  std::vector<std::string> core_letters;
  Times starts;
  std::vector<double> starts_s;
  std::vector<int> sung_k;
  for (size_t k = 0; k < timed.size(); k++) {
    const auto& line = lyrics.lines[timed[k]];
    auto tokens = splitSpace(trim(line.text));
    line_letters.push_back(joinLetters(tokens));
    core_letters.push_back(joinLetters(splitSpace(trim(withoutParenGroups(line.text)))));
    starts.push_back(*line.start_ms / 1000);
    starts_s.push_back(*line.start_ms / 1000);
    if (!allVocable(tokens)) sung_k.push_back(static_cast<int>(k));
  }
  if (sung_k.empty()) return std::nullopt;
  double heard_sum = 0;
  for (int k : sung_k) heard_sum += heardShare(ev, line_letters, starts, k, &core_letters);
  double heard_mean = heard_sum / static_cast<double>(sung_k.size());
  if (ev.heard.size() >= 10 && heard_mean < 0.2) return std::nullopt;
  double offset_s = estimateLineOffset(ev, starts_s, line_letters);
  auto emis = emissions(ev, CHUNKED);
  int sung = 0;
  int worded = 0;
  double conf_sum = 0;
  int conf_n = 0;
  std::vector<std::optional<std::vector<Segment>>> spans(lyrics.lines.size());
  std::map<size_t, double> line_limits_ms;
  for (size_t k = 0; k < timed.size(); k++) {
    size_t index = timed[k];
    const auto& line = lyrics.lines[index];
    auto tokens = splitSpace(trim(line.text));
    if (allVocable(tokens)) continue;
    sung++;
    double start_s = *line.start_ms / 1000;
    std::optional<double> next;
    if (k + 1 < timed.size()) next = *lyrics.lines[timed[k + 1]].start_ms / 1000;
    std::optional<double> own_end;
    if (line.end_ms && *line.end_ms > *line.start_ms && (!next || *line.end_ms / 1000 <= *next)) {
      own_end = *line.end_ms / 1000;
    }
    bool next_after = next && *next > start_s;
    double until = own_end ? *own_end : next_after ? *next : std::min(ev.duration_s, start_s + 10);
    line_limits_ms[index] = jsRound((next_after ? *next : until) * 1000);
    int f0 = static_cast<int>(std::max(0.0, std::trunc((start_s + offset_s - LINE_MARGIN_S) / ev.frame_s)));
    int f1 = static_cast<int>(
        std::min(static_cast<double>(ev.frames), std::trunc((until + offset_s + LINE_MARGIN_S) / ev.frame_s) + 1));
    std::vector<std::string> letters;
    for (const auto& t : tokens) letters.push_back(lettersOf(t));
    auto times = alignWords(ev, emis, lineZeroWords(tokens), letters, 0, static_cast<int>(tokens.size()), f0, f1);
    auto segments = segmentsOf(line.text, secondsOf(ev, times, tokens.size()));
    if (!segments) segments = alignWithoutAdlibs(ev, emis, line.text, f0, f1);
    if (!segments) continue;
    double line_conf = 0;
    int line_conf_n = 0;
    for (const auto& c : times.confidence) {
      if (c) {
        line_conf += *c;
        line_conf_n++;
      }
    }
    if (line_conf_n > 0) {
      conf_sum += line_conf / line_conf_n;
      conf_n++;
    }
    extendSegments(ev, *segments, next_after ? *next : ev.duration_s);
    worded++;
    spans[index] = std::move(segments);
  }
  double word_share = sung == 0 ? 0 : static_cast<double>(worded) / sung;
  double mean_conf = conf_n == 0 ? 0 : conf_sum / conf_n;
  bool ok = (heard_mean >= 0.4 && word_share >= 0.65) || (heard_mean >= 0.25 && word_share >= 0.75 && mean_conf >= 0.25) ||
            (ev.heard.size() < 10 && word_share >= 0.8 && mean_conf >= 0.3);
  if (!ok) return std::nullopt;
  Parsed out = lyrics;
  for (size_t index : timed) {
    auto& line = out.lines[index];
    if (allVocable(splitSpace(trim(line.text)))) continue;
    auto segs = std::move(spans[index]);
    if (!segs) {
      double start = *line.start_ms;
      auto limit = line_limits_ms.find(index);
      double end = line.end_ms ? *line.end_ms : start + std::max(500.0, align::lineSyllables(line.text) * 250);
      segs = syllableSegmentsInSpan(line.text, start,
                                    std::min(limit != line_limits_ms.end() ? limit->second : start + 4000, end));
    }
    if (segs) line.segments = std::move(segs);
  }
  out.sync_type = SyncType::Word;
  return out;
}

} // namespace everythingplayer::lyrics::letters
