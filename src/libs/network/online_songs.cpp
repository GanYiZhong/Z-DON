#include "online_songs.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <memory>
#include <mutex>
#include <ranges>
#include <rapidjson/document.h>
#include <spdlog/spdlog.h>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "../notify.h"

namespace fs = std::filesystem;

namespace online_songs {

    bool is_manifest_url(const std::string& entry) {
        return entry.starts_with("http://") || entry.starts_with("https://");
    }

    // Z-DON: the songs go straight into Songs (upstream keeps them in cache/songs/<host>)
    fs::path mirror_dir(const std::string&) {
        return fs::path("Songs");
    }

    namespace {
        fs::path legacy_dir(const std::string& url) {
            std::string host = url.substr(url.find("://") + 3);
            host = host.substr(0, host.find_first_of("/?#"));
            std::ranges::replace(host, ':', '_');
            return fs::path("cache") / "songs" / host;
        }
    } // namespace

} // namespace online_songs

#if defined(YATAIDON_HAS_HTTP)

#include <cpr/cpr.h>
#include <curl/curl.h>

#ifdef GetObject
#undef GetObject
#endif

#include "android_ca.h"
#include "miniz.h" // IWYU pragma: keep

namespace online_songs {

    namespace {

        // a git server holding the manifest's commit; files are fetched from all of them at once
        struct Source {
            explicit Source(std::string u) : url(std::move(u)) {}
            std::string url;
            std::atomic<int> failures{
                0}; // in a row; a server that keeps failing is only tried when nothing else is left
        };

        struct Mirror {
            fs::path dir;
            std::vector<std::unique_ptr<Source>> sources;
            std::string title;
            std::unordered_map<std::string, std::string> files;
            std::unordered_map<std::string, std::array<std::string, 5>> hashes;
            std::unordered_map<std::string, std::string> local;
            // Z-DON: files that were already in the folder (the player's own copy): kept as they are, never fetched,
            // overwritten or removed
            std::unordered_set<std::string> adopted;
        };

        struct State {
            std::mutex mutex;
            std::vector<std::unique_ptr<Mirror>> mirrors;
        };

        State& state() {
            static State s;
            return s;
        }

        fs::path utf8_path(const std::string& s) {
            return fs::path(std::u8string(s.begin(), s.end()));
        }

        std::string url_encode(const std::string& path) {
            static constexpr char hex[] = "0123456789ABCDEF";
            std::string out;
            for (unsigned char c : path) {
                if (std::isalnum(c) || c == '/' || c == '-' || c == '.' || c == '_' || c == '~') {
                    out += static_cast<char>(c);
                } else {
                    out += '%';
                    out += hex[c >> 4];
                    out += hex[c & 15];
                }
            }
            return out;
        }

        void init_session(cpr::Session& session) {
#if defined(__ANDROID__)
            session.SetOption(android_ca());
            curl_easy_setopt(session.GetCurlHolder()->handle, CURLOPT_SSL_EC_CURVES, "X25519:P-256:P-384");
#endif
            curl_easy_setopt(session.GetCurlHolder()->handle, CURLOPT_ACCEPT_ENCODING, "");
        }

        std::string parent_of(const std::string& rel) {
            const auto u8 = utf8_path(rel).parent_path().generic_u8string();
            return {u8.begin(), u8.end()};
        }

        bool safe_relative(const std::string& rel) {
            const fs::path p = utf8_path(rel).lexically_normal();
            return !rel.empty() && p.is_relative() && *p.begin() != ".." && !p.filename().string().starts_with('.');
        }

        bool write_file(const fs::path& target, std::string_view body) {
            std::error_code ec;
            fs::create_directories(target.parent_path(), ec);
            fs::path tmp = target;
            tmp += ".part";
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                out << body;
                if (!out) {
                    fs::remove(tmp, ec);
                    return false;
                }
            }
            fs::rename(tmp, target, ec);
            return !ec;
        }

        bool download(cpr::Session& session, const std::string& url, const fs::path& target) {
            std::error_code ec;
            fs::create_directories(target.parent_path(), ec);
            fs::path tmp = target;
            tmp += ".part";
            bool ok = false;
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                if (out) {
                    session.SetUrl(cpr::Url{url});
                    session.SetTimeout(cpr::Timeout{300000});
                    session.SetConnectTimeout(cpr::ConnectTimeout{5000});
                    const cpr::Response r = session.Download(out);
                    out.close();
                    ok = r.status_code == 200 && r.error.code == cpr::ErrorCode::OK && out;
                }
            }
            if (ok) {
                fs::rename(tmp, target, ec);
                ok = !ec;
            }
            if (!ok) {
                fs::remove(tmp, ec);
                spdlog::warn("Online songs: could not download {}", url);
            }
            return ok;
        }

        std::string read_file(const fs::path& path) {
            std::ifstream in(path, std::ios::binary);
            return {std::istreambuf_iterator<char>(in), {}};
        }

        void load_downloaded(Mirror& m) {
            std::ifstream in(m.dir / ".downloaded");
            std::string line;
            while (std::getline(in, line)) {
                const size_t space = line.find(' ');
                if (space != std::string::npos) {
                    m.local[line.substr(space + 1)] = line.substr(0, space);
                }
            }
        }

        void save_downloaded(const Mirror& m) {
            std::string body;
            for (const auto& [rel, blob] : m.local) {
                body.append(blob).append(1, ' ').append(rel).append(1, '\n');
            }
            write_file(m.dir / ".downloaded", body);
        }

        bool on_disk(const Mirror& m, const std::string& rel) {
            std::error_code ec;
            return fs::exists(m.dir / utf8_path(rel), ec);
        }

        bool has_current(const Mirror& m, const std::string& rel, const std::string& blob) {
            if (m.adopted.contains(rel)) {
                return true;
            }
            auto it = m.local.find(rel);
            return it != m.local.end() && it->second == blob && on_disk(m, rel);
        }

        // one file from the servers of the manifest: job `i` starts at the (i % alive)-th server that is not failing,
        // the others take over when it does not answer
        bool download_any(Mirror& m, cpr::Session& session, size_t i, const std::string& rel, const fs::path& target) {
            constexpr int kGiveUp = 6;
            std::vector<Source*> order;
            for (const auto& src : m.sources) {
                if (src->failures < kGiveUp) {
                    order.push_back(src.get());
                }
            }
            if (!order.empty()) {
                std::ranges::rotate(order, order.begin() + static_cast<std::ptrdiff_t>(i % order.size()));
            }
            for (const auto& src : m.sources) { // the failing ones last: a server may be back
                if (src->failures >= kGiveUp) {
                    order.push_back(src.get());
                }
            }
            for (Source* src : order) {
                if (download(session, src->url + url_encode(rel), target)) {
                    src->failures = 0;
                    return true;
                }
                src->failures++;
            }
            return false;
        }

        // false if any file failed
        template<typename OnDone>
        bool fetch_files(Mirror& m, const std::vector<std::pair<std::string, std::string>>& jobs, OnDone on_done,
                         const std::stop_token& stop = {}) {
            std::mutex result_mutex;
            std::atomic<size_t> next{0};
            std::atomic<bool> complete{true};
            auto worker = [&] {
                cpr::Session session;
                init_session(session);
                for (size_t i = next++; i < jobs.size() && !stop.stop_requested(); i = next++) {
                    const auto& [rel, blob] = jobs[i];
                    if (download_any(m, session, i, rel, m.dir / utf8_path(rel))) {
                        std::scoped_lock lock(result_mutex);
                        m.local[rel] = blob;
                    } else {
                        complete = false;
                    }
                    on_done();
                }
            };
            {
                std::vector<std::jthread> pool;
                for (size_t i = 0; i < std::min<size_t>(16, jobs.size()); i++) {
                    pool.emplace_back(worker);
                }
            }
            save_downloaded(m);
            return complete;
        }

        // the mirror holding `chart` and the chart's path inside it
        std::pair<Mirror*, std::string> find_chart(const fs::path& chart) {
            const fs::path abs = fs::absolute(chart).lexically_normal();
            for (const auto& m : state().mirrors) {
                const fs::path rel = abs.lexically_relative(fs::absolute(m->dir).lexically_normal());
                if (!rel.empty() && *rel.begin() != "..") {
                    const auto u8 = rel.generic_u8string();
                    return {m.get(), std::string(u8.begin(), u8.end())};
                }
            }
            return {nullptr, {}};
        }

        // true when files in dir were written or removed
        bool sync_one(const std::string& url, const fs::path& dir, std::atomic<float>& progress,
                      const std::unordered_set<std::string>& known_hashes) {
            rapidjson::Document cached;
            const std::string cached_text = read_file(dir / ".manifest");
            cached.Parse(cached_text.c_str());
            const bool have_cached = !cached.HasParseError() && cached.IsObject() && cached.HasMember("files");

            cpr::Session session;
            init_session(session);
            session.SetUrl(cpr::Url{url});
            session.SetParameters(
                {{"since", have_cached && cached["version"].IsString() ? cached["version"].GetString() : ""}});
            session.SetTimeout(cpr::Timeout{120000});
            session.SetConnectTimeout(cpr::ConnectTimeout{5000});
            const cpr::Response r = session.Get();

            rapidjson::Document fresh;
            if (r.status_code == 200 && r.error.code == cpr::ErrorCode::OK) {
                fresh.Parse(r.text.c_str());
            }
            const bool got_full = !fresh.HasParseError() && fresh.IsObject() && fresh.HasMember("files");
            if (got_full) {
                write_file(dir / ".manifest", r.text);
            } else if (!have_cached) {
                spdlog::warn("Online songs: no manifest for {} (HTTP {})", url, r.status_code);
                return false;
            } else if (!fresh.IsObject() || !fresh.HasMember("version")) {
                spdlog::warn("Online songs: could not fetch {} (HTTP {}), using the last copy", url, r.status_code);
            }
            const rapidjson::Document& doc = got_full ? fresh : cached;
            if (!doc["commit"].IsString() || !doc["repo"].IsString() || !doc["files"].IsObject() ||
                !doc["stubs"].IsObject() || !doc["hashes"].IsObject()) {
                spdlog::warn("Online songs: malformed manifest for {}", url);
                return false;
            }

            auto m = std::make_unique<Mirror>();
            m->dir = dir;
            if (doc.HasMember("title") && doc["title"].IsString()) {
                m->title = doc["title"].GetString();
            }
            // "mirrors": git servers that all hold the commit (Z-DON's manifest); "repo" alone is upstream's form
            const std::string commit_path = std::string("/media/commit/") + doc["commit"].GetString() + "/";
            if (doc.HasMember("mirrors") && doc["mirrors"].IsArray()) {
                for (const auto& u : doc["mirrors"].GetArray()) {
                    if (u.IsString() && is_manifest_url(u.GetString())) {
                        m->sources.push_back(std::make_unique<Source>(std::string(u.GetString()) + commit_path));
                    }
                }
            }
            if (m->sources.empty()) {
                m->sources.push_back(std::make_unique<Source>(std::string(doc["repo"].GetString()) + commit_path));
            }
            for (const auto& f : doc["files"].GetObject()) {
                if (f.value.IsString() && safe_relative(f.name.GetString())) {
                    m->files.emplace(f.name.GetString(), f.value.GetString());
                }
            }
            for (const auto& h : doc["hashes"].GetObject()) {
                if (h.value.IsArray() && h.value.Size() == 5) {
                    auto& hashes = m->hashes[h.name.GetString()];
                    for (rapidjson::SizeType i = 0; i < 5; i++) {
                        hashes[i] = h.value[i].IsString() ? h.value[i].GetString() : "";
                    }
                }
            }
            load_downloaded(*m);

            for (const auto& rel : m->files | std::views::keys) {
                if (!m->local.contains(rel) && on_disk(*m, rel)) {
                    m->adopted.insert(rel);
                }
            }

            // charts of the manifest that the player already has somewhere else (a renamed folder, another layout)
            std::unordered_set<std::string> elsewhere;
            std::unordered_set<std::string> elsewhere_dirs; // folders whose box.def the player has replaced
            if (!known_hashes.empty()) {
                std::unordered_map<std::string, std::pair<int, int>> counts; // folder -> {charts, of them elsewhere}
                for (const auto& [rel, hashes] : m->hashes) {
                    if (!m->files.contains(rel)) {
                        continue;
                    }
                    const bool away = !on_disk(*m, rel) && std::ranges::any_of(hashes, [&](const std::string& h) {
                        return !h.empty() && known_hashes.contains(h);
                    });
                    if (away) {
                        elsewhere.insert(rel);
                    }
                    for (fs::path d = utf8_path(rel).parent_path(); !d.empty(); d = d.parent_path()) {
                        const auto u8 = d.generic_u8string();
                        auto& c = counts[std::string(u8.begin(), u8.end())];
                        c.first++;
                        c.second += away ? 1 : 0;
                    }
                }
                // a folder whose charts are mostly the player's own elsewhere keeps the player's layout: its
                // box.def is not written again
                for (const auto& [folder, c] : counts) {
                    if (c.second * 2 > c.first) {
                        elsewhere_dirs.insert(folder);
                    }
                }
            }

            int removed = 0;
            for (auto it = m->local.begin(); it != m->local.end();) {
                auto listed = m->files.find(it->first);
                std::string_view blob = it->second;
                if (blob.starts_with('~')) {
                    blob.remove_prefix(1);
                }
                if (listed != m->files.end() && listed->second == blob) {
                    ++it;
                    continue;
                }
                std::error_code ec;
                fs::remove(dir / utf8_path(it->first), ec);
                it = m->local.erase(it);
                removed++;
            }

            int stubs = 0;
            for (const auto& s : doc["stubs"].GetObject()) {
                const std::string rel = s.name.GetString();
                auto blob = m->files.find(rel);
                if (blob == m->files.end() || !s.value.IsString() || m->adopted.contains(rel) ||
                    elsewhere.contains(rel)) {
                    continue;
                }
                if (utf8_path(rel).extension() == ".def" && !on_disk(*m, rel)) {
                    if (elsewhere_dirs.contains(parent_of(rel))) {
                        continue; // the player's own folder holds this one's songs
                    }
                }
                // a box.def comes whole; a chart is a stub until fetch_song brings the real one
                const bool chart = utf8_path(rel).extension() == ".tja" && m->hashes.contains(rel);
                const std::string marker = chart ? "~" + blob->second : blob->second;
                auto have = m->local.find(rel);
                if (have != m->local.end() && (have->second == marker || have->second == blob->second) &&
                    on_disk(*m, rel)) {
                    continue;
                }
                if (write_file(dir / utf8_path(rel), {s.value.GetString(), s.value.GetStringLength()})) {
                    m->local[rel] = marker;
                    stubs++;
                }
            }

            // charts the server sent no stub for are fetched whole so song select still lists them
            std::vector<std::pair<std::string, std::string>> jobs;
            for (const auto& [rel, blob] : m->files) {
                const fs::path ext = utf8_path(rel).extension();
                if ((ext == ".tja" || ext == ".def") && !m->local.contains(rel) && !m->adopted.contains(rel) &&
                    !elsewhere.contains(rel) && !(ext == ".def" && elsewhere_dirs.contains(parent_of(rel)))) {
                    jobs.emplace_back(rel, blob);
                }
            }
            std::atomic<size_t> done{0};
            fetch_files(*m, jobs, [&] { progress = static_cast<float>(++done) / jobs.size(); });
            spdlog::info("Online songs ({}): {} files listed, {} stubs written, {} downloaded, {} removed", url,
                         m->files.size(), stubs, jobs.size(), removed);
            state().mirrors.push_back(std::move(m));
            return stubs > 0 || !jobs.empty() || removed > 0;
        }

        // files from the old place (cache/songs/<host>) moved into the new one, nothing overwritten
        void move_tree(const fs::path& from, const fs::path& to) {
            std::error_code ec;
            for (const auto& e : fs::directory_iterator(from, ec)) {
                const fs::path target = to / e.path().filename();
                if (e.is_directory(ec) && fs::is_directory(target, ec)) {
                    move_tree(e.path(), target);
                } else if (!fs::exists(target, ec)) {
                    fs::create_directories(to, ec);
                    fs::rename(e.path(), target, ec);
                }
            }
            fs::remove(from, ec); // only when empty
        }

        void migrate_legacy(const std::string& url, const fs::path& dir) {
            std::error_code ec;
            const fs::path old = legacy_dir(url);
            if (old == dir || !fs::is_directory(old, ec)) {
                return;
            }
            spdlog::info("Online songs: moving {} into {}", old.string(), dir.string());
            move_tree(old, dir);
            fs::remove(old.parent_path(), ec);
        }

    } // namespace

    bool sync(const Manifests& manifests, std::atomic<float>& progress,
              const std::unordered_set<std::string>& known_hashes) {
        std::scoped_lock lock(state().mutex);
        bool changed = false;
        for (const auto& [url, dir] : manifests) {
            if (std::ranges::contains(state().mirrors, dir, &Mirror::dir)) {
                continue;
            }
            progress = 0.0f;
            try {
                migrate_legacy(url, dir);
                changed |= sync_one(url, dir, progress, known_hashes);
            } catch (const std::exception& e) {
                spdlog::error("Online songs ({}): {}", url, e.what());
            }
        }
        return changed;
    }

    std::optional<std::array<std::string, 5>> chart_hashes(const fs::path& chart) {
        std::scoped_lock lock(state().mutex);
        auto [m, rel] = find_chart(chart);
        if (!m) {
            return std::nullopt;
        }
        auto it = m->hashes.find(rel);
        return it != m->hashes.end() ? std::optional(it->second) : std::nullopt;
    }

    bool fetch_song(const fs::path& chart) {
        std::scoped_lock lock(state().mutex);
        auto [m, chart_rel] = find_chart(chart);
        if (!m) {
            return true;
        }
        const size_t slash = chart_rel.rfind('/');
        const std::string prefix = slash == std::string::npos ? "" : chart_rel.substr(0, slash + 1);
        std::vector<std::pair<std::string, std::string>> jobs;
        for (const auto& [rel, blob] : m->files) {
            if (rel.starts_with(prefix) && rel.find('/', prefix.size()) == std::string::npos &&
                !has_current(*m, rel, blob)) {
                jobs.emplace_back(rel, blob);
            }
        }
        if (jobs.empty()) {
            return true;
        }
        spdlog::info("Online songs: downloading {} file(s) for {}", jobs.size(), chart.string());
        notify("Downloading song");
        return fetch_files(*m, jobs, [] {});
    }

    std::string title(const fs::path& mirror) {
        std::scoped_lock lock(state().mutex);
        const auto it = std::ranges::find(state().mirrors, mirror, &Mirror::dir);
        return it != state().mirrors.end() ? (*it)->title : std::string();
    }

    bool fetch_all(const std::string& url, const fs::path& mirror, Progress& progress, const std::stop_token& stop) {
        std::atomic<float> sync_progress{0.0f};
        sync({{url, mirror}}, sync_progress);
        std::scoped_lock lock(state().mutex);
        const auto it = std::ranges::find(state().mirrors, mirror, &Mirror::dir);
        if (it == state().mirrors.end()) {
            return false;
        }
        Mirror& m = **it;
        std::vector<std::pair<std::string, std::string>> jobs;
        for (const auto& [rel, blob] : m.files) {
            if (!has_current(m, rel, blob)) {
                jobs.emplace_back(rel, blob);
            }
        }
        progress.done = 0;
        progress.total = jobs.size();
        spdlog::info("Online songs ({}): downloading {} file(s)", url, jobs.size());
        const bool complete = fetch_files(m, jobs, [&] { ++progress.done; }, stop);
        return complete && !stop.stop_requested();
    }

    std::string install_archive(const std::string& url, const fs::path& target, const std::stop_token& stop) {
        std::error_code ec;
        fs::path archive = target;
        archive += ".zip";
        cpr::Session session;
        init_session(session);
        session.SetProgressCallback(
            cpr::ProgressCallback{[&stop](auto, auto, auto, auto, intptr_t) { return !stop.stop_requested(); }});
        if (!download(session, url, archive)) {
            return stop.stop_requested() ? "Download cancelled" : "Could not download " + url;
        }

        fs::path staging = target;
        staging += ".part";
        fs::remove_all(staging, ec);
        mz_zip_archive zip = {};
        std::string error;
        if (!mz_zip_reader_init_file(&zip, archive.string().c_str(), 0)) {
            error = "The download is not a zip archive";
        }
        const mz_uint count = error.empty() ? mz_zip_reader_get_num_files(&zip) : 0;
        for (mz_uint i = 0; i < count && error.empty(); i++) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&zip, i, &st) || st.m_is_directory) {
                continue;
            }
            const std::string name = st.m_filename;
            const size_t top = name.find('/');
            const std::string rel = top == std::string::npos ? std::string() : name.substr(top + 1);
            if (!safe_relative(rel)) {
                continue;
            }
            size_t size = 0;
            void* data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
            if (!data || !write_file(staging / utf8_path(rel), {static_cast<const char*>(data), size})) {
                error = "Could not extract " + rel;
            }
            mz_free(data);
        }
        mz_zip_reader_end(&zip); // a no-op when init failed
        fs::remove(archive, ec);
        if (error.empty() && stop.stop_requested()) {
            error = "Download cancelled";
        }
        if (!error.empty()) {
            fs::remove_all(staging, ec);
            return error;
        }
        fs::remove_all(target, ec);
        fs::rename(staging, target, ec);
        return ec ? "Could not replace " + target.string() + ": " + ec.message() : std::string();
    }

} // namespace online_songs

#else // no HTTP client

namespace online_songs {

    bool sync(const Manifests&, std::atomic<float>&, const std::unordered_set<std::string>&) {
        return false;
    }

    std::optional<std::array<std::string, 5>> chart_hashes(const fs::path&) {
        return std::nullopt;
    }

    bool fetch_song(const fs::path&) {
        return true;
    }

    std::string title(const fs::path&) {
        return {};
    }

    bool fetch_all(const std::string&, const fs::path&, Progress&, const std::stop_token&) {
        return false;
    }

    std::string install_archive(const std::string&, const fs::path&, const std::stop_token&) {
        return "This build has no HTTP client";
    }

} // namespace online_songs

#endif
