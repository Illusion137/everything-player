#include "Lyrics.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <unordered_map>
#include <utility>

// No fused multiply-adds: results must round exactly like the JS original
#pragma STDC FP_CONTRACT OFF

namespace everythingplayer::lyrics::align {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

constexpr double STEP_MS = 250;
constexpr double VOICE_LOW = 0.3;
constexpr double VOICE_HIGH = 0.7;
constexpr double MIN_MS_PER_SYLLABLE = 90;
constexpr double MIN_WORD_MS_PER_SYLLABLE = 60;
constexpr double MIN_SONG_MS_PER_SYLLABLE = 100;
constexpr double MAX_SONG_MS_PER_SYLLABLE = 900;
constexpr double MAX_LINE_VOICED_MS = 14000;
constexpr int MAX_LINE_CELLS = 480;
constexpr double SECTION_GAP_MS = 3000;
constexpr double INNER_GAP_MS = 2500;
constexpr int RATE_PASSES = 3;
constexpr double RATE_PRIOR_SYLLABLES = 12;

constexpr double W_RATE = 1;
constexpr double W_ONSET = 0.6;
constexpr double W_SILENT_START = 2;
constexpr double W_SECTION = 0.8;
constexpr double W_INNER_GAP = 0.5;

const double LINE_RATE_TOLERANCE = std::log(2.2);
constexpr double MIN_FITTING_LINES = 0.75;
constexpr double MIN_VOICED_STARTS = 0.8;
constexpr double MAX_MEAN_LINE_COST = 1.2;
constexpr double MAX_VOICED_SHARE = 0.94;
constexpr double MIN_WORD_SYNCED_LINES = 0.65;
constexpr double SYLLABLE_RATE_QUANTILE = 0.25;
constexpr double MIN_ESTIMATED_MS_PER_SYLLABLE = 150;
constexpr double MAX_ESTIMATED_MS_PER_SYLLABLE = 450;

constexpr double MIN_WORD_SIMILARITY = 0.6;
constexpr double SKIP_COST = 0.05;
constexpr size_t MIN_ANCHOR_LETTERS = 3;
constexpr double DEFAULT_MS_PER_SYLLABLE = 220;
constexpr double PULL_WEIGHT = 2;
constexpr double PULL_SIGMA_MS = 700;
constexpr double MAX_ERROR_MS = 10000;
constexpr double MIN_ANCHORED_LINES = 0.5;
constexpr double MIN_HEARD_MATCHED = 0.4;
constexpr double MAX_HELD_OUT_ERROR_MS = 3000;
constexpr double MIN_LATIN_WORDS = 0.5;

const std::unordered_map<std::string, std::string>& numbers() {
  static const std::unordered_map<std::string, std::string> table = {
      {"0", "zero"}, {"1", "one"}, {"2", "two"}, {"3", "three"}, {"4", "four"}, {"5", "five"}, {"6", "six"},
      {"7", "seven"}, {"8", "eight"}, {"9", "nine"}, {"10", "ten"}, {"11", "eleven"}, {"12", "twelve"},
      {"13", "thirteen"}, {"14", "fourteen"}, {"15", "fifteen"}, {"16", "sixteen"}, {"17", "seventeen"},
      {"18", "eighteen"}, {"19", "nineteen"}, {"20", "twenty"}, {"30", "thirty"}, {"40", "forty"},
      {"50", "fifty"}, {"60", "sixty"}, {"70", "seventy"}, {"80", "eighty"}, {"90", "ninety"},
      {"100", "hundred"}};
  return table;
}

/** Lowercase letters and digits only, accents removed */
std::string bareWord(const U16& word) {
  std::string bare = bareFold(word);
  auto it = numbers().find(bare);
  return it != numbers().end() ? it->second : bare;
}

bool isVowel(char c) {
  return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y';
}

bool inSet(char c, const char* set) {
  for (const char* p = set; *p; p++) {
    if (*p == c) return true;
  }
  return false;
}

bool endsWith(const std::string& s, const char* suffix) {
  size_t n = std::char_traits<char>::length(suffix);
  return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

double sumOf(const std::vector<double>& values) {
  double total = 0;
  for (double v : values) total += v;
  return total;
}

std::vector<double> sorted(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values;
}

struct Grid {
  int length = 0;
  std::vector<double> voiced;
  std::vector<double> cum;
  std::vector<double> onset;
  std::vector<double> silence_before;
};

std::vector<double> smoothedVoice(const std::vector<double>& voice) {
  const int len = static_cast<int>(voice.size());
  std::vector<double> out(voice.size());
  std::vector<double> window;
  for (int i = 0; i < len; i++) {
    int lo = std::max(0, i - 2);
    int hi = std::min(len, i + 3);
    window.assign(voice.begin() + lo, voice.begin() + hi);
    std::sort(window.begin(), window.end());
    out[i] = window[std::min(2, (hi - lo) / 2)];
  }
  return out;
}

double voiceAt(const Activity& vocals, const std::vector<double>& voice, double ms) {
  if (voice.empty()) return 0;
  double position = (ms - vocals.window_ms / 2) / vocals.hop_ms;
  if (position <= 0) return voice[0];
  if (position >= static_cast<double>(voice.size()) - 1) return voice.back();
  size_t i = static_cast<size_t>(std::floor(position));
  return voice[i] + (voice[i + 1] - voice[i]) * (position - static_cast<double>(i));
}

Grid gridOf(const Activity& vocals) {
  Grid grid;
  grid.length = std::max(1, static_cast<int>(std::ceil(vocals.duration_ms / STEP_MS)));
  const int length = grid.length;
  grid.voiced.assign(length, 0);
  grid.cum.assign(length + 1, 0);
  grid.onset.assign(length, 0);
  grid.silence_before.assign(length, 0);
  std::vector<double> voice = smoothedVoice(vocals.voice);
  for (int g = 0; g < length; g++) {
    double p = voiceAt(vocals, voice, g * STEP_MS + STEP_MS / 2);
    grid.voiced[g] = std::min(1.0, std::max(0.0, (p - VOICE_LOW) / (VOICE_HIGH - VOICE_LOW)));
    grid.cum[g + 1] = grid.cum[g] + grid.voiced[g] * STEP_MS;
  }
  for (int g = 0; g < length; g++) {
    double before = 1;
    for (int k = std::max(0, g - 4); k < g; k++) before = std::min(before, grid.voiced[k]);
    grid.onset[g] = g == 0 ? grid.voiced[0] : std::max(0.0, grid.voiced[g] - before);
    grid.silence_before[g] = g == 0 ? 0 : grid.voiced[g - 1] < 0.5 ? grid.silence_before[g - 1] + STEP_MS : 0;
  }
  for (const auto& segment : vocals.segments) {
    int g = static_cast<int>(jsRound(segment.start_ms / STEP_MS));
    for (int k = g - 1; k <= g + 1; k++) {
      if (k >= 0 && k < length) grid.onset[k] = std::max(grid.onset[k], k == g ? 1.0 : 0.5);
    }
  }
  return grid;
}

/** Voiced share of the second after `g` */
double voicedAhead(const Grid& grid, int g) {
  int end = std::min(grid.length, g + 4);
  return end > g ? (grid.cum[end] - grid.cum[g]) / ((end - g) * STEP_MS) : 0;
}

int lastVoicedCell(const Grid& grid, int from, int to) {
  for (int g = std::min(to, grid.length) - 1; g >= from; g--) {
    if (grid.voiced[g] >= 0.5) return g;
  }
  return -1;
}

/** Forward scan from `from` up to `to`, stopping after a 500ms silent pause once singing was heard. */
int voicedEndCell(const Grid& grid, int from, int to) {
  bool seen_voice = false;
  int silent_run = 0;
  int last = -1;
  int hi = std::min(to, grid.length);
  for (int g = std::max(0, from); g < hi; g++) {
    if (grid.voiced[g] >= 0.5) {
      seen_voice = true;
      silent_run = 0;
      last = g;
    } else if (seen_voice && ++silent_run >= 2) {
      break;
    }
  }
  return last;
}

double voicedShare(const Grid& grid, int end) {
  int first = 0;
  while (first < end && grid.voiced[first] < 0.5) first++;
  int voiced = 0;
  for (int g = first; g < end; g++) {
    if (grid.voiced[g] >= 0.5) voiced++;
  }
  return end > first ? static_cast<double>(voiced) / (end - first) : 0;
}

/** 1 minus the edit distance over the longer length */
double similarity(const std::string& a, const std::string& b) {
  if (a == b) return 1;
  if (a.empty() || b.empty()) return 0;
  std::vector<int> previous(b.size() + 1);
  std::vector<int> current(b.size() + 1);
  for (size_t j = 0; j <= b.size(); j++) previous[j] = static_cast<int>(j);
  for (size_t i = 1; i <= a.size(); i++) {
    current[0] = static_cast<int>(i);
    for (size_t j = 1; j <= b.size(); j++) {
      current[j] = std::min({previous[j] + 1, current[j - 1] + 1, previous[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1)});
    }
    std::swap(previous, current);
  }
  return 1 - static_cast<double>(previous[b.size()]) / static_cast<double>(std::max(a.size(), b.size()));
}

std::vector<Segment> spreadWords(const Grid& grid, const std::vector<U16>& words, double start_ms, double end_ms) {
  std::vector<double> weights;
  for (const auto& word : words) weights.push_back(std::max(0.5, wordSyllables(word)));
  double total = sumOf(weights);
  int first = static_cast<int>(std::floor(start_ms / STEP_MS));
  int last = std::max(first + 1, static_cast<int>(std::ceil(end_ms / STEP_MS)));
  const int cells = last - first;
  std::vector<double> voiced(cells);
  for (int c = 0; c < cells; c++) voiced[c] = first + c < grid.length && first + c >= 0 ? grid.voiced[first + c] : 0;
  std::vector<int> silent_run(cells, 0);
  for (int c = 0; c < cells;) {
    int run_end = c;
    while (run_end < cells && voiced[run_end] < 0.5) run_end++;
    for (int k = c; k < run_end; k++) silent_run[k] = run_end - c;
    c = std::max(run_end, c + 1);
  }
  std::vector<double> cell_weight(cells);
  for (int c = 0; c < cells; c++) {
    double v = voiced[c];
    cell_weight[c] = v >= 0.5 ? v : silent_run[c] > 3 ? 0.02 : std::max(0.15, v);
  }
  double weight_total = sumOf(cell_weight);
  auto time_at = [&](double share) {
    double remaining = share * weight_total;
    for (int c = 0; c < cells; c++) {
      if (remaining <= cell_weight[c]) {
        double cell_start = std::max(start_ms, (first + c) * STEP_MS);
        double cell_end = std::min(end_ms, (first + c + 1) * STEP_MS);
        return cell_start + (cell_end - cell_start) * (cell_weight[c] == 0 ? 0 : remaining / cell_weight[c]);
      }
      remaining -= cell_weight[c];
    }
    return end_ms;
  };
  std::vector<Segment> segments;
  double before = 0;
  for (size_t i = 0; i < words.size(); i++) {
    segments.push_back({words[i], jsRound(time_at(before / total)), std::nullopt});
    before += weights[i];
  }
  for (size_t i = 0; i < segments.size(); i++) {
    segments[i].end_ms = i + 1 < segments.size() ? segments[i + 1].start_ms : jsRound(end_ms);
  }
  return segments;
}

/** Matches Whisper heard words near one line in order, returning word index -> clamped start_ms. */
std::map<int, double> matchLineHeardWords(const std::vector<U16>& words, const std::vector<HeardWord>& heard,
                                          double start_ms, double end_ms) {
  std::map<int, double> out;
  if (heard.empty() || words.empty()) return out;
  std::vector<const HeardWord*> nearby;
  for (const auto& w : heard) {
    if (w.start_ms >= start_ms - 600 && w.start_ms <= end_ms + 600) nearby.push_back(&w);
  }
  if (nearby.empty()) return out;
  std::vector<std::string> l_tokens;
  for (const auto& w : words) l_tokens.push_back(bareWord(w));
  std::vector<std::string> h_tokens;
  for (const auto* w : nearby) h_tokens.push_back(bareWord(w->text));
  const size_t n = l_tokens.size();
  const size_t m = h_tokens.size();
  std::vector<std::vector<double>> dp(n + 1, std::vector<double>(m + 1, 0));
  std::vector<std::vector<uint8_t>> back(n + 1, std::vector<uint8_t>(m + 1, 0));
  for (size_t i = 1; i <= n; i++) {
    for (size_t j = 1; j <= m; j++) {
      double best = dp[i - 1][j];
      uint8_t dir = 1;
      if (dp[i][j - 1] > best) {
        best = dp[i][j - 1];
        dir = 2;
      }
      const auto& a = l_tokens[i - 1];
      const auto& b = h_tokens[j - 1];
      if (a.size() >= 2 && b.size() >= 2) {
        double sim = a == b ? 1 : (a.size() >= 4 && b.size() >= 4 ? similarity(a, b) : 0);
        if (sim >= 0.65) {
          double take = dp[i - 1][j - 1] + sim * (0.5 + nearby[j - 1]->probability);
          if (take > best) {
            best = take;
            dir = 3;
          }
        }
      }
      dp[i][j] = best;
      back[i][j] = dir;
    }
  }
  std::vector<std::pair<int, double>> matched;
  for (size_t i = n, j = m; i > 0 && j > 0;) {
    if (back[i][j] == 3) {
      matched.emplace_back(static_cast<int>(i - 1), std::min(end_ms, std::max(start_ms, nearby[j - 1]->start_ms)));
      i--;
      j--;
    } else if (back[i][j] == 1) {
      i--;
    } else {
      j--;
    }
  }
  std::reverse(matched.begin(), matched.end());
  double prev = start_ms;
  for (const auto& [idx, ms] : matched) {
    double clamped = std::max(prev, ms);
    out[idx] = clamped;
    prev = clamped;
  }
  return out;
}

std::vector<Segment> spreadAnchoredWords(const Grid& grid, const std::vector<U16>& words, double start_ms, double end_ms,
                                         const std::map<int, double>& anchors) {
  if (anchors.empty() || words.size() <= 1) return spreadWords(grid, words, start_ms, end_ms);
  std::vector<std::pair<int, double>> known(anchors.begin(), anchors.end());
  auto slice = [&](int from, int to) {
    from = std::max(0, std::min(from, static_cast<int>(words.size())));
    to = std::max(from, std::min(to, static_cast<int>(words.size())));
    return std::vector<U16>(words.begin() + from, words.begin() + to);
  };
  std::vector<Segment> segments;
  if (known[0].first > 0) {
    double head_end = std::max(start_ms + 1, known[0].second);
    auto head = spreadWords(grid, slice(0, known[0].first), start_ms, head_end);
    segments.insert(segments.end(), head.begin(), head.end());
  }
  for (size_t k = 0; k < known.size(); k++) {
    auto [a_i, a_t] = known[k];
    int b_i = k + 1 < known.size() ? known[k + 1].first : static_cast<int>(words.size());
    double b_t = k + 1 < known.size() ? known[k + 1].second : jsRound(end_ms);
    double slice_start = std::max(start_ms, a_t);
    double slice_end = std::max(slice_start + 1, b_t);
    auto part = spreadWords(grid, slice(a_i, b_i), slice_start, slice_end);
    segments.insert(segments.end(), part.begin(), part.end());
  }
  for (size_t i = 0; i < segments.size(); i++) {
    if (i > 0) segments[i].start_ms = std::max(segments[i].start_ms, segments[i - 1].start_ms);
    if (i + 1 < segments.size()) {
      segments[i + 1].start_ms = std::max(segments[i + 1].start_ms, segments[i].start_ms);
      segments[i].end_ms = segments[i + 1].start_ms;
    } else {
      segments[i].end_ms = std::max(segments[i].start_ms, jsRound(end_ms));
    }
  }
  return segments;
}

std::vector<Segment> evenWords(const std::vector<U16>& words, double start_ms, double end_ms) {
  std::vector<double> weights;
  for (const auto& word : words) weights.push_back(std::max(0.5, wordSyllables(word)));
  double total = sumOf(weights);
  std::vector<Segment> segments;
  double before = 0;
  for (size_t i = 0; i < words.size(); i++) {
    double start = jsRound(start_ms + (end_ms - start_ms) * before / total);
    before += weights[i];
    segments.push_back({words[i], start, jsRound(start_ms + (end_ms - start_ms) * before / total)});
  }
  return segments;
}

struct BeatFit {
  Parsed lyrics;
  double cost = 0;
};

struct BarOption {
  double bars;
  double penalty;
};
constexpr BarOption BAR_OPTIONS[] = {{1, 0}, {0.5, 0.6}, {1.5, 0.8}, {2, 0.6}};
constexpr int LINE_BEATS[] = {2, 4, 8};
constexpr double W_BAR = 8;
constexpr double W_GAP_SECTION = 0.3;
constexpr double W_GAP_INNER = 1.5;
constexpr double W_GAP_VOICED = 1;
constexpr double MAX_LINE_BARS = 18;

std::optional<BeatFit> beatLineSync(const U16& plain, const Activity& vocals, const std::vector<double>& beats,
                                    const Pull& pull = nullptr) {
  auto lines = sungLines(plain);
  if (lines.size() < 2 || beats.size() < 8 || vocals.voice.empty()) return std::nullopt;
  Grid grid = gridOf(vocals);
  int end_cell = lastVoicedCell(grid, 0, grid.length) + 1;
  if (end_cell <= 0) return std::nullopt;
  int first_cell = 0;
  while (first_cell < end_cell && grid.voiced[first_cell] < 0.5) first_cell++;
  std::vector<double> half_beats;
  for (size_t i = 0; i + 1 < beats.size(); i++) {
    half_beats.push_back(beats[i]);
    half_beats.push_back((beats[i] + beats[i + 1]) / 2);
  }
  half_beats.push_back(beats.back());
  double from_ms = first_cell * STEP_MS - 2000;
  double to_ms = end_cell * STEP_MS;
  std::vector<double> at;
  for (double t : half_beats) {
    if (t >= from_ms && t <= to_ms) at.push_back(t);
  }
  if (at.size() < lines.size() + 1) return std::nullopt;
  double beat_ms = (beats.back() - beats[0]) / static_cast<double>(beats.size() - 1);
  std::vector<double> syllables;
  for (const auto& line : lines) syllables.push_back(lineSyllables(line.text));
  double typical = sorted(syllables)[syllables.size() >> 1];
  auto cell_of = [&](double ms) {
    return std::min(grid.length - 1, std::max(0, static_cast<int>(jsRound(ms / STEP_MS))));
  };
  auto voiced_ms = [&](double from, double to) {
    int f = std::max(0, static_cast<int>(std::floor(from / STEP_MS)));
    int t = std::min(grid.length, static_cast<int>(std::ceil(to / STEP_MS)));
    return t > f ? grid.cum[t] - grid.cum[f] : 0.0;
  };
  const int n = static_cast<int>(lines.size());
  const int m = static_cast<int>(at.size());
  std::vector<double> start_costs(static_cast<size_t>(n) * m);
  for (int i = 0; i < n; i++) {
    for (int p = 0; p < m; p++) {
      int g = cell_of(at[p]);
      double cost = W_ONSET * (1 - grid.onset[g]) + W_SILENT_START * (1 - voicedAhead(grid, g));
      if (lines[i].section_start) cost -= W_SECTION * std::min(grid.silence_before[g], SECTION_GAP_MS) / SECTION_GAP_MS;
      if (pull) cost -= pull(i, at[p]);
      start_costs[static_cast<size_t>(i) * m + p] = cost;
    }
  }

  std::vector<int> kinds(n);
  for (int i = 0; i < n; i++) {
    double ratio = syllables[i] / typical;
    kinds[i] = (ratio < 0.6 ? 2 : ratio > 1.4 ? 4 : 0) + (i + 1 < n && lines[i + 1].section_start ? 1 : 0);
  }
  auto cum_from = [&](double ms) {
    return grid.cum[std::min(grid.length, std::max(0, static_cast<int>(std::floor(ms / STEP_MS))))];
  };
  auto cum_to = [&](double ms) {
    return grid.cum[std::min(grid.length, std::max(0, static_cast<int>(std::ceil(ms / STEP_MS))))];
  };

  struct Fit {
    std::vector<double> starts;
    double cost;
    int beats_per_line;
  };
  auto fit = [&](int beats_per_line) -> std::optional<Fit> {
    double bar = beats_per_line * beat_ms;
    double half_beat = beat_ms / 2;
    double max_span = MAX_LINE_BARS * bar;
    auto hint = [](int kind, double bars) {
      return (bars < 1 && (kind & 2) != 0) || (bars > 1 && (kind & 4) != 0) ? -0.4 : 0.0;
    };
    auto gap_cost = [](int kind) { return (kind & 1) != 0 ? W_GAP_SECTION : W_GAP_INNER; };
    auto line_cost = [&](int kind, double from, double to) {
      double duration = to - from;
      double best = kInf;
      for (const auto& option : BAR_OPTIONS) {
        double want = option.bars * bar;
        if (duration < want - 1.5 * half_beat) continue;
        double r = std::log(std::min(duration, want) / want);
        double cost = W_BAR * r * r + option.penalty + hint(kind, option.bars);
        if (duration - want > half_beat) cost += gap_cost(kind) + W_GAP_VOICED * voiced_ms(from + want, to) / bar;
        best = std::min(best, cost);
      }
      return best;
    };
    double near_span = 2 * bar + half_beat;
    std::vector<int> near_start(m);
    std::vector<int> near_offset(m + 1, 0);
    for (int p = 0, q = 0; p < m; p++) {
      while (at[p] - at[q] > near_span) q++;
      near_start[p] = q;
      near_offset[p + 1] = near_offset[p] + p - q;
    }
    std::map<int, std::vector<double>> near_costs;
    std::map<int, std::vector<double>> far_costs;
    auto near_of = [&](int kind) -> const std::vector<double>& {
      auto it = near_costs.find(kind);
      if (it != near_costs.end()) return it->second;
      std::vector<double> table(near_offset[m]);
      for (int p = 0; p < m; p++) {
        for (int q = near_start[p]; q < p; q++) table[near_offset[p] + p - 1 - q] = line_cost(kind, at[q], at[p]);
      }
      return near_costs.emplace(kind, std::move(table)).first->second;
    };
    auto far_of = [&](int kind) -> const std::vector<double>& {
      auto it = far_costs.find(kind);
      if (it != far_costs.end()) return it->second;
      std::vector<double> table(m);
      for (int q = 0; q < m; q++) {
        double best = kInf;
        for (const auto& option : BAR_OPTIONS) {
          best = std::min(best, option.penalty + hint(kind, option.bars) -
                                    W_GAP_VOICED * cum_from(at[q] + option.bars * bar) / bar);
        }
        table[q] = best;
      }
      return far_costs.emplace(kind, std::move(table)).first->second;
    };

    std::vector<double> dp(static_cast<size_t>(n) * m, kInf);
    std::vector<int> back(static_cast<size_t>(n) * m, -1);
    std::vector<int> queue(m);
    std::vector<double> queued(m);
    for (int p = 0; p < m; p++) dp[p] = start_costs[p] + W_GAP_VOICED * voiced_ms(from_ms, at[p]) / bar;
    for (int i = 1; i < n; i++) {
      size_t previous = static_cast<size_t>(i - 1) * m;
      int kind = kinds[i - 1];
      const auto& near = near_of(kind);
      const auto& far = far_of(kind);
      double gap = gap_cost(kind);
      int head = 0;
      int tail = 0;
      int added = 0;
      for (int p = 1; p < m; p++) {
        for (; added < near_start[p]; added++) {
          if (dp[previous + added] == kInf) continue;
          double value = dp[previous + added] + far[added];
          while (tail > head && queued[queue[tail - 1]] >= value) tail--;
          queued[added] = value;
          queue[tail++] = added;
        }
        while (tail > head && at[p] - at[queue[head]] > max_span) head++;
        double best = kInf;
        int best_q = -1;
        for (int q = p - 1; q >= near_start[p]; q--) {
          double before = dp[previous + q];
          if (before == kInf) continue;
          double cost = before + near[near_offset[p] + p - 1 - q];
          if (cost < best) {
            best = cost;
            best_q = q;
          }
        }
        if (tail > head) {
          double cost = queued[queue[head]] + gap + W_GAP_VOICED * cum_to(at[p]) / bar;
          if (cost < best) {
            best = cost;
            best_q = queue[head];
          }
        }
        if (best_q < 0) continue;
        dp[static_cast<size_t>(i) * m + p] = best + start_costs[static_cast<size_t>(i) * m + p];
        back[static_cast<size_t>(i) * m + p] = best_q;
      }
    }
    double total = kInf;
    int last = -1;
    for (int p = 0; p < m; p++) {
      double v = dp[static_cast<size_t>(n - 1) * m + p];
      if (v == kInf) continue;
      double cost = v + W_GAP_VOICED * voiced_ms(at[p] + bar, to_ms) / bar;
      if (cost < total) {
        total = cost;
        last = p;
      }
    }
    if (last < 0) return std::nullopt;
    std::vector<int> index(n);
    index[n - 1] = last;
    for (int i = n - 1; i > 0; i--) index[i - 1] = back[static_cast<size_t>(i) * m + index[i]];
    Fit out{{}, total / n, beats_per_line};
    for (int p : index) out.starts.push_back(at[p]);
    return out;
  };

  std::optional<Fit> best;
  for (int beats_per_line : LINE_BEATS) {
    auto r = fit(beats_per_line);
    if (r && (!best || r->cost < best->cost)) best = std::move(r);
  }
  if (!best) return std::nullopt;
  BeatFit out;
  out.cost = best->cost;
  out.lyrics.sync_type = SyncType::Line;
  for (int i = 0; i < n; i++) {
    double end = i + 1 < n ? best->starts[i + 1]
                           : std::min(to_ms, best->starts[i] + 2 * best->beats_per_line * beat_ms);
    out.lyrics.lines.push_back({lines[i].text, jsRound(best->starts[i]), jsRound(end), std::nullopt});
  }
  return out;
}

struct Anchor {
  int line;
  int word;
  double ms;
};

struct LyricWord {
  int line;
  int word;
  std::string text;
  double syllables_before;
};

/** The words of each sung line, without parenthesized ad-libs */
std::vector<LyricWord> lyricWords(const std::vector<SungLine>& lines) {
  std::vector<LyricWord> out;
  for (size_t l = 0; l < lines.size(); l++) {
    double before = 0;
    int word = 0;
    for (const auto& raw : splitSpace(withoutParenGroups(lines[l].text))) {
      std::string text = bareWord(raw);
      if (text.empty()) continue;
      out.push_back({static_cast<int>(l), word++, text, before});
      before += wordSyllables(raw);
    }
  }
  return out;
}

/** Every word Whisper might hear, in order: the lyric words, and the parenthesized ad-libs between them (`word` -1) */
std::vector<LyricWord> heardCandidates(const std::vector<SungLine>& lines) {
  auto main = lyricWords(lines);
  std::vector<LyricWord> out;
  size_t k = 0;
  for (size_t l = 0; l < lines.size(); l++) {
    const U16& text = lines[l].text;
    const int line = static_cast<int>(l);
    size_t from = 0;
    while (true) {
      size_t open = text.find(u'(', from);
      if (open == U16::npos) break;
      size_t close = text.find(u')', open + 1);
      if (close == U16::npos) break;
      int before = 0;
      for (const auto& raw : splitSpace(withoutParenGroups(text.substr(0, open)))) {
        if (!bareWord(raw).empty()) before++;
      }
      while (k < main.size() && main[k].line == line && main[k].word < before) out.push_back(main[k++]);
      for (const auto& raw : splitSpace(text.substr(open + 1, close - open - 1))) {
        std::string word = bareWord(raw);
        if (!word.empty()) out.push_back({line, -1, word, 0});
      }
      from = close + 1;
    }
    while (k < main.size() && main[k].line == line) out.push_back(main[k++]);
  }
  return out;
}

std::vector<Anchor> anchors(const std::vector<SungLine>& lines, const std::vector<HeardWord>& heard) {
  auto lyric = heardCandidates(lines);
  struct Word {
    double ms;
    double p;
    std::string text;
  };
  std::vector<Word> words;
  for (const auto& w : heard) {
    std::string text = bareWord(w.text);
    if (!text.empty()) words.push_back({w.start_ms, w.probability, text});
  }
  const size_t n = lyric.size();
  const size_t m = words.size();
  auto match = [&](size_t i, size_t j) {
    const auto& a = lyric[i].text;
    const auto& b = words[j].text;
    double la = static_cast<double>(a.size());
    double lb = static_cast<double>(b.size());
    if (std::abs(la - lb) > std::max(la, lb) / 2) return 0.0;
    double r = similarity(a, b);
    return r >= MIN_WORD_SIMILARITY ? r : 0.0;
  };
  std::vector<std::vector<double>> score(n + 1, std::vector<double>(m + 1, 0));
  std::vector<std::vector<uint8_t>> back(n + 1, std::vector<uint8_t>(m + 1, 0));
  auto skip = [&](size_t i) { return lyric[i - 1].word < 0 ? 0.0 : SKIP_COST; };
  for (size_t i = 1; i <= n; i++) {
    score[i][0] = score[i - 1][0] - skip(i);
    back[i][0] = 1;
  }
  for (size_t j = 1; j <= m; j++) back[0][j] = 2;
  for (size_t i = 1; i <= n; i++) {
    for (size_t j = 1; j <= m; j++) {
      double best = score[i - 1][j] - skip(i);
      uint8_t from = 1;
      double skip_heard = score[i][j - 1] - (i == n ? 0 : SKIP_COST);
      if (skip_heard > best) {
        best = skip_heard;
        from = 2;
      }
      double r = match(i - 1, j - 1);
      if (r > 0) {
        double take = score[i - 1][j - 1] +
                      r * std::min(1.0, static_cast<double>(lyric[i - 1].text.size()) / 4) * (0.5 + words[j - 1].p);
        if (take > best) {
          best = take;
          from = 3;
        }
      }
      score[i][j] = best;
      back[i][j] = from;
    }
  }
  std::vector<Anchor> out;
  for (size_t i = n, j = m; i > 0 && j > 0;) {
    uint8_t from = back[i][j];
    if (from == 3) {
      const auto& w = lyric[i - 1];
      if (w.word >= 0 && w.text.size() >= MIN_ANCHOR_LETTERS) out.push_back({w.line, w.word, words[j - 1].ms});
      i--;
      j--;
    } else if (from == 1) {
      i--;
    } else {
      j--;
    }
  }
  std::reverse(out.begin(), out.end());
  return out;
}

using BeforeMap = std::map<std::pair<int, int>, double>;

BeforeMap syllablesBefore(const std::vector<SungLine>& lines) {
  BeforeMap before;
  for (const auto& w : lyricWords(lines)) before[{w.line, w.word}] = w.syllables_before;
  return before;
}

double anchoredMsPerSyllable(const BeforeMap& before, const std::vector<Anchor>& found) {
  std::vector<double> rates;
  for (size_t k = 1; k < found.size(); k++) {
    const auto& a = found[k - 1];
    const auto& b = found[k];
    if (a.line != b.line) continue;
    double syllables = before.at({b.line, b.word}) - before.at({a.line, a.word});
    if (syllables > 0) rates.push_back((b.ms - a.ms) / syllables);
  }
  std::vector<double> kept;
  for (double r : rates) {
    if (r > 60 && r < 1500) kept.push_back(r);
  }
  std::sort(kept.begin(), kept.end());
  return kept.size() >= 5 ? kept[kept.size() >> 1] : DEFAULT_MS_PER_SYLLABLE;
}

enum class Estimator { First, Median };

/** Line -> estimated start, ordered by line */
using Estimates = std::vector<std::pair<int, double>>;

const double* estimateFor(const Estimates& estimates, int line) {
  for (const auto& [l, ms] : estimates) {
    if (l == line) return &ms;
  }
  return nullptr;
}

Estimates lineEstimates(const std::vector<SungLine>& lines, const std::vector<Anchor>& found, Estimator how) {
  auto before = syllablesBefore(lines);
  double ms_per_syllable = anchoredMsPerSyllable(before, found);
  std::vector<std::pair<int, std::vector<double>>> by_line;
  for (const auto& a : found) {
    auto it = std::find_if(by_line.begin(), by_line.end(), [&](const auto& e) { return e.first == a.line; });
    if (how == Estimator::First && it != by_line.end() && !it->second.empty()) continue;
    double value = a.ms - before.at({a.line, a.word}) * ms_per_syllable;
    if (it == by_line.end()) {
      by_line.push_back({a.line, {value}});
    } else {
      it->second.push_back(value);
    }
  }
  std::map<int, double> estimate;
  for (const auto& [line, list] : by_line) {
    std::vector<double> first4(list.begin(), list.begin() + std::min<size_t>(4, list.size()));
    std::sort(first4.begin(), first4.end());
    estimate[line] = first4[first4.size() >> 1];
  }
  std::vector<int> anchored;
  for (const auto& [line, _] : estimate) anchored.push_back(line);
  Estimates kept;
  for (int k = 0; k < static_cast<int>(anchored.size()); k++) {
    int line = anchored[k];
    std::vector<int> near;
    for (int x = std::max(0, k - 3); x < std::min(static_cast<int>(anchored.size()), k + 4); x++) {
      if (anchored[x] != line) near.push_back(anchored[x]);
    }
    if (near.size() < 2) {
      kept.emplace_back(line, estimate[line]);
      continue;
    }
    std::vector<double> rates;
    for (int x : near) rates.push_back((estimate[x] - estimate[line]) / (x - line));
    std::sort(rates.begin(), rates.end());
    double rate = rates[rates.size() >> 1];
    if (rate > 300 && rate < 15000) kept.emplace_back(line, estimate[line]);
  }
  return kept;
}

std::optional<Parsed> interpolate(const std::vector<SungLine>& lines, const Estimates& known) {
  if (known.size() < 2) return std::nullopt;
  std::vector<double> syllables;
  for (const auto& line : lines) syllables.push_back(lineSyllables(line.text));
  auto sum = [&](int from, int to) {
    double total = 0;
    for (int i = std::max(0, from); i < std::min(to, static_cast<int>(syllables.size())); i++) total += syllables[i];
    return total;
  };
  double anchored_syl = sum(known.front().first, known.back().first);
  double anchored_ms = known.back().second - known.front().second;
  double edge_rate = anchored_syl > 0 && anchored_ms > 0 ? std::min(450.0, std::max(120.0, anchored_ms / anchored_syl))
                                                         : DEFAULT_MS_PER_SYLLABLE;
  Parsed out;
  out.sync_type = SyncType::Line;
  for (int l = 0; l < static_cast<int>(lines.size()); l++) {
    int next = -1;
    for (size_t k = 0; k < known.size(); k++) {
      if (known[k].first >= l) {
        next = static_cast<int>(k);
        break;
      }
    }
    double at;
    if (next >= 0 && known[next].first == l) {
      at = known[next].second;
    } else if (next <= 0) {
      auto [x, t] = next < 0 ? known.back() : known.front();
      at = l < x ? t - sum(l, x) * edge_rate : t + sum(x, l) * edge_rate;
    } else {
      auto [x0, t0] = known[next - 1];
      auto [x1, t1] = known[next];
      at = t0 + (t1 - t0) * sum(x0, l) / sum(x0, x1);
    }
    out.lines.push_back({lines[l].text, jsRound(std::max(0.0, at)), std::nullopt, std::nullopt});
  }
  return out;
}

Pull pullFn(const Estimates& starts) {
  return [starts](int line, double ms) {
    const double* t = estimateFor(starts, line);
    if (!t) return 0.0;
    double d = ms - *t;
    return PULL_WEIGHT * std::exp(-(d * d) / (2 * PULL_SIGMA_MS * PULL_SIGMA_MS));
  };
}

std::optional<Parsed> pulledBeatSync(const U16& plain, const Estimates& starts, const Activity& vocals,
                                     const std::vector<double>& beats) {
  auto fit = beatLineSync(plain, vocals, beats, pullFn(starts));
  return fit ? std::optional<Parsed>(std::move(fit->lyrics)) : std::nullopt;
}

std::optional<Parsed> pulledLineSync(const U16& plain, const Estimates& starts, const Activity& vocals) {
  return lineSync(plain, vocals, pullFn(starts));
}

Parsed withVoicedEnds(const Parsed& lyrics, const Activity& vocals) {
  Grid grid = gridOf(vocals);
  Parsed out = lyrics;
  for (size_t i = 0; i < lyrics.lines.size(); i++) {
    const auto& line = lyrics.lines[i];
    if (!line.start_ms) continue;
    double next = i + 1 < lyrics.lines.size() && lyrics.lines[i + 1].start_ms ? *lyrics.lines[i + 1].start_ms
                                                                                : vocals.duration_ms;
    int from = std::max(0, static_cast<int>(std::floor(*line.start_ms / STEP_MS)));
    int to = std::min(grid.length, static_cast<int>(std::ceil(next / STEP_MS)));
    int last_voiced = voicedEndCell(grid, from, to);
    if (last_voiced < 0) continue;
    double end_ms = std::min(next, std::max(*line.start_ms + STEP_MS, (last_voiced + 1) * STEP_MS));
    out.lines[i].end_ms = line.end_ms ? std::min(*line.end_ms, end_ms) : end_ms;
  }
  return out;
}

std::optional<Parsed> medianLines(const std::vector<SungLine>& lines,
                                  const std::vector<const std::optional<Parsed>*>& candidates) {
  std::vector<const Parsed*> usable;
  for (const auto* c : candidates) {
    if (c->has_value() && (*c)->lines.size() == lines.size()) usable.push_back(&**c);
  }
  if (usable.empty()) return std::nullopt;
  Parsed out;
  out.sync_type = SyncType::Line;
  for (size_t k = 0; k < lines.size(); k++) {
    std::vector<double> starts;
    for (const auto* c : usable) starts.push_back(c->lines[k].start_ms.value_or(0));
    std::sort(starts.begin(), starts.end());
    out.lines.push_back({lines[k].text, starts[starts.size() >> 1], std::nullopt, std::nullopt});
  }
  return out;
}

double estimateError(const std::optional<Parsed>& lyrics, const Estimates& estimates) {
  if (!lyrics) return kInf;
  double total = 0;
  size_t count = 0;
  for (const auto& [line, ms] : estimates) {
    if (line >= static_cast<int>(lyrics->lines.size())) continue;
    total += std::min(MAX_ERROR_MS, std::abs(lyrics->lines[line].start_ms.value_or(0) - ms));
    count++;
  }
  return count == 0 ? kInf : total / static_cast<double>(count);
}

double latinShare(const std::vector<SungLine>& lines) {
  size_t total = 0;
  for (const auto& line : lines) total += splitWords(line.text).size();
  return total == 0 ? 0 : static_cast<double>(lyricWords(lines).size()) / static_cast<double>(total);
}

std::optional<Activity> speechActivity(const Vocals& vocals) {
  if (!vocals.speech) return std::nullopt;
  Activity speech;
  speech.hop_ms = vocals.speech->hop_ms;
  speech.window_ms = vocals.speech->hop_ms;
  speech.duration_ms = vocals.duration_ms;
  speech.voice = vocals.speech->voice;
  return speech;
}

bool anyVoiced(const std::vector<double>& voice) {
  return std::any_of(voice.begin(), voice.end(), [](double v) { return v >= VOICE_HIGH; });
}

} // namespace

std::vector<SungLine> sungLines(const U16& plain) {
  std::vector<SungLine> lines;
  bool section_start = true;
  size_t from = 0;
  while (from <= plain.size()) {
    size_t newline = plain.find(u'\n', from);
    size_t to = newline == U16::npos ? plain.size() : newline;
    U16 text = trim(plain.substr(from, to - from));
    if (text.empty() || isHeader(text)) {
      section_start = true;
    } else {
      lines.push_back({text, section_start});
      section_start = false;
    }
    if (newline == U16::npos) break;
    from = newline + 1;
  }
  return lines;
}

double wordSyllables(const U16& word) {
  double cjk = 0;
  for (char16_t c : word) {
    if (isCjk(c)) cjk++;
  }
  std::string w = bareWord(word);
  if (w.empty()) return cjk;
  if (std::all_of(w.begin(), w.end(), [](char c) { return c >= '0' && c <= '9'; })) {
    return cjk + static_cast<double>(w.size());
  }
  int count = 0;
  for (size_t i = 0; i < w.size(); i++) {
    if (isVowel(w[i]) && (i == 0 || !isVowel(w[i - 1]))) count++;
  }
  if (count == 0) count = 1;
  if (count > 1) {
    const size_t n = w.size();
    if (n > 2 && w.back() == 'e' && !endsWith(w, "le") && !isVowel(w[n - 2])) {
      count--;
    } else if (n >= 3 && endsWith(w, "ed") && !inSet(w[n - 3], "aeiouytd")) {
      count--;
    } else if (n >= 3 && endsWith(w, "es") && !inSet(w[n - 3], "aeiouysxzgc") && !endsWith(w, "ches") &&
               !endsWith(w, "shes")) {
      count--;
    }
  }
  return cjk + std::max(1, count);
}

double lineSyllables(const U16& text) {
  double total = 0;
  int depth = 0;
  U16 word;
  auto flush = [&]() {
    if (word.empty()) return;
    total += wordSyllables(word) * (depth > 0 ? 0.5 : 1);
    word.clear();
  };
  for (char16_t c : text) {
    if (c == u'(') {
      flush();
      depth++;
    } else if (c == u')') {
      flush();
      depth = std::max(0, depth - 1);
    } else if (isSpace(c)) {
      flush();
    } else {
      word.push_back(c);
    }
  }
  flush();
  return std::max(1.0, total);
}

std::vector<U16> lineWords(const U16& text) {
  std::vector<U16> words;
  for (const auto& token : wordTokens(text)) {
    if (std::none_of(token.begin(), token.end(), isCjk)) {
      words.push_back(token);
      continue;
    }
    for (size_t i = 0; i < token.size(); i++) {
      U16 ch(1, token[i]);
      if (token[i] >= 0xD800 && token[i] <= 0xDBFF && i + 1 < token.size() && token[i + 1] >= 0xDC00 &&
          token[i + 1] <= 0xDFFF) {
        ch.push_back(token[++i]);
      }
      if ((ch.size() == 1 && isCjk(ch[0])) || words.empty()) {
        words.push_back(ch);
      } else {
        words.back() += ch;
      }
    }
  }
  return words;
}

std::optional<Parsed> lineSync(const U16& plain, const Activity& vocals, const Pull& pull) {
  auto lines = sungLines(plain);
  if (lines.size() < 2 || vocals.voice.empty()) return std::nullopt;
  Grid grid = gridOf(vocals);
  std::vector<double> syllables;
  for (const auto& line : lines) syllables.push_back(lineSyllables(line.text));
  double total_syllables = sumOf(syllables);
  double ms_per_syllable = grid.cum[grid.length] / total_syllables;
  if (ms_per_syllable < MIN_SONG_MS_PER_SYLLABLE || ms_per_syllable > MAX_SONG_MS_PER_SYLLABLE) return std::nullopt;

  int end = lastVoicedCell(grid, 0, grid.length) + 1;
  if (end <= 0) return std::nullopt;
  if (!pull && voicedShare(grid, end) > MAX_VOICED_SHARE) return std::nullopt;
  const int n = static_cast<int>(lines.size());
  const int size = grid.length;

  std::vector<double> expected(n);
  for (int i = 0; i < n; i++) expected[i] = syllables[i] * ms_per_syllable;
  auto rate_cost = [&](int line, int from, int to) {
    double ratio = std::log((grid.cum[to] - grid.cum[from] + 200) / (expected[line] + 200));
    return W_RATE * ratio * ratio;
  };
  auto start_cost = [&](int line, int g) {
    double cost = W_ONSET * (1 - grid.onset[g]) + W_SILENT_START * (1 - voicedAhead(grid, g));
    double gap = grid.silence_before[g];
    if (lines[line].section_start) {
      cost -= W_SECTION * std::min(gap, SECTION_GAP_MS) / SECTION_GAP_MS;
    } else if (gap > INNER_GAP_MS) {
      cost += W_INNER_GAP * std::min(gap - INNER_GAP_MS, 5000.0) / 5000;
    }
    if (pull) cost -= pull(line, g * STEP_MS);
    return cost;
  };
  auto min_cells = [&](int line) {
    return std::max(1, static_cast<int>(std::ceil(syllables[line] * MIN_MS_PER_SYLLABLE / STEP_MS)));
  };

  std::vector<double> dp(static_cast<size_t>(n) * size);
  std::vector<int> back(static_cast<size_t>(n) * size);
  struct Placed {
    std::vector<int> starts;
    double total;
  };
  auto place = [&]() -> std::optional<Placed> {
    std::fill(dp.begin(), dp.end(), kInf);
    std::fill(back.begin(), back.end(), -1);
    for (int g = 0; g < end; g++) dp[g] = start_cost(0, g);
    for (int i = 1; i < n; i++) {
      int shortest = min_cells(i - 1);
      for (int g = shortest; g < end; g++) {
        double best = kInf;
        int best_h = -1;
        for (int h = g - shortest; h >= 0 && g - h <= MAX_LINE_CELLS; h--) {
          double previous = dp[static_cast<size_t>(i - 1) * size + h];
          if (previous != kInf) {
            double cost = previous + rate_cost(i - 1, h, g);
            if (cost < best) {
              best = cost;
              best_h = h;
            }
          }
          if (grid.cum[g] - grid.cum[h] > MAX_LINE_VOICED_MS) break;
        }
        if (best_h == -1) continue;
        dp[static_cast<size_t>(i) * size + g] = best + start_cost(i, g);
        back[static_cast<size_t>(i) * size + g] = best_h;
      }
    }
    double total = kInf;
    int last = -1;
    for (int g = 0; g < end; g++) {
      double cost = dp[static_cast<size_t>(n - 1) * size + g] + rate_cost(n - 1, g, end);
      if (cost < total) {
        total = cost;
        last = g;
      }
    }
    if (last == -1) return std::nullopt;
    std::vector<int> starts(n);
    starts[n - 1] = last;
    for (int i = n - 1; i > 0; i--) starts[i - 1] = back[static_cast<size_t>(i) * size + starts[i]];
    return Placed{std::move(starts), total};
  };

  std::vector<std::vector<int>> sections;
  for (int i = 0; i < n; i++) {
    if (lines[i].section_start || sections.empty()) sections.emplace_back();
    sections.back().push_back(i);
  }
  auto placed = place();
  for (int pass = 1; pass < RATE_PASSES && placed; pass++) {
    const auto& starts = placed->starts;
    for (const auto& section : sections) {
      int first = section.front();
      int after = section.back() + 1;
      double voiced = grid.cum[after < n ? starts[after] : end] - grid.cum[starts[first]];
      double count = 0;
      for (int i : section) count += syllables[i];
      double rate = (voiced + RATE_PRIOR_SYLLABLES * ms_per_syllable) / (count + RATE_PRIOR_SYLLABLES);
      double clamped = std::min(ms_per_syllable * 2, std::max(ms_per_syllable / 2, rate));
      for (int i : section) expected[i] = syllables[i] * clamped;
    }
    placed = place();
  }
  if (!placed) return std::nullopt;
  const auto& starts = placed->starts;
  double total = placed->total;

  int fitting = 0;
  int voiced_starts = 0;
  for (int i = 0; i < n; i++) {
    int to = i + 1 < n ? starts[i + 1] : end;
    if (std::abs(std::log((grid.cum[to] - grid.cum[starts[i]] + 200) / (expected[i] + 200))) <= LINE_RATE_TOLERANCE) {
      fitting++;
    }
    if (voicedAhead(grid, starts[i]) >= 0.5) voiced_starts++;
  }
  if (static_cast<double>(fitting) / n < MIN_FITTING_LINES || static_cast<double>(voiced_starts) / n < MIN_VOICED_STARTS ||
      total / n > MAX_MEAN_LINE_COST) {
    return std::nullopt;
  }

  Parsed out;
  out.sync_type = SyncType::Line;
  for (int i = 0; i < n; i++) {
    int to = i + 1 < n ? starts[i + 1] : end;
    int sung_until = voicedEndCell(grid, starts[i], to);
    out.lines.push_back({lines[i].text, starts[i] * STEP_MS, (sung_until == -1 ? to : sung_until + 1) * STEP_MS,
                         std::nullopt});
  }
  return out;
}

std::optional<Parsed> wordSync(const Parsed& lyrics, const Vocals& vocals) {
  if (vocals.voice.empty()) return std::nullopt;
  std::vector<size_t> timed;
  for (size_t i = 0; i < lyrics.lines.size(); i++) {
    const auto& line = lyrics.lines[i];
    if (line.start_ms && !isHeader(line.text) && !trim(line.text).empty()) timed.push_back(i);
  }
  if (timed.empty()) return std::nullopt;
  std::optional<Activity> speech_curve;
  if (vocals.speech && anyVoiced(vocals.speech->voice)) speech_curve = speechActivity(vocals);
  Grid grid = gridOf(speech_curve ? *speech_curve : static_cast<const Activity&>(vocals));
  static const std::vector<HeardWord> kNoWords;
  const auto& heard_words = vocals.words ? *vocals.words : kNoWords;
  auto line_at = [&](size_t k) -> const Line& { return lyrics.lines[timed[k]]; };
  auto span_end = [&](size_t k) {
    double start_ms = *line_at(k).start_ms;
    const auto& end_ms = line_at(k).end_ms;
    double next = std::min(k + 1 < timed.size() ? *line_at(k + 1).start_ms : vocals.duration_ms, vocals.duration_ms);
    return end_ms && *end_ms > start_ms ? std::min(*end_ms, next) : next;
  };

  double voiced_total = 0;
  double syllable_total = 0;
  std::vector<double> line_rates;
  for (size_t k = 0; k < timed.size(); k++) {
    double start = *line_at(k).start_ms;
    double limit = span_end(k);
    double syl = lineSyllables(line_at(k).text);
    int from = static_cast<int>(std::floor(start / STEP_MS));
    int to = std::min(grid.length, static_cast<int>(std::ceil(limit / STEP_MS)));
    double v = to > from ? grid.cum[to] - grid.cum[from] : 0;
    if (limit - start <= syl * 1200 || v >= (limit - start) * 0.35) {
      voiced_total += v;
      syllable_total += syl;
      if (v > 0) line_rates.push_back(v / syl);
    }
  }
  if (syllable_total == 0) {
    for (size_t k = 0; k < timed.size(); k++) {
      int from = static_cast<int>(std::floor(*line_at(k).start_ms / STEP_MS));
      int to = std::min(grid.length, static_cast<int>(std::ceil(span_end(k) / STEP_MS)));
      if (to > from) voiced_total += grid.cum[to] - grid.cum[from];
      syllable_total += lineSyllables(line_at(k).text);
    }
  }
  auto sorted_rates = sorted(line_rates);
  double average = voiced_total / std::max(1.0, syllable_total);
  double median_rate = sorted_rates.size() >= 4 ? sorted_rates[sorted_rates.size() >> 1] : average;
  double ms_per_syllable = sorted_rates.size() >= 4 ? (0.5 * median_rate + 0.5 * average) : average;
  if (ms_per_syllable < MIN_SONG_MS_PER_SYLLABLE || ms_per_syllable > MAX_SONG_MS_PER_SYLLABLE) return std::nullopt;

  Parsed out = lyrics;
  int fitting = 0;
  for (size_t k = 0; k < timed.size(); k++) {
    const auto& line = line_at(k);
    size_t index = timed[k];
    double start = *line.start_ms;
    double limit = span_end(k);
    double syllables = lineSyllables(line.text);
    double expected = syllables * ms_per_syllable;
    int from = static_cast<int>(std::floor(start / STEP_MS));
    int sung_until = lastVoicedCell(grid, from, static_cast<int>(std::ceil(limit / STEP_MS)));
    double voiced = sung_until == -1 ? 0 : grid.cum[sung_until + 1] - grid.cum[from];
    double sung_ms = sung_until == -1 ? 0 : (sung_until + 1) * STEP_MS - start;
    auto words = lineWords(line.text);
    auto word_anchors = matchLineHeardWords(words, heard_words, start, limit);
    bool fits = (voiced >= expected * 0.25 && sung_ms / syllables >= MIN_WORD_MS_PER_SYLLABLE &&
                 std::abs(std::log((voiced + 200) / (expected + 200))) <= LINE_RATE_TOLERANCE) ||
                static_cast<double>(word_anchors.size()) >=
                    std::max(2.0, std::ceil(static_cast<double>(words.size()) * 0.5));
    if (fits) fitting++;
    double end = std::min(limit, start + std::max(syllables * MIN_WORD_MS_PER_SYLLABLE,
                                                  fits ? std::min(sung_ms, expected * 2.5) : expected));
    out.lines[index].segments = spreadAnchoredWords(grid, words, start, std::max(end, start + STEP_MS), word_anchors);
    if (!out.lines[index].end_ms) out.lines[index].end_ms = jsRound(end);
  }
  if (static_cast<double>(fitting) / static_cast<double>(timed.size()) < MIN_WORD_SYNCED_LINES) return std::nullopt;
  out.sync_type = SyncType::Word;
  return out;
}

std::optional<Parsed> syllableWordSync(const Parsed& lyrics) {
  std::vector<size_t> timed;
  for (size_t i = 0; i < lyrics.lines.size(); i++) {
    const auto& line = lyrics.lines[i];
    if (line.start_ms && !isHeader(line.text) && !trim(line.text).empty()) timed.push_back(i);
  }
  if (timed.empty()) return std::nullopt;
  auto line_at = [&](size_t k) -> const Line& { return lyrics.lines[timed[k]]; };
  auto own_end = [&](size_t k) -> std::optional<double> {
    double start_ms = *line_at(k).start_ms;
    const auto& end_ms = line_at(k).end_ms;
    double next = k + 1 < timed.size() ? *line_at(k + 1).start_ms : kInf;
    if (end_ms && *end_ms > start_ms && *end_ms <= next) return *end_ms;
    return std::nullopt;
  };
  auto span_end = [&](size_t k) {
    if (auto own = own_end(k)) return *own;
    return k + 1 < timed.size() ? *line_at(k + 1).start_ms : kInf;
  };

  std::vector<double> rates;
  for (size_t k = 0; k < timed.size(); k++) {
    double rate = (span_end(k) - *line_at(k).start_ms) / lineSyllables(line_at(k).text);
    if (std::isfinite(rate) && rate > 0) rates.push_back(rate);
  }
  std::sort(rates.begin(), rates.end());
  int q = static_cast<int>(std::floor(SYLLABLE_RATE_QUANTILE * (static_cast<double>(rates.size()) - 1)));
  double quantile = q >= 0 && q < static_cast<int>(rates.size()) ? rates[q] : DEFAULT_MS_PER_SYLLABLE;
  double ms_per_syllable = std::min(MAX_ESTIMATED_MS_PER_SYLLABLE, std::max(MIN_ESTIMATED_MS_PER_SYLLABLE, quantile));

  Parsed out = lyrics;
  for (size_t k = 0; k < timed.size(); k++) {
    const auto& line = line_at(k);
    size_t index = timed[k];
    double start = *line.start_ms;
    double syllables = lineSyllables(line.text);
    auto own = own_end(k);
    double end = own ? *own : std::min(span_end(k), start + syllables * std::max(ms_per_syllable, MIN_MS_PER_SYLLABLE));
    out.lines[index].segments = evenWords(lineWords(line.text), start, std::max(end, start + STEP_MS));
    if (!out.lines[index].end_ms) out.lines[index].end_ms = jsRound(end);
  }
  out.sync_type = SyncType::Word;
  return out;
}

bool canHear(const U16& plain, const Vocals& vocals) {
  return vocals.words.has_value() && latinShare(sungLines(plain)) >= MIN_LATIN_WORDS;
}

std::optional<Heard> heardLineSync(const U16& plain, const Vocals& vocals) {
  auto lines = sungLines(plain);
  if (lines.size() < 2 || !vocals.words) return std::nullopt;
  const auto& heard_words = *vocals.words;
  auto found = anchors(lines, heard_words);
  auto first_est = lineEstimates(lines, found, Estimator::First);
  double heard = 0;
  for (const auto& w : heard_words) {
    if (bareWord(w.text).size() >= MIN_ANCHOR_LETTERS) heard++;
  }
  double found_count = static_cast<double>(found.size());
  double line_count = static_cast<double>(lines.size());
  if (found_count < MIN_HEARD_MATCHED * heard) return std::nullopt;
  double first_size = static_cast<double>(first_est.size());
  bool enough_lines =
      first_size >= MIN_ANCHORED_LINES * line_count ||
      (first_size >= std::min(line_count, std::max(3.0, std::ceil(0.3 * line_count))) && heard > 0 &&
       found_count >= 0.55 * heard);
  if (!enough_lines) return std::nullopt;
  static const std::vector<double> kNoBeats;
  const auto& beats = vocals.beat_grid_beats_ms   ? *vocals.beat_grid_beats_ms
                      : vocals.rhythm_beats_ms ? *vocals.rhythm_beats_ms
                                               : kNoBeats;
  auto speech = speechActivity(vocals);

  using Candidates = std::vector<std::pair<std::string, std::optional<Parsed>>>;
  auto build = [&](const std::vector<Anchor>& subset) {
    Candidates out;
    for (auto how : {Estimator::First, Estimator::Median}) {
      std::string tag = how == Estimator::First ? "first" : "median";
      auto starts = lineEstimates(lines, subset, how);
      out.emplace_back("spread (" + tag + ")", interpolate(lines, starts));
      out.emplace_back("beats, EffNet (" + tag + ")", pulledBeatSync(plain, starts, vocals, beats));
      out.emplace_back("beats, Silero (" + tag + ")",
                       speech ? pulledBeatSync(plain, starts, *speech, beats) : std::nullopt);
      out.emplace_back("voice (" + tag + ")", pulledLineSync(plain, starts, vocals));
      out.emplace_back("speech (" + tag + ")", speech ? pulledLineSync(plain, starts, *speech) : std::nullopt);
    }
    auto named = [&](const std::string& name) {
      for (const auto& [n, lyrics] : out) {
        if (n == name) return &lyrics;
      }
      return static_cast<const std::optional<Parsed>*>(nullptr);
    };
    auto median = medianLines(lines, {named("spread (median)"), named("beats, EffNet (median)"),
                                      named("beats, Silero (median)"), named("voice (median)"),
                                      named("speech (median)")});
    out.emplace_back("median", std::move(median));
    return out;
  };
  std::vector<Anchor> halves[2];
  for (const auto& a : found) halves[a.line % 2].push_back(a);
  Estimates held_out[2] = {lineEstimates(lines, halves[0], Estimator::Median),
                           lineEstimates(lines, halves[1], Estimator::Median)};
  Candidates from_half[2] = {build(halves[0]), build(halves[1])};
  Candidates all = build(found);

  struct Candidate {
    std::string name;
    const std::optional<Parsed>* lyrics;
    double error_ms;
  };
  std::vector<Candidate> candidates;
  for (size_t c = 0; c < all.size(); c++) {
    double error = (estimateError(from_half[0][c].second, held_out[1]) +
                    estimateError(from_half[1][c].second, held_out[0])) / 2;
    candidates.push_back({all[c].first, &all[c].second, error});
  }
  auto estimates = lineEstimates(lines, found, Estimator::Median);
  std::optional<Parsed> unanchored[3] = {
      lineSync(plain, vocals),
      vocals.rhythm_beats_ms
          ? [&]() -> std::optional<Parsed> {
              auto fit = beatLineSync(plain, vocals, *vocals.rhythm_beats_ms);
              return fit ? std::optional<Parsed>(std::move(fit->lyrics)) : std::nullopt;
            }()
          : std::nullopt,
      speech ? [&]() -> std::optional<Parsed> {
        auto fit = beatLineSync(plain, *speech, beats);
        return fit ? std::optional<Parsed>(std::move(fit->lyrics)) : std::nullopt;
      }()
             : std::nullopt,
  };
  const char* unanchored_names[3] = {"voice", "beats, EffNet", "beats, Silero"};
  for (int u = 0; u < 3; u++) {
    candidates.push_back({unanchored_names[u], &unanchored[u], estimateError(unanchored[u], estimates)});
  }
  const Candidate* best = &candidates[0];
  for (const auto& c : candidates) {
    if (c.error_ms < best->error_ms) best = &c;
  }
  if (!best->lyrics->has_value() || best->error_ms > MAX_HELD_OUT_ERROR_MS) return std::nullopt;
  const Activity& active = speech && anyVoiced(speech->voice) ? *speech : static_cast<const Activity&>(vocals);
  return Heard{withVoicedEnds(**best->lyrics, active), best->name};
}

} // namespace everythingplayer::lyrics::align
