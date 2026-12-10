#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace online_songs {

    using Manifests = std::vector<std::pair<std::string, std::filesystem::path>>;

    bool is_manifest_url(const std::string& tja_path_entry);

    std::filesystem::path mirror_dir(const std::string& url);

    // true when any mirror folder changed on disk (a library walked before it is out of date)
    // known_hashes: chart hashes of the songs already in the game's library (any folder). A manifest chart whose
    // hash is among them is not brought in, nor is the box.def of a folder holding one: a player who renamed
    // folders or edited box.def keeps their layout.
    bool sync(const Manifests& manifests, std::atomic<float>& progress,
              const std::unordered_set<std::string>& known_hashes = {});

    std::optional<std::array<std::string, 5>> chart_hashes(const std::filesystem::path& chart);

    bool fetch_song(const std::filesystem::path& chart);

} // namespace online_songs
