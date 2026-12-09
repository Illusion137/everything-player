#pragma once

#include "Text.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace everythingplayer::lyrics {

enum class SyncType { None, Line, Word, Syllable };

struct Segment {
  U16 text;
  double start_ms = 0;
  std::optional<double> end_ms;
};

struct Line {
  U16 text;
  std::optional<double> start_ms;
  std::optional<double> end_ms;
  std::optional<std::vector<Segment>> segments;
};

struct Parsed {
  SyncType sync_type = SyncType::None;
  std::vector<Line> lines;
};

struct HeardWord {
  U16 text;
  double start_ms = 0;
  double end_ms = 0;
  double probability = 0;
};

struct VocalSegment {
  double start_ms = 0;
  double end_ms = 0;
};

struct VocalRepeat {
  double start_ms = 0;
  double end_ms = 0;
  double lag_ms = 0;
};

struct Activity {
  double hop_ms = 0;
  double window_ms = 0;
  double duration_ms = 0;
  std::vector<double> voice;
  std::vector<VocalSegment> segments;
};

struct Speech {
  double hop_ms = 0;
  std::vector<double> voice;
};

/** TrackVocals; each optional is null when the file was analyzed before that model ran */
struct Vocals : Activity {
  std::optional<std::vector<double>> rhythm_beats_ms;
  std::optional<std::vector<HeardWord>> words;
  std::optional<Speech> speech;
  std::optional<std::vector<double>> beat_grid_beats_ms;
};

struct Alignment {
  double duration_ms = 0;
  double frame_ms = 0;
  U16 alphabet;
  double letter_scale = 1;
  std::string letters;
  std::string loudness;
  std::vector<HeardWord> words;
  std::vector<double> downbeats_ms;
  std::vector<VocalRepeat> repeats;
};

namespace align {

struct SungLine {
  U16 text;
  bool section_start = false;
};

using Pull = std::function<double(int line, double ms)>;

std::vector<SungLine> sungLines(const U16& plain);
double wordSyllables(const U16& word);
double lineSyllables(const U16& text);
std::vector<U16> lineWords(const U16& text);

std::optional<Parsed> lineSync(const U16& plain, const Activity& vocals, const Pull& pull = nullptr);
std::optional<Parsed> wordSync(const Parsed& lyrics, const Vocals& vocals);
std::optional<Parsed> syllableWordSync(const Parsed& lyrics);
bool canHear(const U16& plain, const Vocals& vocals);

struct Heard {
  Parsed lyrics;
  std::string picked;
};
std::optional<Heard> heardLineSync(const U16& plain, const Vocals& vocals);

} // namespace align

namespace letters {

std::string lettersOf(const U16& word);
bool isVocable(const U16& word);

std::optional<Parsed> lineSync(const U16& plain, const Alignment& alignment);
std::optional<Parsed> wordSync(const U16& plain, const Alignment& alignment);
std::optional<Parsed> wordSyncLines(const Parsed& lyrics, const Alignment& alignment);

} // namespace letters

} // namespace everythingplayer::lyrics
