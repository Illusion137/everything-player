#pragma once

#include "HybridLyricsSyncSpec.hpp"

namespace margelo::nitro::everythingplayer {

class HybridLyricsSync : public HybridLyricsSyncSpec {
public:
  HybridLyricsSync() : HybridObject(TAG) {}

  std::shared_ptr<Promise<std::optional<NativeParsedLyrics>>> letterLineSync(const std::string& plain,
                                                                              const NativeTrackAlignment& alignment) override;
  std::shared_ptr<Promise<std::optional<NativeParsedLyrics>>> letterWordSync(const std::string& plain,
                                                                              const NativeTrackAlignment& alignment) override;
  std::shared_ptr<Promise<std::optional<NativeParsedLyrics>>> letterWordSyncLines(
      const NativeParsedLyrics& lyrics, const NativeTrackAlignment& alignment) override;
  bool canHear(const std::string& plain, const NativeTrackVocals& vocals) override;
  std::shared_ptr<Promise<std::optional<NativeHeardSync>>> heardLineSync(const std::string& plain,
                                                                          const NativeTrackVocals& vocals) override;
  std::shared_ptr<Promise<std::optional<NativeParsedLyrics>>> vocalLineSync(const std::string& plain,
                                                                             const NativeTrackVocals& vocals) override;
  std::shared_ptr<Promise<std::optional<NativeParsedLyrics>>> vocalWordSync(const NativeParsedLyrics& lyrics,
                                                                             const NativeTrackVocals& vocals) override;
  std::shared_ptr<Promise<std::optional<NativeParsedLyrics>>> syllableWordSync(const NativeParsedLyrics& lyrics) override;
};

} // namespace margelo::nitro::everythingplayer
