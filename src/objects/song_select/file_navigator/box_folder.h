#pragma once

#include <ostream>

#include "../../../libs/global_data.h"
#include "../../../libs/jobs.h"
#include "box_base.h"

class FolderBox : public BaseBox {
public:
    int tja_count{0};
    bool is_osu_folder = false;
    std::map<int, Crown> crown;
    std::map<int, Crown> crown_p2;
    bool entered = false;
    bool genre_voice_started = false;
    bool genre_voice_pending = false;
    std::string custom_voice;
    std::string hover_voice() const;
    std::unique_ptr<FadeAnimation> enter_fade;
    std::optional<Texture> box_texture;
    std::optional<Texture> box_icon;

    // Z-DON: box.png and box_icon.png are decoded on a worker; update() uploads one a frame (ten folders appearing
    // at once were ten decodes in one frame)
    struct PendingImage {
        std::string path;
        Image image{};
        jobs::Handle job;
        ~PendingImage();
    };
    std::shared_ptr<PendingImage> pending_texture;
    std::shared_ptr<PendingImage> pending_icon;

    FolderBox(const fs::path& path, const BoxDef& box_def);
    ~FolderBox() override;

    void load_text() override;
    void unload_text() override;

    void update(double current_time) override;

    void enter_box() override;
    void exit_box() override;

    void refresh_scores();
    static void run_deferred_scans(std::atomic<bool>& abort_flag);
    bool scan_pending = false;
    static void invalidate_scan_cache();
    // YATAIDON_LIBRARY_DUMP: every cached folder scan, then `scan_paths` scanned now (sorted by path)
    static void dump_scans(std::ostream& out, const std::vector<fs::path>& scan_paths);

    const char* lua_kind() const override { return "folder"; }
};
