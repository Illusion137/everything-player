#include "HybridLyricsSync.hpp"
#include "lyrics/Lyrics.hpp"

namespace margelo::nitro::everythingplayer {

namespace core = ::everythingplayer::lyrics;

namespace {

std::vector<core::HeardWord> heardWordsOf(const std::vector<NativeHeardWord>& words) {
  std::vector<core::HeardWord> out;
  out.reserve(words.size());
  for (const auto& w : words) out.push_back({core::toU16(w.text), w.startMs, w.endMs, w.probability});
  return out;
}

core::Vocals vocalsOf(const NativeTrackVocals& native) {
  core::Vocals v;
  v.hop_ms = native.hopMs;
  v.window_ms = native.windowMs;
  v.duration_ms = native.durationMs;
  v.voice = native.voice;
  for (const auto& s : native.segments) v.segments.push_back({s.startMs, s.endMs});
  v.rhythm_beats_ms = native.rhythmBeatsMs;
  if (native.words) v.words = heardWordsOf(*native.words);
  if (native.speechHopMs && native.speechVoice) v.speech = core::Speech{*native.speechHopMs, *native.speechVoice};
  v.beat_grid_beats_ms = native.beatGridBeatsMs;
  return v;
}

core::Alignment alignmentOf(const NativeTrackAlignment& native) {
  core::Alignment a;
  a.duration_ms = native.durationMs;
  a.frame_ms = native.frameMs;
  a.alphabet = core::toU16(native.alphabet);
  a.letter_scale = native.letterScale;
  a.letters = native.letters;
  a.loudness = native.loudness;
  a.words = heardWordsOf(native.words);
  a.downbeats_ms = native.downbeatsMs;
  for (const auto& r : native.repeats) a.repeats.push_back({r.startMs, r.endMs, r.lagMs});
  return a;
}

core::SyncType syncTypeOf(NativeLyricsSyncType type) {
  switch (type) {
    case NativeLyricsSyncType::LINE: return core::SyncType::Line;
    case NativeLyricsSyncType::WORD: return core::SyncType::Word;
    case NativeLyricsSyncType::SYLLABLE: return core::SyncType::Syllable;
    default: return core::SyncType::None;
  }
}

NativeLyricsSyncType nativeSyncType(core::SyncType type) {
  switch (type) {
    case core::SyncType::Line: return NativeLyricsSyncType::LINE;
    case core::SyncType::Word: return NativeLyricsSyncType::WORD;
    case core::SyncType::Syllable: return NativeLyricsSyncType::SYLLABLE;
    default: return NativeLyricsSyncType::NONE;
  }
}

core::Parsed parsedOf(const NativeParsedLyrics& native) {
  core::Parsed p;
  p.sync_type = syncTypeOf(native.syncType);
  for (const auto& l : native.lines) {
    core::Line line{core::toU16(l.text), l.startMs, l.endMs, std::nullopt};
    if (l.segments) {
      std::vector<core::Segment> segments;
      for (const auto& s : *l.segments) segments.push_back({core::toU16(s.text), s.startMs, s.endMs});
      line.segments = std::move(segments);
    }
    p.lines.push_back(std::move(line));
  }
  return p;
}

NativeParsedLyrics nativeParsed(const core::Parsed& p) {
  std::vector<NativeLyricsLine> lines;
  lines.reserve(p.lines.size());
  for (const auto& l : p.lines) {
    std::optional<std::vector<NativeLyricsSegment>> segments;
    if (l.segments) {
      segments.emplace();
      for (const auto& s : *l.segments) segments->emplace_back(core::toU8(s.text), s.start_ms, s.end_ms);
    }
    lines.emplace_back(core::toU8(l.text), l.start_ms, l.end_ms, std::move(segments));
  }
  return NativeParsedLyrics(nativeSyncType(p.sync_type), std::move(lines));
}

std::optional<NativeParsedLyrics> nativeParsed(const std::optional<core::Parsed>& p) {
  if (!p) return std::nullopt;
  return nativeParsed(*p);
}

using ParsedPromise = Promise<std::optional<NativeParsedLyrics>>;

} // namespace

std::shared_ptr<ParsedPromise> HybridLyricsSync::letterLineSync(const std::string& plain,
                                                                const NativeTrackAlignment& alignment) {
  return ParsedPromise::async([text = core::toU16(plain), input = alignmentOf(alignment)] {
    return nativeParsed(core::letters::lineSync(text, input));
  });
}

std::shared_ptr<ParsedPromise> HybridLyricsSync::letterWordSync(const std::string& plain,
                                                                const NativeTrackAlignment& alignment) {
  return ParsedPromise::async([text = core::toU16(plain), input = alignmentOf(alignment)] {
    return nativeParsed(core::letters::wordSync(text, input));
  });
}

std::shared_ptr<ParsedPromise> HybridLyricsSync::letterWordSyncLines(const NativeParsedLyrics& lyrics,
                                                                     const NativeTrackAlignment& alignment) {
  return ParsedPromise::async([parsed = parsedOf(lyrics), input = alignmentOf(alignment)] {
    return nativeParsed(core::letters::wordSyncLines(parsed, input));
  });
}

bool HybridLyricsSync::canHear(const std::string& plain, const NativeTrackVocals& vocals) {
  return vocals.words.has_value() && core::align::canHear(core::toU16(plain), vocalsOf(vocals));
}

std::shared_ptr<Promise<std::optional<NativeHeardSync>>> HybridLyricsSync::heardLineSync(
    const std::string& plain, const NativeTrackVocals& vocals) {
  return Promise<std::optional<NativeHeardSync>>::async(
      [text = core::toU16(plain), input = vocalsOf(vocals)]() -> std::optional<NativeHeardSync> {
        auto heard = core::align::heardLineSync(text, input);
        if (!heard) return std::nullopt;
        return NativeHeardSync(nativeParsed(heard->lyrics), heard->picked);
      });
}

std::shared_ptr<ParsedPromise> HybridLyricsSync::vocalLineSync(const std::string& plain,
                                                               const NativeTrackVocals& vocals) {
  return ParsedPromise::async([text = core::toU16(plain), input = vocalsOf(vocals)] {
    return nativeParsed(core::align::lineSync(text, input));
  });
}

std::shared_ptr<ParsedPromise> HybridLyricsSync::vocalWordSync(const NativeParsedLyrics& lyrics,
                                                               const NativeTrackVocals& vocals) {
  return ParsedPromise::async([parsed = parsedOf(lyrics), input = vocalsOf(vocals)] {
    return nativeParsed(core::align::wordSync(parsed, input));
  });
}

std::shared_ptr<ParsedPromise> HybridLyricsSync::syllableWordSync(const NativeParsedLyrics& lyrics) {
  return ParsedPromise::async([parsed = parsedOf(lyrics)] {
    return nativeParsed(core::align::syllableWordSync(parsed));
  });
}

} // namespace margelo::nitro::everythingplayer
