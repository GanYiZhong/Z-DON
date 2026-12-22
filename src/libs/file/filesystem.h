#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <rapidjson/istreamwrapper.h>
#include <stop_token>
#include <string>
#include <vector>

#include "rapidjson/document.h"

namespace fs = std::filesystem;

void set_working_directory_to_executable();

void extract_osz(const fs::path& osz_path);
// Z-DON: extracts every file of `zip_path` under `dir` (entry names are UTF-8; ones that would leave `dir`
// are skipped). When every entry sits in one top folder (a Gitea archive), that folder is dropped.
// False when the archive can't be opened or any entry failed.
bool zdon_extract_zip(const fs::path& zip_path, const fs::path& dir);

void ensure_skin_extracted(const std::string& skin_name);

std::vector<std::string> list_available_skins();

// What the directory listing said about a file get_song_files found (Windows; elsewhere `listed` is
// false and a caller that needs the size or write time stats the file).
struct SongFileStamp {
    bool listed = false;
    bool is_dir = false;     // a folder whose name ends in .tja (the walk lists those too)
    bool is_reparse = false; // a link: the listing describes the link, not its target
    int64_t size = -1;
    int64_t ft_write = 0; // FILETIME of the last write
};

class LibraryIndex;

// `stamps`, when given, gets one entry per returned path; `index`, the listing of every folder walked
// (Windows; nullptr elsewhere and when .osz archives were extracted during the walk); `on_found` hears the number
// of charts so far (upstream: the loading bar)
std::vector<fs::path> get_song_files(const std::vector<fs::path>& root_path,
                                     std::vector<SongFileStamp>* stamps = nullptr,
                                     std::shared_ptr<const LibraryIndex>* index = nullptr,
                                     const std::function<void(size_t)>& on_found = {});

rapidjson::Document read_json_file(const fs::path& file_path);
// Z-DON: the same document without the copy: a skin JSON comes straight from the parse cache (shared,
// read-only); others are parsed into a new one
std::shared_ptr<const rapidjson::Document> read_json_shared(const fs::path& file_path);

// Pretty-prints doc over file_path and drops the stale read_json_file cache entry.
bool write_json_file(const fs::path& file_path, const rapidjson::Document& doc);

struct SongListEntry {
    std::string hash;
    std::string title;
    std::string subtitle;
    bool operator==(const SongListEntry&) const = default;
};

struct SongListSnapshot {
    std::vector<SongListEntry> entries;
    uint64_t revision;
};

SongListSnapshot read_song_list_snapshot(const fs::path& path);

void normalize_song_list(const fs::path& path, SongListSnapshot expected, std::vector<SongListEntry> entries,
                         std::stop_token cancellation);

void init_song_list_writer();
uint64_t song_list_write_revision();

std::vector<SongListEntry> read_song_list(const fs::path& path);

void queue_song_list_write(const fs::path& path, const std::vector<SongListEntry>& entries);

void set_song_list_account(const std::string& access_code);
std::string song_list_account();
void set_song_list_folders(const fs::path& favorites, const fs::path& recent);
fs::path song_list_file(const fs::path& folder);
bool is_song_list_file(const fs::path& file);
void write_account_song_lists(const std::string& access_code, const std::vector<std::string>& favorites,
                              const std::vector<std::string>& recent);

fs::path resolve_parent_graphics_path(const fs::path& graphics_path);

// the skin's Graphics path followed by each ancestor's ("screen.parent", followed up to 8 deep)
std::vector<fs::path> resolve_skin_chain(const fs::path& graphics_path);

void set_skin_graphics_path(const fs::path& graphics_path);

// skin roots of every ancestor of the current skin, nearest first (empty without a parent)
std::vector<fs::path> skin_ancestor_roots();

fs::path resolve_skin_path(const fs::path& relative_path);

struct ScannedFolderState {
    bool has_definition;
    bool has_children;
};

// Chart and navigation metadata paths from the completed scan; nullopt outside its roots.
std::optional<std::vector<std::filesystem::path>> get_scanned_song_entries(const std::filesystem::path& directory);
std::optional<ScannedFolderState> get_scanned_folder_state(const std::filesystem::path& directory);
