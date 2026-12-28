#include "audio.h"

#include "../../platform/platform_ios.h"
#include "../../platform/platform_windows.h"
#include "../asset_cache.h"
#include "../audio_dev.h"
#include "../fixed_step.h"
#include "../global_data.h"
#include "../jobs.h"
#include "../notify.h"
#include "../profiler.h"
#include "../spare_thread.h"
#include "../test_mode.h"
#include "../zdon_os.h"
#include "loudness.h"
#include "spdlog/spdlog.h"
#ifdef SUPPORT_FUMEN
#include "../optional/nub.h"
#include "../optional/nus3bank.h"
#endif
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_set>

#include "../file/filesystem.h"

// Z-DON: decoded sounds are kept as 16-bit samples (sound::pcm16), half of float. A whole sound is scaled
// by its peak (above 1.0 when a decode overshoots), so its step is 1/32767 of that; a long one decoded in
// the background (ProgressiveHead) does not know its peak yet and keeps 2.0 of headroom. ZDON_PCM16=0: float.
static bool pcm16_enabled() {
    static const bool on = [] {
        const char* v = std::getenv("ZDON_PCM16");
        return !(v && *v == '0');
    }();
    return on;
}
static constexpr float kProgressivePeak = 2.0f;

static void float_to_pcm16(const float* in, size_t n, float peak, int16_t* out) {
    const float k = 32767.0f / peak;
    for (size_t i = 0; i < n; ++i) {
        out[i] = static_cast<int16_t>(std::lrintf(std::clamp(in[i] * k, -32767.0f, 32767.0f)));
    }
}

// the float samples of a whole decoded sound as pcm16 (frees data)
static void compact_sound(sound& snd) {
    if (!pcm16_enabled() || !snd.data || snd.decode_job || snd.pcm16) {
        return;
    }
    const size_t n = static_cast<size_t>(snd.frame_count) * snd.channels;
    float peak = 1.0f;
    for (size_t i = 0; i < n; ++i) {
        peak = std::max(peak, std::fabs(snd.data[i]));
    }
    snd.pcm16 = new int16_t[std::max<size_t>(n, 1)];
    float_to_pcm16(snd.data, n, peak, snd.pcm16);
    snd.pcm16_scale = peak / 32767.0f;
    delete[] snd.data;
    snd.data = nullptr;
}

static size_t pcm_bytes(const sound& snd) {
    return static_cast<size_t>(snd.frame_count) * snd.channels * (snd.pcm16 ? sizeof(int16_t) : sizeof(float));
}

static void free_pcm(sound& snd) {
    delete[] snd.data;
    delete[] snd.pcm16;
    snd.data = nullptr;
    snd.pcm16 = nullptr;
}

// Z-DON: sounds decoded ahead by predecode_screen_sounds, by path, until load_screen_sounds of that screen
namespace {
    struct PreSound {
        sound snd{};                           // a short sound: data, frame_count, sample_rate, channels
        std::shared_ptr<ProgressiveHead> head; // a long one: its first seconds (load_sound_progressive)
        size_t bytes = 0;                      // of PCM written
        uint64_t size = 0;
        int64_t mtime = 0;
    };
    struct SoundBatch {
        std::string screen;
        std::atomic<bool> cancel{false};
        std::mutex mutex;
        std::unordered_map<std::string, PreSound> sounds;
        size_t bytes = 0;
        size_t used = 0;
        bool done = false;
        double ms = 0;
    };
    constexpr size_t kPredecodeSoundCap = size_t{64} << 20;
    std::mutex batch_slot_mutex;
    std::shared_ptr<SoundBatch> batch_slot;

    std::string predecode_key(const fs::path& p) {
        return p.lexically_normal().generic_string();
    }
    bool file_stat(const fs::path& p, uint64_t& size, int64_t& mtime) {
        std::error_code ec;
        size = static_cast<uint64_t>(fs::file_size(p, ec));
        if (ec) {
            return false;
        }
        mtime = static_cast<int64_t>(fs::last_write_time(p, ec).time_since_epoch().count());
        return !ec;
    }
    void free_batch_locked(SoundBatch& b) {
        for (auto& [key, ps] : b.sounds) {
            free_pcm(ps.snd);
        }
        b.sounds.clear();
        b.bytes = 0;
    }
    std::shared_ptr<SoundBatch> current_batch() {
        std::scoped_lock lock(batch_slot_mutex);
        return batch_slot;
    }
    // empties the slot; logs what the dropped batch held when `why` is set
    void drop_batch(const char* why) {
        std::shared_ptr<SoundBatch> b;
        {
            std::scoped_lock lock(batch_slot_mutex);
            b = std::move(batch_slot);
            batch_slot.reset();
        }
        if (!b) {
            return;
        }
        b->cancel.store(true, std::memory_order_release);
        std::scoped_lock lock(b->mutex);
        if (why) {
            spdlog::info("Sound predecode for {}: {} ({} used, {} not needed)", b->screen, why, b->used,
                         b->sounds.size());
        }
        free_batch_locked(*b);
    }
    // Short sounds of the coming menu screens decoded ahead of their first use (predecode_first_uses), by path;
    // they stay until played. `generation` drops the jobs of an old skin or sample rate.
    struct AheadSounds {
        std::mutex mutex;
        std::unordered_map<std::string, PreSound> sounds;
        std::atomic<unsigned> generation{0};
    };
    AheadSounds& ahead_sounds() {
        static auto* a = new AheadSounds();
        return *a;
    }
    void drop_ahead_sounds() {
        AheadSounds& a = ahead_sounds();
        std::scoped_lock lock(a.mutex);
        ++a.generation;
        for (auto& [key, ps] : a.sounds) {
            free_pcm(ps.snd);
        }
        a.sounds.clear();
    }
    bool take_ahead(const fs::path& file_path, PreSound& out) {
        PreSound ps;
        {
            AheadSounds& a = ahead_sounds();
            std::scoped_lock lock(a.mutex);
            auto it = a.sounds.find(predecode_key(file_path));
            if (it == a.sounds.end()) {
                return false;
            }
            ps = it->second;
            a.sounds.erase(it);
        }
        uint64_t size = 0;
        int64_t mtime = 0;
        if (!file_stat(file_path, size, mtime) || size != ps.size || mtime != ps.mtime) {
            free_pcm(ps.snd);
            return false;
        }
        out = std::move(ps);
        return true;
    }
    // the predecoded PCM of file_path when its file is unchanged (the caller owns out.snd.data / out.head then)
    bool take_predecoded(const fs::path& file_path, PreSound& out) {
        if (take_ahead(file_path, out)) {
            return true;
        }
        std::shared_ptr<SoundBatch> b = current_batch();
        if (!b) {
            return false;
        }
        PreSound ps;
        {
            std::scoped_lock lock(b->mutex);
            auto it = b->sounds.find(predecode_key(file_path));
            if (it == b->sounds.end()) {
                return false;
            }
            ps = it->second;
            b->bytes -= std::min(b->bytes, ps.bytes);
            b->sounds.erase(it);
        }
        uint64_t size = 0;
        int64_t mtime = 0;
        if (!file_stat(file_path, size, mtime) || size != ps.size || mtime != ps.mtime) {
            free_pcm(ps.snd); // changed since: decoded again (a head frees itself)
            return false;
        }
        {
            std::scoped_lock lock(b->mutex);
            ++b->used;
        }
        out = std::move(ps);
        return true;
    }
    bool predecode_enabled() {
        static const bool on = [] {
            const char* v = std::getenv("ZDON_PREDECODE");
            return !(v && *v == '0');
        }();
        return on;
    }
    // dev hook ZDON_PREDECODE_VERIFY=1: every sound taken from a predecode is decoded again the usual way and compared
    bool predecode_verify() {
        static const bool on = std::getenv("ZDON_PREDECODE_VERIFY") != nullptr;
        return on;
    }
    bool same_pcm(const sound& a, const sound& b, size_t frames) {
        if (a.channels != b.channels || a.sample_rate != b.sample_rate) {
            return false;
        }
        if (a.pcm16 && b.pcm16) {
            return a.pcm16_scale == b.pcm16_scale &&
                   std::memcmp(a.pcm16, b.pcm16, frames * a.channels * sizeof(int16_t)) == 0;
        }
        return a.data && b.data && std::memcmp(a.data, b.data, frames * a.channels * sizeof(float)) == 0;
    }
} // namespace

#ifdef SUPPORT_FUMEN
static bool is_bank_file(const fs::path& p) {
    auto ext = p.extension();
    return ext == ".nus3bank" || ext == ".nub";
}
static bool decode_bank(const fs::path& p, gen4::DecodedAudio& out) {
    return p.extension() == ".nub" ? gen3::decode_nub(p, out) : gen4::decode_nus3bank(p, out);
}
#endif
#ifndef __EMSCRIPTEN__ // FFmpeg decodes what libsndfile cannot
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

// Decode any audio file to float32 interleaved via FFmpeg.
// Returns false on failure; on success fills frames/sample_rate/channels/data (caller frees).
static bool ffmpeg_decode_float(const char* path, float** out_data, sf_count_t* out_frames, unsigned int* out_rate,
                                unsigned int* out_channels, unsigned int requested_rate = 0,
                                const std::atomic<bool>* cancelled = nullptr) {
    AVFormatContext* fmt = nullptr;
    if (cancelled) {
        fmt = avformat_alloc_context();
        if (!fmt) {
            return false;
        }
        fmt->interrupt_callback.callback = [](void* flag) -> int {
            return static_cast<const std::atomic<bool>*>(flag)->load(std::memory_order_relaxed) ? 1 : 0;
        };
        fmt->interrupt_callback.opaque = const_cast<std::atomic<bool>*>(cancelled);
    }
    if (avformat_open_input(&fmt, path, nullptr, nullptr) < 0) {
        return false;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return false;
    }
    int audio_idx = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            audio_idx = static_cast<int>(i);
            break;
        }
    }
    if (audio_idx < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    auto* par = fmt->streams[audio_idx]->codecpar;
    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    if (!codec) {
        avformat_close_input(&fmt);
        return false;
    }
    AVCodecContext* dec = avcodec_alloc_context3(codec);
    if (avcodec_parameters_to_context(dec, par) < 0) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }
    if (avcodec_open2(dec, codec, nullptr) < 0) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }

    SwrContext* swr = nullptr;
    // Keep mono sources mono, like the libsndfile path; the mixer pans them.
    AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
    if (dec->ch_layout.nb_channels == 1) {
        out_layout = AV_CHANNEL_LAYOUT_MONO;
    }
    int out_ch = out_layout.nb_channels;
    const int output_rate = requested_rate ? static_cast<int>(requested_rate) : dec->sample_rate;
    if (swr_alloc_set_opts2(&swr, &out_layout, AV_SAMPLE_FMT_FLT, output_rate, &dec->ch_layout, dec->sample_fmt,
                            dec->sample_rate, 0, nullptr) < 0 ||
        !swr) {
        swr_free(&swr);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }
    if (swr_init(swr) < 0) {
        swr_free(&swr);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }

    std::vector<float> pcm;
    if (fmt->duration > 0) {
        const double estimate = static_cast<double>(fmt->duration) / AV_TIME_BASE * output_rate * out_ch;
        if (estimate > 0 && estimate < (32u << 20) / sizeof(float)) {
            pcm.reserve(static_cast<size_t>(estimate));
        }
    }
    std::vector<float> conversion;
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frm = av_frame_alloc();
    if (!pkt || !frm) {
        av_packet_free(&pkt);
        av_frame_free(&frm);
        swr_free(&swr);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }

    auto drain = [&] {
        while (true) {
            int r = avcodec_receive_frame(dec, frm);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
                break;
            }
            if (r < 0) {
                break;
            }
            int64_t n = swr_get_out_samples(swr, frm->nb_samples);
            if (n <= 0) {
                av_frame_unref(frm);
                continue;
            }
            if (conversion.size() < static_cast<size_t>(n) * out_ch) {
                conversion.resize(static_cast<size_t>(n) * out_ch);
            }
            uint8_t* op = reinterpret_cast<uint8_t*>(conversion.data());
            int got = swr_convert(swr, &op, static_cast<int>(n), const_cast<const uint8_t**>(frm->extended_data),
                                  frm->nb_samples);

            if (got > 0) {
                pcm.insert(pcm.end(), conversion.begin(), conversion.begin() + got * out_ch);
            } else if (got < 0) {
                spdlog::error("ffmpeg_decode_float: swr_convert failed for {}", path);
            }
            av_frame_unref(frm);
        }
    };

    while ((!cancelled || !cancelled->load(std::memory_order_relaxed)) && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == audio_idx) {
            if (avcodec_send_packet(dec, pkt) < 0) {
                spdlog::error("ffmpeg_decode_float: avcodec_send_packet failed for {}", path);
            } else {
                drain();
            }
        }
        av_packet_unref(pkt);
    }
    avcodec_send_packet(dec, nullptr);
    drain();

    // A rate conversion retains a short filter tail after the decoder drains.
    conversion.resize(4096 * out_ch);
    for (;;) {
        uint8_t* output = reinterpret_cast<uint8_t*>(conversion.data());
        int got = swr_convert(swr, &output, 4096, nullptr, 0);
        if (got <= 0) {
            break;
        }
        pcm.insert(pcm.end(), conversion.begin(), conversion.begin() + got * out_ch);
    }

    av_packet_free(&pkt);
    av_frame_free(&frm);
    swr_free(&swr);

    if (pcm.empty() || (cancelled && cancelled->load(std::memory_order_relaxed))) {
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return false;
    }

    *out_rate = static_cast<unsigned int>(output_rate);
    *out_channels = static_cast<unsigned int>(out_ch);
    *out_frames = static_cast<sf_count_t>(pcm.size() / out_ch);
    *out_data = new float[pcm.size()];
    std::ranges::copy(pcm, *out_data);

    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return true;
}
#endif // Android/iOS FFmpeg audio fallback

static sf_count_t vf_get_filelen(void* user_data) {
    auto* vf = static_cast<VirtualFile*>(user_data);
    return static_cast<sf_count_t>(vf->data->size());
}

static sf_count_t vf_seek(sf_count_t offset, int whence, void* user_data) {
    auto* vf = static_cast<VirtualFile*>(user_data);
    sf_count_t size = static_cast<sf_count_t>(vf->data->size());

    switch (whence) {
    case SEEK_SET:
        vf->pos = offset;
        break;
    case SEEK_CUR:
        vf->pos += offset;
        break;
    case SEEK_END:
        vf->pos = size + offset;
        break;
    default:
        return -1;
    }

    vf->pos = std::max<sf_count_t>(vf->pos, 0);
    vf->pos = std::min(vf->pos, size);
    return vf->pos;
}

static sf_count_t vf_read(void* ptr, sf_count_t count, void* user_data) {
    auto* vf = static_cast<VirtualFile*>(user_data);
    sf_count_t remaining = static_cast<sf_count_t>(vf->data->size()) - vf->pos;
    sf_count_t to_read = std::min(count, remaining);
    if (to_read <= 0) {
        return 0;
    }
    std::memcpy(ptr, vf->data->data() + vf->pos, static_cast<std::size_t>(to_read));
    vf->pos += to_read;
    return to_read;
}

static sf_count_t vf_write(const void*, sf_count_t, void*) {
    return 0; // read-only
}

static sf_count_t vf_tell(void* user_data) {
    return static_cast<VirtualFile*>(user_data)->pos;
}

AudioEngine::AudioEngine() {
    activate_cells = std::make_unique<ActivateCell[]>(kActivateCap);
    for (size_t i = 0; i < kActivateCap; i++) {
        activate_cells[i].seq.store(i, std::memory_order_relaxed);
    }
    active_voices.reserve(kSlotChunk * kMaxSlotChunks); // the mixer never allocates
}

#if defined(YATAIDON_HAS_RTAUDIO)
static void rtaudio_error_log(RtAudioErrorType type, const std::string& errorText) {
    if (type == RTAUDIO_WARNING) {
        spdlog::warn("RtAudio: {}", errorText);
    } else {
        spdlog::error("RtAudio: {}", errorText);
    }
}
#endif

#if defined(YATAIDON_HAS_RTAUDIO)
struct RtAudioBackend {
    int device_type;
    RtAudio::Api api;
    const char* name;
};

static const RtAudioBackend* find_rtaudio_backend(int device_type) {
    static constexpr RtAudioBackend backends[] = {
        {1, RtAudio::LINUX_ALSA, "ALSA"},       {2, RtAudio::LINUX_PULSE, "PulseAudio"},
        {3, RtAudio::UNIX_JACK, "JACK"},        {4, RtAudio::LINUX_OSS, "OSS"},
        {5, RtAudio::MACOSX_CORE, "CoreAudio"}, {6, RtAudio::WINDOWS_DS, "DirectSound"},
        {7, RtAudio::WINDOWS_WASAPI, "WASAPI"}, {8, RtAudio::WINDOWS_ASIO, "ASIO"},
    };

    const auto backend = std::ranges::find(backends, device_type, &RtAudioBackend::device_type);
    return backend != std::end(backends) ? backend : nullptr;
}
#endif

std::vector<std::string> enumerate_audio_devices(int device_type) {
    std::vector<std::string> names;

#if defined(YATAIDON_HAS_RTAUDIO)
    if (const auto* backend = find_rtaudio_backend(device_type)) {
        try {
            RtAudio rt(backend->api, rtaudio_error_log);
            for (unsigned int id : rt.getDeviceIds()) {
                RtAudio::DeviceInfo info = rt.getDeviceInfo(id);
                if (info.outputChannels > 0 && !info.name.empty()) {
                    names.push_back(info.name);
                }
            }
        } catch (const std::exception& e) {
            spdlog::warn("Failed to enumerate RtAudio devices: {}", e.what());
        }
        return names;
    }
#endif

#ifdef _WIN32
    switch (device_type) {
    case 9:
        return win32_enumerate_portaudio_devices(paWDMKS);
    case 10:
        return win32_enumerate_portaudio_devices(paMME);
    default:
        break;
    }
#endif

    // Default (SDL3) backend and any unrecognized type: enumerate SDL3 devices.
    bool init_here = false;
    if (!(SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        init_here = true;
    }

    int count = 0;
    SDL_AudioDeviceID* devices = SDL_GetAudioPlaybackDevices(&count);
    if (devices) {
        for (int i = 0; i < count; i++) {
            const char* name = SDL_GetAudioDeviceName(devices[i]);
            if (name && *name) {
                names.emplace_back(name);
            }
        }
        SDL_free(devices);
    }
    if (init_here) {
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    return names;
}

AudioEngine::~AudioEngine() {
    close_audio_device();
    stop_decoder();
    reclaim(true);
    delete mixer_streams.exchange(nullptr);
    for (auto& chunk : slot_chunks) {
        delete[] chunk.exchange(nullptr);
    }
}

// Splits one source frame into left/right: mono at constant power by pan (the arcade's: 0.707 a side in the middle),
// stereo attenuated on the far side.
template<class T>
static inline void pan_frame(const T* src, unsigned int channels, float pan, float mono_l, float mono_r, float& left,
                             float& right) {
    if (channels == 1) {
        left = static_cast<float>(src[0]) * mono_l;
        right = static_cast<float>(src[0]) * mono_r;
    } else {
        left = static_cast<float>(src[0]);
        right = static_cast<float>(src[1]);
        if (pan < 0.5f) {
            right *= (pan * 2.0f);
        } else if (pan > 0.5f) {
            left *= ((1.0f - pan) * 2.0f);
        }
    }
}

// The source between two frames (Catmull-Rom), for a pitch other than 1; the ends hold their last frame.
template<class T>
static inline void frame_at(const T* data, unsigned int channels, unsigned int end, double pos, float* f) {
    const auto i = static_cast<long>(pos);
    const auto t = static_cast<float>(pos - static_cast<double>(i));
    const long last = static_cast<long>(end) - 1;
    const T* a = data + static_cast<size_t>(std::max(i - 1, 0L)) * channels;
    const T* b = data + static_cast<size_t>(i) * channels;
    const T* c = data + static_cast<size_t>(std::min(i + 1, last)) * channels;
    const T* d = data + static_cast<size_t>(std::min(i + 2, last)) * channels;
    for (unsigned int k = 0; k < std::min(channels, 2u); k++) {
        const auto s0 = static_cast<float>(a[k]), s1 = static_cast<float>(b[k]), s2 = static_cast<float>(c[k]),
                   s3 = static_cast<float>(d[k]);
        f[k] =
            s1 + 0.5f * t * (s2 - s0 + t * (2.0f * s0 - 5.0f * s1 + 4.0f * s2 - s3 + t * (3.0f * (s1 - s2) + s3 - s0)));
    }
}

void AudioEngine::mix(float* out, unsigned int framesPerBuffer, AudioEngine* engine) {
    PROFILE_SCOPE();

    const unsigned long buffer_size = framesPerBuffer * 2;
    std::memset(out, 0, buffer_size * sizeof(float));

    if (!engine) {
        return;
    }
    // Dev hook: ZDON_TEST_AUDIO_LOST=<seconds>: the first device opened goes silent after that long, as if unplugged
    static const char* lost_after = std::getenv("ZDON_TEST_AUDIO_LOST");
    if (lost_after && engine->device_opens.load(std::memory_order_relaxed) == 1) {
        static unsigned long long played = 0; // this callback's only
        played += framesPerBuffer;
        if (static_cast<double>(played) > std::atof(lost_after) * engine->target_sample_rate) {
            return;
        }
    }

    const bool stats = audio_dev::stats_enabled();
    const int64_t t_start = stats ? audio_dev::now_ns() : 0;

    // No lock: what is freed elsewhere waits until this callback has left (see retire)
    engine->mix_epoch.fetch_add(1, std::memory_order_seq_cst);
    engine->mix_sounds(out, framesPerBuffer);
    if (stats) {
        audio_dev::record_voices(engine->active_voices.size());
    }
    engine->mix_streams(out, framesPerBuffer);
    if (MixTail& tail = engine->cut_tail; tail.left != 0.0f || tail.right != 0.0f) {
        const float fade = std::exp(-1.0f / (0.0015f * static_cast<float>(engine->target_sample_rate)));
        for (unsigned long i = 0; i < buffer_size; i += 2) {
            out[i] += tail.left;
            out[i + 1] += tail.right;
            tail.left *= fade;
            tail.right *= fade;
        }
        if (std::max(std::abs(tail.left), std::abs(tail.right)) < 1e-5f) {
            tail = {};
        }
    }
    engine->mix_epoch.fetch_add(1, std::memory_order_seq_cst);

    audio_dev::capture(out, framesPerBuffer);
    const float master_vol = engine->master_volume.load(std::memory_order_relaxed);
    // overlapping sounds past full scale are turned down together, back up over ~80 ms, instead of clipping
    const float release = 1.0f - std::exp(-1.0f / (0.08f * static_cast<float>(engine->target_sample_rate)));
    float gain = engine->limiter_gain;
    for (unsigned long i = 0; i < buffer_size; i += 2) {
        const float left = out[i] * master_vol, right = out[i + 1] * master_vol;
        const float peak = std::max(std::abs(left), std::abs(right));
        gain += (1.0f - gain) * release;
        if (peak * gain > 1.0f) {
            gain = 1.0f / peak;
        }
        out[i] = std::clamp(left * gain, -1.0f, 1.0f);
        out[i + 1] = std::clamp(right * gain, -1.0f, 1.0f);
    }
    engine->limiter_gain = gain > 0.99999f ? 1.0f : gain;
    if (stats) {
        audio_dev::record_callback(audio_dev::now_ns() - t_start, 0);
    }
}

static void cut_voice(MixTail& tail, MixTail& last) {
    tail.left += last.left;
    tail.right += last.right;
    last = {};
}

void AudioEngine::mix_sounds(float* out, unsigned int framesPerBuffer) {
    const float* newest = out + static_cast<size_t>(framesPerBuffer - 1) * 2;
    auto add_voice = [this](SoundId id) {
        SoundSlot& s = *slot_at(id);
        if (!s.in_active) {
            s.in_active = true;
            active_voices.push_back(id); // capacity reserved for every possible slot
        }
    };
    // voices play_sound started since the last callback
    for (;;) {
        const size_t pos = activate_tail.load(std::memory_order_relaxed);
        ActivateCell& cell = activate_cells[pos % kActivateCap];
        if (cell.seq.load(std::memory_order_acquire) != pos + 1) {
            break;
        }
        const SoundId id = cell.id;
        cell.seq.store(pos + kActivateCap, std::memory_order_release);
        activate_tail.store(pos + 1, std::memory_order_relaxed);
        add_voice(id);
    }
    if (activate_rescan.exchange(false, std::memory_order_acquire)) {
        const uint32_t n = slot_count.load(std::memory_order_acquire);
        for (SoundId id = 0; id < n; id++) {
            if (slot_at(id)->is_playing.load(std::memory_order_relaxed)) {
                add_voice(id);
            }
        }
    }

    for (size_t v = 0; v < active_voices.size();) {
        SoundSlot& snd = *slot_at(active_voices[v]);
        // a ring voice or a player's cursor plays its owner's PCM (a player cursor's ring: two steps up)
        const SoundSlot* srcp = &snd;
        for (SoundId owner; (owner = srcp->owner.load(std::memory_order_acquire)) != kNoSound;) {
            srcp = slot_at(owner);
        }
        const SoundSlot& src = *srcp;
        const sound* pcm =
            snd.is_playing.load(std::memory_order_acquire) ? src.pcm.load(std::memory_order_seq_cst) : nullptr;
        if (!pcm) {
            cut_voice(cut_tail, snd.last);
            snd.is_playing.store(false, std::memory_order_relaxed); // unloaded while playing
            snd.in_active = false;
            active_voices[v] = active_voices.back();
            active_voices.pop_back();
            continue;
        }

        // 16-bit PCM: the sample scale folds into the volume
        const float level = base_volume(snd.category.load(std::memory_order_relaxed), snd.volume) *
                            snd.playback_gain.load(std::memory_order_relaxed) * pcm->normalization_gain;
        const float volume = level * (pcm->pcm16 ? pcm->pcm16_scale : 1.0f);

        const float pan = snd.pan.load(std::memory_order_relaxed);
        const float mono_l = std::sqrt(std::max(0.0f, 1.0f - pan)), mono_r = std::sqrt(std::max(0.0f, pan));
        const int route = snd.route.load(std::memory_order_relaxed); // two-player: one player's channel
        unsigned int frame = snd.current_frame.load(std::memory_order_relaxed);
        const unsigned int from_frame = frame;
        if (frame != snd.mixed_to) {
            cut_voice(cut_tail, snd.last);
        }
        const MixTail before{newest[0], newest[1]};

        const float pitch = snd.pitch.load(std::memory_order_relaxed);
        const unsigned int channels = pcm->channels;

        unsigned long frames_to_process = framesPerBuffer;
        unsigned long output_index = 0;
        bool still_playing = true;
        // Track the position as integer frame + fractional remainder. The
        // fraction must survive across mix() calls, otherwise non-integer
        // pitches degrade toward trunc(pitch) as the buffer size shrinks
        // (at buffer_size=1, pitch 0.9 never advances and 1.5 plays at 1.0).
        double frame_f = static_cast<double>(frame) + snd.frame_frac.load(std::memory_order_relaxed);

        unsigned int end_frame = pcm->frame_count;
        bool decoding = false; // the tail isn't decoded yet: past end_frame is silence for now, not the end
        if (pcm->decode_job) {
            decoding = !pcm->decode_job->done.load(std::memory_order_acquire);
            end_frame = pcm->decode_job->frames_ready.load(std::memory_order_acquire);
        }
        // merge 4917fdc8: positions below the intro's length play the intro; the sound's own frames follow it
        const sound* intro = pcm->intro;
        const unsigned int intro_frames = intro ? intro->frame_count : 0;
        bool waiting = false; // the tail is still decoding: nothing more this callback

        // one segment: data_ptr's frames [0, seg_end) at positions base + [0, seg_end)
        auto run = [&](const auto* data_ptr, unsigned int base, unsigned int seg_end, bool seg_decoding, float volume,
                       bool is_intro) {
            while (frames_to_process > 0 && still_playing) {
                unsigned long src_frame = static_cast<unsigned long>(frame_f - base);
                if (src_frame >= seg_end) {
                    if (is_intro) {
                        return; // on into the sound
                    }
                    if (seg_decoding) {
                        waiting = true;
                        return;
                    }
                    if (snd.loop.load(std::memory_order_relaxed) && seg_end > 0) {
                        frame_f = static_cast<double>(base); // a loop starts after the intro
                        continue;
                    }

                    still_playing = false;
                    return;
                }

                if (pitch == 1.0f && route < 0) {
                    // Z-DON: the common case (hit sounds, effects at their own pitch) as one contiguous run up to the
                    // end: the same samples and sums as the frame-by-frame loop below (frame_f + n is exact)
                    const unsigned long n = std::min<unsigned long>(frames_to_process, seg_end - src_frame);
                    const auto* f = data_ptr + static_cast<size_t>(src_frame) * channels;
                    float* o = out + output_index * 2;
                    for (unsigned long i = 0; i < n; i++) {
                        float left, right;
                        pan_frame(f + i * channels, channels, pan, mono_l, mono_r, left, right);
                        o[i * 2] += left * volume;
                        o[i * 2 + 1] += right * volume;
                    }
                    frame_f += static_cast<double>(n);
                    output_index += n;
                    frames_to_process -= n;
                    continue;
                }

                unsigned long dst_index = output_index * 2;
                float left, right;
                float between[2];
                if (pitch != 1.0f) {
                    frame_at(data_ptr, channels, seg_end, frame_f - base, between);
                } else {
                    for (unsigned int k = 0; k < std::min(channels, 2u); k++) {
                        between[k] = static_cast<float>(data_ptr[src_frame * channels + k]);
                    }
                }
                if (route >= 0) {
                    // Preserve both source channels when folding a stereo effect
                    // into its player's channel; do not drop half of the recording.
                    const float mono = channels == 1 ? between[0] : 0.5f * (between[0] + between[1]);
                    left = route == 0 ? mono : 0.0f;
                    right = route == 1 ? mono : 0.0f;
                } else {
                    pan_frame(between, channels, pan, mono_l, mono_r, left, right);
                }

                out[dst_index] += left * volume;
                out[dst_index + 1] += right * volume;

                frame_f += pitch;
                output_index++;
                frames_to_process--;
            }
        };
        if (intro && frame_f < static_cast<double>(intro_frames)) {
            const float intro_volume = level * (intro->pcm16 ? intro->pcm16_scale : 1.0f);
            if (intro->pcm16) {
                run(intro->pcm16, 0, intro_frames, false, intro_volume, true);
            } else {
                run(intro->data, 0, intro_frames, false, intro_volume, true);
            }
        }
        if (!waiting && still_playing && frames_to_process > 0) {
            if (pcm->pcm16) {
                run(pcm->pcm16, intro_frames, end_frame, decoding, volume, false);
            } else {
                run(pcm->data, intro_frames, end_frame, decoding, volume, false);
            }
        }
        frame = static_cast<unsigned int>(frame_f);

        snd.last = {newest[0] - before.left, newest[1] - before.right};
        snd.mixed_to = frame;

        // a store_sound/unload that replaced the PCM meanwhile, or a new hit, has reset the position already
        bool restarted = false;
        if (src.pcm.load(std::memory_order_relaxed) == pcm) {
            unsigned int expected = from_frame;
            restarted = !snd.current_frame.compare_exchange_strong(expected, frame, std::memory_order_relaxed);
            if (!restarted) {
                snd.frame_frac.store(static_cast<float>(frame_f - static_cast<double>(frame)),
                                     std::memory_order_relaxed);
            }
        }
        if (!still_playing && !restarted) {
            snd.last = {};
            snd.is_playing.store(false, std::memory_order_release);
            snd.in_active = false;
            active_voices[v] = active_voices.back();
            active_voices.pop_back();
            continue;
        }
        v++;
    }
}

// Mixer side of a stream's seek: drop what the ring holds from before it.
static void apply_stream_flush(music& mus) {
    const uint32_t rgen = mus.ring_gen.load(std::memory_order_acquire);
    if (rgen == mus.mixer_gen) {
        return;
    }
    const unsigned long long fp = mus.flush_pos.load(std::memory_order_acquire);
    if (mus.read_pos.load(std::memory_order_relaxed) < fp) {
        mus.read_pos.store(fp, std::memory_order_release);
    }
    mus.mixer_gen = rgen;
    mus.current_frame.store(mus.cmd_out_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
}

void AudioEngine::mix_streams(float* out, unsigned int framesPerBuffer) {
    const StreamList* list = mixer_streams.load(std::memory_order_seq_cst);
    if (!list) {
        return;
    }
    const float* newest = out + static_cast<size_t>(framesPerBuffer - 1) * 2;
    for (music* mp : list->streams) {
        music& mus = *mp;
        const uint32_t gen = mus.cmd_gen.load(std::memory_order_acquire);
        const unsigned int channels = static_cast<unsigned int>(mus.file_info.channels);

        if (mus.pcm_data) {
            // fully decoded: read in place; a seek/stop/play takes effect here
            if (gen != mus.mixer_gen) {
                mus.mixer_gen = gen;
                mus.current_frame.store(mus.cmd_out_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
                cut_voice(cut_tail, mus.last);
            }
            if (!mus.is_playing.load(std::memory_order_acquire)) {
                cut_voice(cut_tail, mus.last);
                continue;
            }
            const float volume =
                base_volume(mus.category.load(std::memory_order_relaxed), mus.volume) * mus.normalization_gain;
            const float pan = mus.pan.load(std::memory_order_relaxed);
            const float mono_l = std::sqrt(std::max(0.0f, 1.0f - pan)), mono_r = std::sqrt(std::max(0.0f, pan));
            const unsigned long long total =
                static_cast<unsigned long long>(std::max<sf_count_t>(mus.pcm_total_frames, 0));
            unsigned long long pos = mus.current_frame.load(std::memory_order_relaxed);
            unsigned long frames_to_process = framesPerBuffer;
            unsigned long output_index = 0;
            const MixTail before{newest[0], newest[1]};
            while (frames_to_process > 0) {
                if (pos >= total) {
                    if (mus.loop && total > 0) {
                        pos = 0;
                        continue;
                    }
                    mus.is_playing.store(false, std::memory_order_release);
                    break;
                }
                const unsigned long n =
                    static_cast<unsigned long>(std::min<unsigned long long>(frames_to_process, total - pos));
                for (unsigned long i = 0; i < n; i++) {
                    float left, right;
                    pan_frame(mus.pcm_data + (pos + i) * channels, channels, pan, mono_l, mono_r, left, right);
                    out[(output_index + i) * 2] += left * volume;
                    out[(output_index + i) * 2 + 1] += right * volume;
                }
                pos += n;
                output_index += n;
                frames_to_process -= n;
            }
            mus.last = {newest[0] - before.left, newest[1] - before.right};
            mus.current_frame.store(pos, std::memory_order_relaxed);
            continue;
        }

        apply_stream_flush(mus);
        if (gen != mus.ring_gen.load(std::memory_order_acquire)) {
            cut_voice(cut_tail, mus.last);
            continue; // a seek/stop the decoder hasn't carried out yet: hold the position, play nothing
        }
        if (!mus.is_playing.load(std::memory_order_acquire)) {
            cut_voice(cut_tail, mus.last);
            continue;
        }

        const MixTail before{newest[0], newest[1]};
        const float volume =
            base_volume(mus.category.load(std::memory_order_relaxed), mus.volume) * mus.normalization_gain;
        const float pan = mus.pan.load(std::memory_order_relaxed);
        const float mono_l = std::sqrt(std::max(0.0f, 1.0f - pan)), mono_r = std::sqrt(std::max(0.0f, pan));
        const unsigned long long rp = mus.read_pos.load(std::memory_order_relaxed);
        const unsigned long long avail = mus.write_pos.load(std::memory_order_acquire) - rp;
        const unsigned long n = static_cast<unsigned long>(std::min<unsigned long long>(framesPerBuffer, avail));
        // Z-DON: at most two contiguous runs of the ring (no modulo per frame)
        for (unsigned long done = 0; done < n;) {
            const unsigned long long at = (rp + done) % mus.ring_frames;
            const unsigned long run =
                static_cast<unsigned long>(std::min<unsigned long long>(n - done, mus.ring_frames - at));
            const float* src = mus.ring.get() + at * channels;
            float* o = out + static_cast<size_t>(done) * 2;
            for (unsigned long i = 0; i < run; i++) {
                float left, right;
                pan_frame(src + i * channels, channels, pan, mono_l, mono_r, left, right);
                o[i * 2] += left * volume;
                o[i * 2 + 1] += right * volume;
            }
            done += run;
        }
        mus.last = {newest[0] - before.left, newest[1] - before.right};
        mus.read_pos.store(rp + n, std::memory_order_release);
        mus.current_frame.fetch_add(n, std::memory_order_relaxed);

        if (n < framesPerBuffer) {
            if (mus.eof.load(std::memory_order_acquire) && mus.write_pos.load(std::memory_order_acquire) == rp + n &&
                mus.cmd_gen.load(std::memory_order_acquire) == gen) {
                mus.is_playing.store(false, std::memory_order_release); // the end of the file
            } else {
                audio_dev::record_stream_underrun(); // the decoder fell behind: silence, position held
            }
        }
    }
}

void AudioEngine::sdl_audio_callback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                     int /*total_amount*/) {
    AudioEngine* engine = static_cast<AudioEngine*>(userdata);
    if (!engine || additional_amount <= 0) {
        return;
    }

    const int bytes_per_frame = static_cast<int>(sizeof(float)) * 2; // f32 stereo, matches the spec we opened with
    unsigned int frames = static_cast<unsigned int>(additional_amount) / bytes_per_frame;
    if (frames == 0) {
        return;
    }

    size_t needed_floats = static_cast<size_t>(frames) * 2;
    if (engine->sdl_scratch_buffer.size() < needed_floats) {
        engine->sdl_scratch_buffer.resize(needed_floats);
    }

    mix(engine->sdl_scratch_buffer.data(), frames, engine);

    SDL_PutAudioStreamData(stream, engine->sdl_scratch_buffer.data(), static_cast<int>(needed_floats * sizeof(float)));
}

#if defined(YATAIDON_HAS_RTAUDIO)
int AudioEngine::rt_audio_callback(void* outputBuffer, void* /*inputBuffer*/, unsigned int framesPerBuffer,
                                   double /*streamTime*/, unsigned int status, void* userData) {
    AudioEngine* engine = static_cast<AudioEngine*>(userData);
    if (status & RTAUDIO_OUTPUT_UNDERFLOW) {
        audio_dev::record_underflow();
    }
    float* out = static_cast<float*>(outputBuffer);
    const unsigned int total_channels = engine->rt_total_channels;
    std::memset(out, 0, static_cast<size_t>(framesPerBuffer) * total_channels * sizeof(float));

    if (total_channels == 2 && engine->channel_offsets.size() == 1 && engine->channel_offsets[0] == 0) {
        mix(out, framesPerBuffer, engine);
        return 0;
    }

    size_t needed_floats = static_cast<size_t>(framesPerBuffer) * 2;
    if (engine->sdl_scratch_buffer.size() < needed_floats) {
        engine->sdl_scratch_buffer.resize(needed_floats);
    }
    mix(engine->sdl_scratch_buffer.data(), framesPerBuffer, engine);

    for (unsigned int f = 0; f < framesPerBuffer; f++) {
        const float l = engine->sdl_scratch_buffer[f * 2];
        const float r = engine->sdl_scratch_buffer[f * 2 + 1];
        for (int offset : engine->channel_offsets) {
            out[f * total_channels + offset] = l;
            out[f * total_channels + offset + 1] = r;
        }
    }
    return 0;
}
#endif

#if defined(YATAIDON_HAS_RTAUDIO)
bool AudioEngine::init_rtaudio_device(RtAudio::Api api, const char* label) {
    rt_audio = new RtAudio(api, rtaudio_error_log);

    if (rt_audio->getDeviceCount() == 0) {
        spdlog::error("No audio devices found for RtAudio backend: {}", label);
        delete rt_audio;
        rt_audio = nullptr;
        return false;
    }

    std::erase_if(channel_offsets, [](int off) { return off < 0; });
    std::ranges::sort(channel_offsets);
    channel_offsets.erase(std::ranges::unique(channel_offsets).begin(), channel_offsets.end());
    if (channel_offsets.empty()) {
        channel_offsets.push_back(0);
    }

    int max_offset = 0;
    for (int off : channel_offsets) {
        max_offset = std::max(max_offset, off);
    }
    rt_total_channels = static_cast<unsigned int>(max_offset) + 2;

    RtAudio::StreamParameters params;
    params.deviceId = rt_audio->getDefaultOutputDevice();
    params.nChannels = rt_total_channels;
    params.firstChannel = 0;

    if (!device_name.empty()) {
        bool found = false;
        for (unsigned int id : rt_audio->getDeviceIds()) {
            RtAudio::DeviceInfo info = rt_audio->getDeviceInfo(id);
            if (info.outputChannels > 0 && info.name == device_name) {
                params.deviceId = id;
                found = true;
                break;
            }
        }
        if (!found) {
            spdlog::warn("Requested audio device '{}' not found; using default", device_name);
        }
    }

    unsigned int bufferFrames = static_cast<unsigned int>(buffer_size);

    RtAudio::StreamOptions options;
    options.flags = RTAUDIO_MINIMIZE_LATENCY | RTAUDIO_SCHEDULE_REALTIME;
    options.priority = 99;

    RtAudioErrorType err =
        rt_audio->openStream(&params, nullptr, RTAUDIO_FLOAT32, static_cast<unsigned int>(target_sample_rate),
                             &bufferFrames, &AudioEngine::rt_audio_callback, this, &options);
    if (err != RTAUDIO_NO_ERROR) {
        spdlog::error("Failed to open {} stream: {}", label, rt_audio->getErrorText());
        delete rt_audio;
        rt_audio = nullptr;
        return false;
    }

    err = rt_audio->startStream();
    if (err != RTAUDIO_NO_ERROR) {
        spdlog::error("Failed to start {} stream: {}", label, rt_audio->getErrorText());
        rt_audio->closeStream();
        delete rt_audio;
        rt_audio = nullptr;
        return false;
    }

    is_ready = true;

    auto dev_info = rt_audio->getDeviceInfo(params.deviceId);
    spdlog::info("Audio Device initialized successfully");
    spdlog::info("    > Backend:       RtAudio | {}", label);
    spdlog::info("    > Device:        {}", dev_info.name);
    spdlog::info("    > Format:        Float32");
    std::string offsets_str;
    for (int off : channel_offsets) {
        offsets_str += (offsets_str.empty() ? "" : ", ") + std::to_string(off);
    }
    spdlog::info("    > Channels:      {} total, stereo duplicated at offsets [{}]", rt_total_channels, offsets_str);
    spdlog::info("    > Sample rate:   {} Hz", rt_audio->getStreamSampleRate());
    spdlog::info("    > Buffer size:   {} frames (actual)", bufferFrames);
    return true;
}
#endif

void AudioEngine::set_suspended(bool suspended) {
    if (!sdl_stream) {
        return;
    }
    if (suspended) {
        SDL_PauseAudioStreamDevice(sdl_stream);
    } else {
        SDL_ResumeAudioStreamDevice(sdl_stream);
    }
}

bool AudioEngine::init_sdl3_device() {
#ifdef YATAIDON_PLATFORM_IOS
    ios_request_audio_buffer();
#endif
    SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);

    char frames_str[16];
    std::snprintf(frames_str, sizeof(frames_str), "%lu", buffer_size);
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, frames_str);

    if (!sdl_audio_subsystem_initialized) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            spdlog::error("Failed to init SDL audio subsystem: {}", SDL_GetError());
            return false;
        }
        sdl_audio_subsystem_initialized = true;
    }

    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_F32;
    spec.channels = 2;
    spec.freq = static_cast<int>(target_sample_rate);

    auto quit_sdl_audio_subsystem = [this] {
        if (sdl_audio_subsystem_initialized) {
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            sdl_audio_subsystem_initialized = false;
        }
    };

    SDL_AudioDeviceID device_id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    if (!device_name.empty()) {
        int count = 0;
        SDL_AudioDeviceID* devices = SDL_GetAudioPlaybackDevices(&count);
        if (devices) {
            for (int i = 0; i < count; i++) {
                const char* name = SDL_GetAudioDeviceName(devices[i]);
                if (name && device_name == name) {
                    device_id = devices[i];
                    break;
                }
            }
            SDL_free(devices);
        }
        if (device_id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) {
            spdlog::warn("Requested audio device '{}' not found; using default", device_name);
        }
    }

    sdl_stream = SDL_OpenAudioDeviceStream(device_id, &spec, AudioEngine::sdl_audio_callback, this);
    if (!sdl_stream) {
        spdlog::error("Failed to open SDL audio device stream: {}", SDL_GetError());
        quit_sdl_audio_subsystem();
        return false;
    }

    if (!SDL_ResumeAudioStreamDevice(sdl_stream)) {
        spdlog::error("Failed to start SDL audio stream: {}", SDL_GetError());
        SDL_DestroyAudioStream(sdl_stream);
        sdl_stream = nullptr;
        quit_sdl_audio_subsystem();
        return false;
    }

    is_ready = true;

    SDL_AudioSpec actual_spec{};
    int actual_frames = 0;
    SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(sdl_stream), &actual_spec, &actual_frames);

    spdlog::info("Audio Device initialized successfully");
    spdlog::info("    > Backend:       SDL | {}", SDL_GetCurrentAudioDriver());
    spdlog::info("    > Format:        Float32");
    spdlog::info("    > Channels:      {} (requested 2)", actual_spec.channels);
    spdlog::info("    > Sample rate:   {} Hz (requested {} Hz)", actual_spec.freq,
                 static_cast<int>(target_sample_rate));
    spdlog::info("    > Buffer size:   {} frames (device-reported)", actual_frames);
    return true;
}

bool AudioEngine::init_audio_device(const fs::path& sounds_path, const AudioConfig& audio_config,
                                    const VolumeConfig& volume_presets) {
    if (is_ready) {
        close_audio_device();
    }

    this->sounds_path = sounds_path;
    this->target_sample_rate = audio_config.sample_rate <= 0 ? 44100.0 : audio_config.sample_rate;
    this->buffer_size = audio_config.buffer_size;
    this->device_name = audio_config.device;
    this->channel_offsets = audio_config.asio_channel.empty() ? std::vector<int>{0} : audio_config.asio_channel;
    set_volume_presets(volume_presets);

    loudness_scanner = std::make_unique<song_loudness::Scanner>("cache/loudness");

    this->is_ready = false;
    open_device_type = audio_config.device_type;
    stall_since.store(0);
    stall_logged.store(false);
    device_opens.fetch_add(1);
    // Dev hook: YATAIDON_TEST=1 (automated test runs) plays everything at 1% volume
    this->master_volume = zdon_test_mode() ? 0.01f : 1.0f;
    if (zdon_test_mode()) {
        spdlog::info("Test run (YATAIDON_TEST=1): master volume {:.0f}%", master_volume.load() * 100.0f);
    }
    // the backends' callbacks reuse this for multi-channel / SDL output: no allocation there
    sdl_scratch_buffer.resize(std::max<size_t>(sdl_scratch_buffer.size(), 16384));
    start_decoder();
    try {
        const PlatformMixCallback mix_callback = [](float* out, unsigned int frames, void* context) {
            mix(out, frames, static_cast<AudioEngine*>(context));
        };
        platform_audio = platform_open_audio(mix_callback, this, target_sample_rate, buffer_size);
        if (platform_audio) {
            is_ready = true;
            return true;
        }
        bool ok = false;
        bool chosen = false;
#if defined(YATAIDON_HAS_RTAUDIO)
        if (const auto* backend = find_rtaudio_backend(audio_config.device_type)) {
            ok = init_rtaudio_device(backend->api, backend->name);
            chosen = true;
        }
#endif
#ifdef _WIN32
        if (!chosen) {
            switch (audio_config.device_type) {
            case 9:
                ok = win32_init_portaudio_wdmks(target_sample_rate, buffer_size, device_name, mix_callback, this);
                chosen = true;
                break;
            case 10:
                ok = win32_init_portaudio_mme(target_sample_rate, buffer_size, device_name, mix_callback, this);
                chosen = true;
                break;
            default:
                break;
            }
        }
#endif
        if (!chosen) {
            ok = init_sdl3_device();
        }
        if (ok) {
            audio_dev::start(target_sample_rate);
            if (!audio_dev::selftest_spec().empty()) {
                run_selftest(audio_dev::selftest_spec());
            }
        }
        return ok;
    } catch (const std::exception& e) {
        spdlog::error("Failed to initialize audio device: {}", e.what());
        return false;
    }
}

void AudioEngine::close_audio_device() {
    drop_batch(nullptr); // Z-DON: predecoded sounds of the old skin
    drop_ahead_sounds();
    loudness_scanner.reset();
    audio_dev::stop();
    drop_resident_sounds(); // a skin change or reload: the next skin's files may differ

    if (!is_ready) {
        return;
    }
    try {
        platform_close_audio(platform_audio);
        platform_audio = nullptr;
        unload_all_sounds();
        unload_all_music();

        if (sdl_stream) {
            SDL_DestroyAudioStream(sdl_stream); // also closes the underlying device
            sdl_stream = nullptr;
        }
        if (sdl_audio_subsystem_initialized) {
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            sdl_audio_subsystem_initialized = false;
        }
#if defined(YATAIDON_HAS_RTAUDIO)
        if (rt_audio != nullptr) {
            if (rt_audio->isStreamRunning()) {
                rt_audio->stopStream();
            }
            if (rt_audio->isStreamOpen()) {
                rt_audio->closeStream();
            }
            delete rt_audio;
            rt_audio = nullptr;
        }
#endif
#ifdef _WIN32
        win32_close_portaudio();
#endif
        is_ready = false;

        spdlog::info("Audio device closed");
    } catch (const std::exception& e) {
        spdlog::error("Error closing audio device: {}", e.what());
    }
    // no callback runs any more: free what is still waiting for one to finish
    stop_decoder();
    reclaim(true);
}

bool AudioEngine::is_audio_device_ready() const {
    return is_ready;
}

std::string AudioEngine::path_to_string(const fs::path& path) const {
#ifdef _WIN32
    return win32_path_to_string(path);
#else
    return path.string();
#endif
}

// A decoded buffer handed over as raw float PCM, resampled to the device rate
// if it does not already match. Returns null on failure; frames and rate are
// updated in place.
static float* adopt_decoded_pcm(std::vector<float>& samples, int channels, unsigned int& frames, unsigned int& rate,
                                double target_rate, int converter = SRC_SINC_FASTEST) {
    if (rate == target_rate) {
        float* data = new float[samples.size()];
        std::memcpy(data, samples.data(), samples.size() * sizeof(float));
        return data;
    }

    double ratio = target_rate / rate;
    long out_frames = static_cast<long>(frames * ratio) + 1;
    float* resampled = new float[static_cast<size_t>(out_frames) * channels];
    SRC_DATA sd{};
    sd.data_in = samples.data();
    sd.input_frames = frames;
    sd.data_out = resampled;
    sd.output_frames = out_frames;
    sd.src_ratio = ratio;
    sd.end_of_input = 1;
    int err = src_simple(&sd, converter, channels);
    if (err) {
        delete[] resampled;
        spdlog::error("Resampling a decoded stream failed: {}", src_strerror(err));
        return nullptr;
    }
    frames = static_cast<unsigned int>(sd.output_frames_gen);
    rate = static_cast<unsigned int>(target_rate);
    return resampled;
}

// ---- deferred reclamation ----
// mix() bumps mix_epoch on entry and exit (odd = inside). Whatever a callback can reach is unlinked
// first (a seq_cst exchange) and then retired with the epoch seen afterwards: a callback that was
// already running may still hold it, one that starts later can't, so it is freed once the epoch
// shows that running callback has left.
void AudioEngine::retire(std::function<void()> free) {
    const uint64_t e = mix_epoch.load(std::memory_order_seq_cst);
    {
        std::scoped_lock g(retire_lock);
        retired.push_back(Retired{(e & 1) ? e + 1 : e, std::move(free)});
    }
    reclaim();
}

void AudioEngine::reclaim(bool force) {
    std::vector<std::function<void()>> ready;
    {
        std::scoped_lock g(retire_lock);
        if (retired.empty()) {
            return;
        }
        const uint64_t now = mix_epoch.load(std::memory_order_seq_cst);
        for (size_t i = 0; i < retired.size();) {
            if (force || now >= retired[i].safe_epoch) {
                ready.push_back(std::move(retired[i].free));
                retired[i] = std::move(retired.back());
                retired.pop_back();
            } else {
                i++;
            }
        }
    }
    if (ready.empty()) {
        return;
    }
    // the main-thread readers of a slot's PCM hold names_lock (shared): wait out any that may
    // have loaded the pointer before it was unlinked
    {
        std::unique_lock<std::shared_mutex> grace(names_lock);
    }
    for (auto& f : ready) {
        f();
    }
}

SoundId AudioEngine::find_sound(const std::string& name) const {
    std::shared_lock<std::shared_mutex> g(names_lock);
    auto it = sound_ids.find(name);
    return it == sound_ids.end() ? kNoSound : it->second;
}

SoundId AudioEngine::sound_id(const std::string& name) {
    {
        std::shared_lock<std::shared_mutex> g(names_lock);
        auto it = sound_ids.find(name);
        if (it != sound_ids.end()) {
            return it->second;
        }
    }
    std::unique_lock<std::shared_mutex> g(names_lock);
    auto it = sound_ids.find(name);
    if (it != sound_ids.end()) {
        return it->second;
    }
    const SoundId id = alloc_slot_locked();
    if (id == kNoSound) {
        static std::once_flag warned;
        std::call_once(warned, [] { spdlog::error("Too many sound names; further ones are ignored"); });
        return kNoSound;
    }
    slot_at(id)->name_kind = is_bgm_sound(name) ? 1 : name.ends_with("_1p") ? 2 : name.ends_with("_2p") ? 3 : 0;
    sound_ids.emplace(name, id);
    return id;
}

SoundId AudioEngine::alloc_slot_locked() {
    const uint32_t id = slot_count.load(std::memory_order_relaxed);
    if (id >= kSlotChunk * kMaxSlotChunks) {
        return kNoSound;
    }
    if (id % kSlotChunk == 0) {
        slot_chunks[id / kSlotChunk].store(new SoundSlot[kSlotChunk], std::memory_order_release);
    }
    slot_count.store(id + 1, std::memory_order_release);
    return id;
}

// ZDON_HIT_POLYPHONY: voices per polyphonic sound (the arcade mixes up to 24 at once)
static uint32_t hit_polyphony() {
    static const uint32_t n = [] {
        const char* v = std::getenv("ZDON_HIT_POLYPHONY");
        const int want = v && *v ? std::atoi(v) : 6;
        return static_cast<uint32_t>(std::clamp(want, 1, 24));
    }();
    return n;
}

void AudioEngine::make_polyphonic(SoundId id) {
    const uint32_t n = hit_polyphony();
    if (id == kNoSound || n <= 1) {
        return;
    }
    std::unique_lock<std::shared_mutex> g(names_lock);
    SoundSlot& s = *slot_at(id);
    if (s.voices.load(std::memory_order_relaxed) != 0 || s.owner.load(std::memory_order_relaxed) != kNoSound) {
        return;
    }
    if (slot_count.load(std::memory_order_relaxed) + n > kSlotChunk * kMaxSlotChunks) {
        return;
    }
    const SoundId base = alloc_slot_locked();
    slot_at(base)->owner.store(id, std::memory_order_relaxed);
    for (uint32_t k = 1; k < n; k++) {
        slot_at(alloc_slot_locked())->owner.store(id, std::memory_order_relaxed); // consecutive ids
    }
    s.voice_base = base;
    s.is_playing.store(false, std::memory_order_relaxed); // from now on its voices play
    s.voices.store(n, std::memory_order_release);
    spdlog::debug("Sound {}: {} voices", id, n);
}

// Runs fn(slot, pcm) for a loaded sound, holding names_lock (shared) so the PCM stays alive;
// false if there is no such sound.
template<class Fn>
bool AudioEngine::with_sound(const std::string& name, Fn&& fn, bool load) const {
    if (load) {
        load_lazy_sound(name);
    }
    std::shared_lock<std::shared_mutex> g(names_lock);
    auto it = sound_ids.find(name);
    if (it == sound_ids.end()) {
        return false;
    }
    SoundSlot& s = *slot_at(it->second);
    sound* pcm = s.pcm.load(std::memory_order_acquire);
    if (!pcm) {
        return false;
    }
    fn(s, *pcm);
    return true;
}

// merge 4917fdc8: the intro load_sound decoded for the sound it is storing (store_sound attaches it)
static thread_local sound* tl_loop_intro = nullptr;
static thread_local const std::string* tl_loop_intro_name = nullptr;

void AudioEngine::store_sound(const std::string& name, const sound& snd) {
    const SoundId id = sound_id(name);
    if (id == kNoSound) {
        sound lost = snd;
        lost.intro = nullptr;
        free_sound(lost);
        return;
    }
    sound* pcm = new sound(snd);
    pcm->intro = nullptr;
    compact_sound(*pcm);
    if (tl_loop_intro && tl_loop_intro_name && *tl_loop_intro_name == name) {
        if (tl_loop_intro->channels == pcm->channels) {
            pcm->intro = std::exchange(tl_loop_intro, nullptr);
            pcm->loop = true;
            spdlog::debug("Sound {}: {} intro frames before its loop", name, pcm->intro->frame_count);
        } else {
            spdlog::warn("Sound {} and its _start differ in channel count; playing the loop alone", name);
        }
    }
    publish_sound(name, id, pcm);
}

// Installs pcm as name's sound, its playback part seeding the slot (as a fresh load would), and
// retires the PCM it replaces unless that one is resident.
void AudioEngine::publish_sound(const std::string& name, SoundId id, sound* pcm) {
    SoundSlot& s = *slot_at(id);
    for_each_voice(s, [](SoundSlot& v) { v.is_playing.store(false, std::memory_order_relaxed); });
    s.current_frame.store(pcm->current_frame, std::memory_order_relaxed);
    s.frame_frac.store(pcm->frame_frac, std::memory_order_relaxed);
    s.loop.store(pcm->loop || is_bgm_sound(name), std::memory_order_relaxed);
    s.volume.store(pcm->volume, std::memory_order_relaxed);
    s.category.store(0, std::memory_order_relaxed);
    s.playback_gain.store(pcm->playback_gain, std::memory_order_relaxed);
    s.pan.store(pcm->pan, std::memory_order_relaxed);
    s.pitch.store(pcm->pitch, std::memory_order_relaxed);
    sound* old = nullptr;
    {
        std::scoped_lock g(resident_lock); // the exchange and the residency check, as one
        old = s.pcm.exchange(pcm, std::memory_order_seq_cst);
        if (old == pcm || is_resident_locked(name, old)) {
            old = nullptr;
        }
    }
    retire_sound(old);
}

void AudioEngine::retire_sound(sound* old) {
    if (old) {
        retire([old] {
            free_sound(*old);
            delete old;
        });
    }
}

bool AudioEngine::is_resident_locked(const std::string& name, const sound* pcm) const {
    auto it = resident.find(name);
    return pcm && it != resident.end() && it->second.pcm == pcm;
}

// ZDON_RESIDENT_SOUND_MB: PCM kept resident across screens (0 = none)
static size_t resident_cap_bytes() {
    static const size_t cap = [] {
        const char* v = std::getenv("ZDON_RESIDENT_SOUND_MB");
        const long mb = v && *v ? std::max(0L, std::atol(v)) : 64L;
        return static_cast<size_t>(mb) << 20;
    }();
    return cap;
}

std::string AudioEngine::load_resident_sound(const fs::path& file_path, const std::string& name, bool* reused) {
    if (reused) {
        *reused = false;
    }
    if (resident_cap_bytes() == 0) {
        return load_sound(file_path, name);
    }
    const std::string key = path_to_string(file_path.lexically_normal());
    const SoundId id = sound_id(name);
    if (id == kNoSound) {
        return "";
    }
    sound* keep = nullptr;
    sound* drop = nullptr;
    {
        std::scoped_lock g(resident_lock);
        auto it = resident.find(name);
        if (it != resident.end()) {
            if (it->second.path == key) {
                keep = it->second.pcm;
            } else {
                // another file now (another neiro): forget it; if it is installed, the slot owns it again
                if (slot_at(id)->pcm.load(std::memory_order_acquire) != it->second.pcm) {
                    drop = it->second.pcm;
                }
                resident_bytes -= it->second.bytes;
                resident.erase(it);
            }
        }
    }
    retire_sound(drop);
    if (keep) {
        publish_sound(name, id, keep);
        if (reused) {
            *reused = true;
        }
        spdlog::debug("Resident sound reused: {}", name);
        return name;
    }

    std::string loaded = load_sound(file_path, name);
    if (loaded.empty()) {
        return loaded;
    }
    std::scoped_lock g(resident_lock);
    sound* pcm = slot_at(id)->pcm.load(std::memory_order_acquire);
    if (!pcm || resident.contains(name)) {
        return loaded;
    }
    const size_t bytes = pcm_bytes(*pcm);
    if (resident_bytes + bytes > resident_cap_bytes()) {
        spdlog::info("Resident sounds: {} not kept, the {} MB cap is reached", name, resident_cap_bytes() >> 20);
        return loaded;
    }
    resident.emplace(name, ResidentSound{key, pcm, bytes});
    resident_bytes += bytes;
    spdlog::debug("Resident sound kept: {} ({} KB; {} sounds, {:.1f} MB resident)", name, bytes >> 10, resident.size(),
                  resident_bytes / 1048576.0);
    return loaded;
}

void AudioEngine::drop_resident_sounds() {
    std::vector<sound*> drop;
    {
        std::scoped_lock g(resident_lock);
        for (auto& [name, r] : resident) {
            const SoundId id = find_sound(name);
            SoundSlot* s = id == kNoSound ? nullptr : slot_at(id);
            // still installed: the slot owns it again and frees it on unload
            if (!s || s->pcm.load(std::memory_order_acquire) != r.pcm) {
                drop.push_back(r.pcm);
            }
        }
        if (!resident.empty()) {
            spdlog::info("Resident sounds dropped: {} ({:.1f} MB)", resident.size(), resident_bytes / 1048576.0);
        }
        resident.clear();
        resident_bytes = 0;
    }
    for (sound* pcm : drop) {
        retire_sound(pcm);
    }
}

void AudioEngine::free_sound(sound& snd) {
    if (sound* intro = std::exchange(snd.intro, nullptr)) {
        free_sound(*intro);
        delete intro;
    }
    if (!stop_decode_job(snd)) {
        delete[] snd.data;
        delete[] snd.pcm16;
    }
    snd.data = nullptr;
    snd.pcm16 = nullptr;
    if (snd.resampler) {
        src_delete(snd.resampler);
        snd.resampler = nullptr;
    }
    delete[] snd.resample_buffer;
    snd.resample_buffer = nullptr;
}

bool AudioEngine::stop_decode_job(sound& snd) {
    if (!snd.decode_job) {
        return false;
    }
    std::shared_ptr<SoundDecodeJob> job = std::move(snd.decode_job);
    std::scoped_lock lock(job->state);
    job->cancel.store(true, std::memory_order_relaxed);
    if (job->decoder_exited) {
        return false; // nothing writes into the buffer any more: the caller frees it
    }
    job->orphaned = snd.data; // the decoder frees it when it stops (after its current chunk)
    job->orphaned16 = snd.pcm16;
    return true;
}

// Z-DON: a long sound (a screen's bgm: Nijiiro's song select bgm.ogg took ~210 ms warm, ~450 ms
// from a cold disk to decode whole) decodes its first seconds here and the rest on a background
// thread, into the same buffer; it can start playing at once.
struct ProgressiveHead {
    struct Decoder {
        SNDFILE* file = nullptr;
        SRC_STATE* src = nullptr;
        float* out = nullptr;
        int16_t* out16 = nullptr; // instead of out (pcm16_enabled): written through `scratch`
        std::vector<float> scratch;
        size_t capacity = 0;
        size_t written = 0;
        unsigned int channels = 0;
        double ratio = 1.0;
        bool eof = false;
        std::vector<float> in;

        // decodes up to frames source frames; false once the whole file is in
        bool step(sf_count_t frames) {
            if (eof) {
                return false;
            }
            if (!src) {
                const sf_count_t room = static_cast<sf_count_t>(capacity - written);
                const sf_count_t want = std::min(frames, room);
                if (out16) {
                    scratch.resize(static_cast<size_t>(std::max<sf_count_t>(want, 0)) * channels);
                }
                float* dst = out16 ? scratch.data() : out + written * channels;
                const sf_count_t n = sf_readf_float(file, dst, want);
                const size_t got = static_cast<size_t>(std::max<sf_count_t>(n, 0));
                if (out16) {
                    float_to_pcm16(dst, got * channels, kProgressivePeak, out16 + written * channels);
                }
                written += got;
                eof = n < want || written >= capacity;
                return !eof;
            }
            in.resize(static_cast<size_t>(frames) * channels);
            const sf_count_t n = sf_readf_float(file, in.data(), frames);
            eof = n < frames;
            SRC_DATA d{};
            d.data_in = in.data();
            d.input_frames = static_cast<long>(std::max<sf_count_t>(n, 0));
            d.src_ratio = ratio;
            d.end_of_input = eof ? 1 : 0;
            constexpr long kScratchFrames = 1 << 15;
            if (out16) {
                scratch.resize(static_cast<size_t>(kScratchFrames) * channels);
            }
            do {
                d.data_out = out16 ? scratch.data() : out + written * channels;
                d.output_frames = static_cast<long>(capacity - written);
                if (out16) {
                    d.output_frames = std::min(d.output_frames, kScratchFrames);
                }
                if (d.output_frames <= 0 || src_process(src, &d) != 0) {
                    eof = true;
                    return false;
                }
                if (out16) {
                    float_to_pcm16(scratch.data(), static_cast<size_t>(d.output_frames_gen) * channels,
                                   kProgressivePeak, out16 + written * channels);
                }
                written += static_cast<size_t>(d.output_frames_gen);
                if (d.input_frames_used == 0 && d.output_frames_gen == 0) {
                    break;
                }
                d.data_in += d.input_frames_used * channels;
                d.input_frames -= d.input_frames_used;
                // at the end, keep draining the resampler until it has nothing left
            } while (d.input_frames > 0 || (eof && d.output_frames_gen > 0));
            return !eof;
        }
    };

    std::shared_ptr<Decoder> dec;
    bool more = false;      // the head did not reach the end
    size_t expected = 0;    // frames at the device rate
    unsigned int rate = 0;  // the sound's rate (the device's when resampled)
    bool installed = false; // handed to a sound (which owns dec->out from then on)

    ~ProgressiveHead() {
        if (installed || !dec) {
            return;
        }
        sf_close(dec->file);
        if (dec->src) {
            src_delete(dec->src);
        }
        delete[] dec->out;
        delete[] dec->out16;
    }

    // the first kProgressiveHeadSeconds of file (taken over); null when it cannot be decoded
    static std::shared_ptr<ProgressiveHead> begin(SNDFILE* file, const SF_INFO& info, const fs::path& file_path,
                                                  double target_sample_rate,
                                                  double head_seconds = AudioEngine::kProgressiveHeadSeconds) {
        const unsigned int channels = static_cast<unsigned int>(info.channels);
        const bool resample = static_cast<double>(info.samplerate) != target_sample_rate;
        const double ratio = resample ? target_sample_rate / static_cast<double>(info.samplerate) : 1.0;
        const size_t expected = static_cast<size_t>(static_cast<double>(info.frames) * ratio);
        const size_t capacity = expected + 64; // frames; room for the resampler's rounding

        auto dec = std::make_shared<Decoder>();
        dec->file = file;
        dec->capacity = capacity;
        dec->channels = channels;
        dec->ratio = ratio;
        if (resample) {
            int err = 0;
            dec->src = src_new(SRC_SINC_FASTEST, static_cast<int>(channels), &err);
            if (!dec->src) {
                spdlog::error("Failed to create resampler for {}: {}", file_path.string(), src_strerror(err));
                sf_close(file);
                return nullptr;
            }
        }
        // only the frames_ready part is ever read
        if (pcm16_enabled()) {
            dec->out16 = new int16_t[capacity * channels];
        } else {
            dec->out = new float[capacity * channels];
        }

        auto h = std::make_shared<ProgressiveHead>();
        h->dec = dec;
        h->expected = expected;
        h->rate = resample ? static_cast<unsigned int>(target_sample_rate) : info.samplerate;
        // the first seconds now, so play_sound right after this has something to play
        const auto head = static_cast<sf_count_t>(static_cast<double>(info.samplerate) * head_seconds);
        h->more = dec->step(head);
        return h;
    }
};

// Takes ownership of file.
std::string AudioEngine::load_sound_progressive(SNDFILE* file, const SF_INFO& info, const fs::path& file_path,
                                                const std::string& name, double head_seconds) {
    std::shared_ptr<ProgressiveHead> h =
        ProgressiveHead::begin(file, info, file_path, target_sample_rate, head_seconds);
    if (!h) {
        return "";
    }
    return install_progressive(h, file_path, name);
}

std::string AudioEngine::install_progressive(const std::shared_ptr<ProgressiveHead>& h, const fs::path& file_path,
                                             const std::string& name) {
    using Decoder = ProgressiveHead::Decoder;
    std::shared_ptr<Decoder> dec = h->dec;
    const bool more = h->more;
    h->installed = true;

    auto job = std::make_shared<SoundDecodeJob>();
    job->frames_ready.store(static_cast<unsigned int>(dec->written), std::memory_order_release);

    sound snd{};
    snd.data = dec->out;
    snd.pcm16 = dec->out16;
    snd.pcm16_scale = dec->out16 ? kProgressivePeak / 32767.0f : 0.0f;
    snd.frame_count = static_cast<unsigned int>(more ? h->expected : dec->written);
    snd.sample_rate = h->rate;
    snd.channels = dec->channels;
    snd.decode_job = job;
    snd.normalization_gain = loaded_sound_gain(file_path, name, snd.channels);

    auto finish = [](Decoder& d) {
        sf_close(d.file);
        if (d.src) {
            src_delete(d.src);
        }
    };
    if (!more) {
        job->done.store(true, std::memory_order_release);
        finish(*dec);
        store_sound(name, snd);
        return name;
    }
    store_sound(name, snd);

    spare_thread::run([dec, job, finish, path = file_path.string()] { // no new thread mid-song (spare_thread.h)
        // Z-DON: below the main thread (CPU only: playback may be waiting for these frames, so not background I/O)
        zdon_os::job_priority_background(true);
        const sf_count_t chunk = 1 << 15; // ~0.7 s at 44.1 kHz
        // writes only past frames_ready, which nothing else reads; an unload while this runs
        // leaves the buffer to this thread (SoundDecodeJob::orphaned)
        while (!job->cancel.load(std::memory_order_relaxed)) {
            const bool more = dec->step(chunk);
            job->frames_ready.store(static_cast<unsigned int>(dec->written), std::memory_order_release);
            if (!more) {
                job->done.store(true, std::memory_order_release);
                spdlog::debug("Decoded the rest of {} ({} frames)", path, dec->written);
                break;
            }
        }
        finish(*dec);
        float* orphaned = nullptr;
        int16_t* orphaned16 = nullptr;
        {
            std::scoped_lock lock(job->state);
            job->decoder_exited = true;
            orphaned = job->orphaned;
            orphaned16 = job->orphaned16;
        }
        delete[] orphaned;
        delete[] orphaned16;
    });

    spdlog::debug("Loading sound in the background: {} ({} frames ready of ~{})", name, dec->written, h->expected);
    return name;
}

// Opens an audio file for reading (wide-char path first on Windows); zeroes `info` first. Null on failure.
static SNDFILE* open_sound_file(const fs::path& file_path, SF_INFO& info) {
    std::memset(&info, 0, sizeof(SF_INFO));

    SNDFILE* file = nullptr;
#ifdef _WIN32
    file = sf_wchar_open(file_path.wstring().c_str(), SFM_READ, &info);
#endif

    if (!file) {
#ifdef _WIN32
        std::string path_str = win32_path_to_string(file_path);
#else
        std::string path_str = file_path.string();
#endif
#ifdef YATAIDON_SNDFILE_PCM_ONLY
        const auto ext = file_path.extension().string();
        if (ext == ".wav" || ext == ".aif" || ext == ".aiff")
#endif
            file = sf_open(path_str.c_str(), SFM_READ, &info);
    }
    return file;
}

void AudioEngine::queue_song_loudness(const fs::path& file_path, bool priority) {
    if (loudness_scanner) {
        loudness_scanner->enqueue(file_path, priority);
    }
}

static bool is_song_sound(const std::string& name) {
    return name == "song" || name.starts_with("song_dan_");
}

float AudioEngine::loaded_sound_gain(const fs::path& file_path, const std::string& name, unsigned int channels) {
    if (!is_song_sound(name)) {
        // the drum's cues are -3.5 dB (don) and -4.5 dB (kat) on the arcade; skin_gain is -3 dB
        const float cue = name.starts_with("hitsound_don") ? 0.944f : name.starts_with("hitsound_kat") ? 0.841f : 1.0f;
        return song_loudness::skin_gain() * cue;
    }
    return loaded_song_gain(file_path, channels);
}

float AudioEngine::loaded_song_gain(const fs::path& file_path, unsigned int channels) {
    // measured with a mono file at half on each side; the mixer plays it at 0.707
    const float mono = channels == 1 ? 0.70710678f : 1.0f;
    return mono * (loudness_scanner ? loudness_scanner->gain_for(file_path) : song_loudness::fallback_gain());
}

bool AudioEngine::read_short_sound(SNDFILE* file, const SF_INFO& info, const fs::path& file_path, double target_rate,
                                   sound& snd) {
    const unsigned int channels = static_cast<unsigned int>(info.channels);
    const unsigned int total_frames = static_cast<unsigned int>(info.frames);
    float* data = new float[static_cast<size_t>(info.frames) * channels];

    sf_count_t frames_read = sf_readf_float(file, data, total_frames);
    sf_close(file);

    if (frames_read != total_frames) {
        spdlog::warn("Read {} frames, expected {} for sound: {}", frames_read, total_frames, file_path.string());
    }

    snd.data = data;
    snd.frame_count = frames_read;
    snd.sample_rate = info.samplerate;
    snd.channels = channels;

    if (snd.sample_rate != target_rate) {
        double ratio = target_rate / static_cast<double>(snd.sample_rate);
        long output_frames = static_cast<long>(frames_read * ratio) + 1;
        float* resampled_data = new float[output_frames * channels];

        SRC_DATA src_data;
        src_data.data_in = data;
        src_data.input_frames = frames_read;
        src_data.data_out = resampled_data;
        src_data.output_frames = output_frames;
        src_data.src_ratio = ratio;
        src_data.end_of_input = 1;

        int error = src_simple(&src_data, SRC_SINC_FASTEST, channels);
        if (error) {
            spdlog::error("Failed to resample sound: {} - {}", file_path.string(), src_strerror(error));
            delete[] data;
            delete[] resampled_data;
            snd.data = nullptr;
            return false;
        }

        delete[] data;
        snd.data = resampled_data;
        snd.frame_count = src_data.output_frames_gen;
        snd.sample_rate = target_rate;
    }
    return true;
}

// Z-DON: set while load_lazy_sound loads a sound on its first use (on whatever thread asked for it): any length
// then decodes progressively from a kFirstUseHeadSeconds head, so the caller waits about a millisecond instead of
// the whole clip (a genre voice: 10-12 ms) or the 2 s head of a bgm (8 ms); the rest decodes in the background.
static thread_local bool tl_first_use_load = false;
constexpr double kFirstUseHeadSeconds = 0.25;

// merge 4917fdc8 (upstream 0450546b "add looping audio"): <stem>_start<ext> beside a sound is its intro. The
// sound is loaded with the intro joined in front and loops back to the intro's end; the intro file is not loaded
// as a sound of its own.
static fs::path loop_intro_path(const fs::path& file) {
    return file.parent_path() / (file.stem().string() + "_start" + file.extension().string());
}

static bool is_loop_intro_file(const fs::path& file) {
    const std::string stem = file.stem().string();
    if (!stem.ends_with("_start")) {
        return false;
    }
    std::error_code ec;
    return fs::exists(file.parent_path() / (stem.substr(0, stem.size() - 6) + file.extension().string()), ec);
}

bool AudioEngine::has_loop_intro(const std::string& name) {
    const SoundId id = sound_id(name);
    if (id == kNoSound) {
        return false;
    }
    const sound* pcm = slot_at(id)->pcm.load(std::memory_order_acquire);
    return pcm && pcm->intro;
}

// the intro beside file_path, decoded whole (as stored: compacted), or null
sound* AudioEngine::decode_loop_intro(const fs::path& file_path) {
    const fs::path intro_file = loop_intro_path(file_path);
    std::error_code ec;
    if (!fs::exists(intro_file, ec)) {
        return nullptr;
    }
    if (PreSound ps; take_ahead(intro_file, ps)) { // Z-DON: decoded ahead (predecode_first_uses)
        return new sound(ps.snd);
    }
    SF_INFO info;
    SNDFILE* f = open_sound_file(intro_file, info);
    auto* intro = new sound{};
    if (!f || !read_short_sound(f, info, intro_file, target_sample_rate, *intro)) {
        delete intro;
        return nullptr;
    }
    compact_sound(*intro);
    return intro;
}

std::string AudioEngine::load_sound(const fs::path& file_path, const std::string& name) {
    forget_lazy_sound(name); // Z-DON: loaded now (or replaced by another file)
    // merge 4917fdc8: an intro beside it is decoded first and attached when the sound is stored (store_sound);
    // the sound itself loads as any other (progressively, predecoded)
    struct IntroScope {
        AudioEngine& engine;
        IntroScope(AudioEngine& e, const fs::path& file, const std::string& name, bool song) : engine(e) {
            tl_loop_intro = song ? nullptr : e.decode_loop_intro(file);
            tl_loop_intro_name = &name;
        }
        ~IntroScope() {
            if (sound* unused = std::exchange(tl_loop_intro, nullptr)) {
                engine.free_sound(*unused);
                delete unused;
            }
            tl_loop_intro_name = nullptr;
        }
        IntroScope(const IntroScope&) = delete;
        IntroScope& operator=(const IntroScope&) = delete;
    } intro_scope(*this, file_path, name, is_song_sound(name));
    try {
        // Z-DON keeps decoded sounds across screens with resident sounds and predecode, not upstream's
        // decoded-sound asset cache
        auto install_sound = [&](const sound& snd) { store_sound(name, snd); };
        if (is_song_sound(name)) {
            queue_song_loudness(file_path, true);
        } else if (PreSound ps; take_predecoded(file_path, ps)) { // Z-DON: decoded ahead (predecode)
            if (std::shared_ptr<ProgressiveHead> h = std::move(ps.head)) {
                if (predecode_verify()) {
                    SF_INFO vi;
                    SNDFILE* vf = open_sound_file(file_path, vi);
                    std::shared_ptr<ProgressiveHead> v =
                        vf ? ProgressiveHead::begin(vf, vi, file_path, target_sample_rate) : nullptr;
                    const bool same =
                        v && v->dec->written == h->dec->written && v->more == h->more && v->expected == h->expected &&
                        v->rate == h->rate &&
                        (h->dec->out16 ? std::memcmp(v->dec->out16, h->dec->out16,
                                                     h->dec->written * h->dec->channels * sizeof(int16_t))
                                       : std::memcmp(v->dec->out, h->dec->out,
                                                     h->dec->written * h->dec->channels * sizeof(float))) == 0;
                    spdlog::info("Predecode verify: head of {} {} ({} frames)", file_path.filename().string(),
                                 same ? "identical" : "DIFFERS", h->dec->written);
                }
                return install_progressive(h, file_path, name);
            }
            sound& pre = ps.snd;
            if (predecode_verify()) {
                SF_INFO vi;
                SNDFILE* vf = open_sound_file(file_path, vi);
                sound v{};
                const bool read = vf && read_short_sound(vf, vi, file_path, target_sample_rate, v);
                if (read && pre.pcm16) {
                    compact_sound(v); // as the predecode stored it
                }
                const bool same = read && v.frame_count == pre.frame_count && same_pcm(v, pre, pre.frame_count);
                free_pcm(v);
                if (!same) {
                    spdlog::error("Predecode verify: sound {} DIFFERS", file_path.string());
                } else {
                    static std::atomic<size_t> checked{0};
                    if (++checked % 25 == 1) {
                        spdlog::info("Predecode verify: {} sounds identical so far", checked.load());
                    }
                }
            }
            pre.normalization_gain = loaded_sound_gain(file_path, name, pre.channels);
            store_sound(name, pre);
            return name;
        }
#ifdef SUPPORT_FUMEN
        if (is_bank_file(file_path)) {
            gen4::DecodedAudio decoded;
            if (!decode_bank(file_path, decoded)) {
                return "";
            }

            unsigned int frames = static_cast<unsigned int>(decoded.frame_count());
            unsigned int rate = static_cast<unsigned int>(decoded.sample_rate);
            float* data = adopt_decoded_pcm(decoded.samples, decoded.channels, frames, rate, target_sample_rate);
            if (!data) {
                return "";
            }

            sound snd{};
            snd.data = data;
            snd.frame_count = frames;
            snd.sample_rate = rate;
            snd.channels = decoded.channels;
            snd.normalization_gain = loaded_sound_gain(file_path, name, snd.channels);
            install_sound(snd);
            spdlog::info("Loaded sound (G.719): {} ({} frames, {} Hz, {} ch)", name, frames, rate, snd.channels);
            return name;
        }
#endif

        SF_INFO file_info;
        SNDFILE* file = open_sound_file(file_path, file_info);

        if (!file) {
#ifndef __EMSCRIPTEN__ // FFmpeg decodes what libsndfile cannot
            float* ff_data = nullptr;
            sf_count_t ff_frames = 0;
            unsigned int ff_rate = 0, ff_ch = 0;
            std::string path_str2 = path_to_string(file_path);
            if (!ffmpeg_decode_float(path_str2.c_str(), &ff_data, &ff_frames, &ff_rate, &ff_ch,
                                     static_cast<unsigned int>(target_sample_rate))) {
                spdlog::error("Failed to open sound file: {} - {} (ffmpeg fallback also failed)", file_path.string(),
                              sf_strerror(nullptr));
                return "";
            }
            sound snd{};
            snd.data = ff_data;
            snd.frame_count = ff_frames;
            snd.sample_rate = ff_rate;
            snd.channels = ff_ch;
            if (ff_rate != target_sample_rate) {
                double ratio = target_sample_rate / ff_rate;
                long out_frames = static_cast<long>(ff_frames * ratio) + 1;
                float* rs = new float[out_frames * ff_ch];
                SRC_DATA sd;
                sd.data_in = ff_data;
                sd.input_frames = ff_frames;
                sd.data_out = rs;
                sd.output_frames = out_frames;
                sd.src_ratio = ratio;
                sd.end_of_input = 1;
                int err = src_simple(&sd, SRC_SINC_FASTEST, static_cast<int>(ff_ch));
                if (err) {
                    delete[] ff_data;
                    delete[] rs;
                    return "";
                }
                delete[] ff_data;
                snd.data = rs;
                snd.frame_count = sd.output_frames_gen;
                snd.sample_rate = static_cast<unsigned int>(target_sample_rate);
            }
            snd.normalization_gain = loaded_sound_gain(file_path, name, snd.channels);
            install_sound(snd);
            spdlog::debug("Loaded sound (ffmpeg): {} ({} frames, {} Hz, {} ch)", name, snd.frame_count, snd.sample_rate,
                          snd.channels);
            return name;
#else
            spdlog::error("Failed to open sound file: {} - {}", file_path.string(), sf_strerror(nullptr));
            return "";
#endif
        }

        const sf_count_t total_frames_sf = file_info.frames;
        const unsigned int channels = static_cast<unsigned int>(file_info.channels);
        if (total_frames_sf <= 0 || channels == 0) {
            sf_close(file);
            return "";
        }
        if (tl_first_use_load) {
            return load_sound_progressive(file, file_info, file_path, name, kFirstUseHeadSeconds);
        }
        if (total_frames_sf > static_cast<sf_count_t>(file_info.samplerate) * kProgressiveMinSeconds) {
            return load_sound_progressive(file, file_info, file_path, name);
        }
        sound snd{};
        if (!read_short_sound(file, file_info, file_path, target_sample_rate, snd)) {
            return "";
        }

        snd.normalization_gain = loaded_sound_gain(file_path, name, snd.channels);

        store_sound(name, snd);

        spdlog::debug("Loaded sound: {} ({} frames, {} Hz, {} channels)", name, snd.frame_count, snd.sample_rate,
                      snd.channels);

        return name;

    } catch (const std::exception& e) {
        spdlog::error("Error loading sound {}: {}", file_path.string(), e.what());
        return "";
    }
}

// Z-DON: whether a screen's long sounds wait for their first use (AudioEngine::lazy_sounds): all but the game
// screen's, where a first play would decode in the middle of a song. ZDON_LAZY_LONG_SOUNDS=0: none.
static bool lazy_long_sounds(const std::string& screen) {
    static const bool on = [] {
        const char* v = std::getenv("ZDON_LAZY_LONG_SOUNDS");
        return !(v && *v == '0');
    }();
    return on && screen != "game";
}

// Z-DON: the menu screens whose sounds all wait for their first use whatever their length (with
// lazy_long_sounds), as the long ones do: a first use decodes the sound's first kFirstUseHeadSeconds there (about
// 1.3 ms) and the rest in the background (load_sound). Most are never played on a visit: song select carries
// PyTaikoGreen's AI battle story voices (52 clips), the AI select and intro sounds, the modifier and genre voices
// (about 30 MB of PCM in all), the title the gacha's, the result one voice per outcome and the AI result's.
// The other result and menu screens likewise; the screens with notes (game, waiwai, its tutorial, retry_game)
// load theirs up front.
static bool first_use_sound(const std::string& screen, const fs::path& file) {
    static const std::unordered_set<std::string> screens = {
        "song_select",     "title",         "result",        "entry",        "dan_select",
        "dan_result",      "battle_result", "waiwai_result", "total_result", "ai_section_result",
        "kinotake_result", "campaign",      "reward_shop",   "game_over"};
    const fs::path dir = file.parent_path();
    if (screen == "game") {
        // the game screen's that only play once the notes are over (the clear / fail / full combo cues and voices,
        // the result transition) or between dan songs: a first use there cannot touch the judging
        static const std::unordered_set<std::string> after_notes = {"clear",
                                                                    "fail",
                                                                    "full_combo",
                                                                    "full_combo_voice",
                                                                    "donderful_combo",
                                                                    "donderful_combo_voice",
                                                                    "result_transition",
                                                                    "dan_failed",
                                                                    "dan_transition"};
        return lazy_long_sounds("") && dir.filename() == screen && after_notes.contains(file.stem().string());
    }
    if (!screens.contains(screen) || !lazy_long_sounds(screen)) {
        return false;
    }
    return dir.filename() == screen || dir.parent_path().filename() == screen; // the screen folder or one below
}

// Z-DON: the game screen's sound folders a play mode never plays, as deferred_game_subsets (texture.cpp) does for
// its textures: the tutorial's (Nijiiro 16 files, 19 MB of PCM) outside the tutorial and input calibration, enso
// battle's (PyTaikoGreen 81 files, 28 MB) outside enso battle (BATTLE_GAME is not one of these modes: it loads
// all), and the AI battle's (ai, aivoice, ai_battle: 8 MB) outside AI_GAME and GAME_2P, the modes whose
// textures load ai_battle. Played anyway, such a sound is just missing (has_sound false).
// ZDON_DEFER_MODE_FOLDERS=0 loads them all.
static std::unordered_set<std::string> skipped_sound_folders(const std::string& screen, const std::string& mode) {
    static const bool on = [] {
        const char* v = std::getenv("ZDON_DEFER_MODE_FOLDERS");
        return !(v && *v == '0');
    }();
    static const std::unordered_set<std::string> modes = {"GAME",    "GAME_2P",  "GAME_DAN",  "GAME_PRACTICE",
                                                          "AI_GAME", "TUTORIAL", "INPUT_CALI"};
    if (!on || screen != "game" || !modes.contains(mode)) {
        return {};
    }
    std::unordered_set<std::string> out{"enso_battle"};
    if (mode != "TUTORIAL" && mode != "INPUT_CALI") {
        out.insert("tutorial");
    }
    if (mode != "AI_GAME" && mode != "GAME_2P") {
        out.insert({"ai", "aivoice", "ai_battle"});
    }
    return out;
}

// Z-DON: the most combo a .tja can give in any of its courses and branches: every note character (not 0) of its
// note lines counted, all courses together (comments cut; a note line has no ':' and is not a command). Not a
// readable .tja: no limit. Kept per file and write time.
static int chart_combo_bound(const fs::path& chart) {
    static std::mutex mutex;
    static std::map<fs::path, std::pair<fs::file_time_type, int>> cache;
    constexpr int kNoLimit = 1 << 30;
    std::error_code ec;
    const auto mtime = fs::last_write_time(chart, ec);
    if (ec || chart.extension() != ".tja") {
        return kNoLimit;
    }
    {
        std::scoped_lock lock(mutex);
        if (auto it = cache.find(chart); it != cache.end() && it->second.first == mtime) {
            return it->second.second;
        }
    }
    std::ifstream in(chart, std::ios::binary);
    if (!in) {
        return kNoLimit;
    }
    int notes = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (const size_t cut = line.find("//"); cut != std::string::npos) {
            line.resize(cut);
        }
        const size_t start = line.find_first_not_of(" \t\r");
        if (start == std::string::npos || line[start] == '#' || line.find(':') != std::string::npos) {
            continue;
        }
        for (size_t i = start; i < line.size(); i++) {
            const char ch = line[i];
            notes += ch != '0' && ch != ',' && ch != ' ' && ch != '\t' && ch != '\r';
        }
    }
    std::scoped_lock lock(mutex);
    cache[chart] = {mtime, notes};
    return notes;
}

AudioEngine::ComboVoices AudioEngine::combo_voices_for(const std::string& screen_name, const std::string& mode) {
    ComboVoices out;
    static const bool on = [] {
        const char* v = std::getenv("ZDON_DEFER_MODE_FOLDERS");
        return !(v && *v == '0');
    }();
    if (!on || screen_name != "game") {
        return out;
    }
    // one player: only that side's voices (Player plays combo_<n>_<player_num>p)
    if ((mode == "GAME" || mode == "GAME_PRACTICE" || mode == "GAME_DAN") &&
        (global_data.player_num == PlayerNum::P1 || global_data.player_num == PlayerNum::P2)) {
        out.side = static_cast<int>(global_data.player_num);
    }
    // one song (dan's combo runs across its songs): not past what its charts can give
    if (mode == "GAME" || mode == "GAME_2P" || mode == "GAME_PRACTICE" || mode == "AI_GAME") {
        int bound = -1;
        for (const SessionData& sd : global_data.session_data) {
            if (!sd.selected_song.empty()) {
                bound = std::max(bound, chart_combo_bound(sd.selected_song));
            }
        }
        if (bound >= 0) {
            out.max_combo = bound;
        }
    }
    return out;
}

std::vector<AudioEngine::ScreenSound> AudioEngine::screen_sound_files(const fs::path& sounds_path,
                                                                      const std::string& screen_name, bool warn,
                                                                      const std::string& mode, ComboVoices combo) {
    using Want = ScreenSound;
    static AssetCache<std::vector<Want>> manifests(asset_cache_budget(4u << 20));
    const std::unordered_set<std::string> skip = skipped_sound_folders(screen_name, mode);
    std::string manifest_key = sounds_path.lexically_normal().string() + "/" + screen_name;
    for (const std::string& s : std::set<std::string>(skip.begin(), skip.end())) {
        manifest_key += "-" + s;
    }
    for (const auto& root : skin_ancestor_roots()) {
        manifest_key += ":" + root.string();
    }
    manifest_key += "|combo" + std::to_string(combo.max_combo) + "/" + std::to_string(combo.side);
    if (auto cached = manifests.get(manifest_key)) {
        return *cached;
    }
    std::vector<Want> queue;
    std::unordered_set<std::string> claimed;

    auto want = [&](const fs::path& file, const std::string& name, bool resident = false, bool known_file = false) {
        if (!claimed.insert(name).second) {
            return;
        }
        if (!known_file && !fs::exists(file)) {
            claimed.erase(name);
            return;
        }
        if (is_loop_intro_file(file)) { // merge 4917fdc8: joined to its sound by load_sound
            claimed.erase(name);
            return;
        }
        // the balloon/kusudama pops come from the game screen's folder but are played on every hit
        queue.push_back(Want{file, name, resident || name == "balloon_pop" || name == "kusudama_pop"});
    };

    // combo/<n>_<side>p: past the chart's combo or for the other side, never played
    auto combo_voice_wanted = [&](const std::string& stem) {
        int n = 0;
        int side = 0;
        if (std::sscanf(stem.c_str(), "%d_%dp", &n, &side) != 2) {
            return true;
        }
        return n <= combo.max_combo && (combo.side == 0 || side == combo.side);
    };

    auto scan = [&](const fs::path& dir, bool resident = false) {
        if (!fs::exists(dir)) {
            return;
        }
        try {
            for (const auto& entry : fs::directory_iterator(dir)) {
                if (entry.is_directory()) {
                    if (skip.contains(entry.path().filename().string())) {
                        continue;
                    }
                    const bool combo_dir = entry.path().filename() == "combo";
                    for (const auto& file : fs::directory_iterator(entry.path())) {
                        if (combo_dir && !combo_voice_wanted(file.path().stem().string())) {
                            continue;
                        }
                        if (file.is_regular_file()) {
                            want(file.path(), entry.path().stem().string() + "_" + file.path().stem().string(),
                                 resident, true);
                        }
                    }
                } else if (entry.is_regular_file()) {
                    want(entry.path(), entry.path().stem().string(), resident, true);
                }
            }
        } catch (const fs::filesystem_error& e) {
            spdlog::error("load_screen_sounds: error scanning {}: {}", dir.string(), e.what());
        }
    };

    // the ancestors' Sounds (parent, its parent, ...), nearest first: the first file claims a name
    std::vector<fs::path> ancestor_sounds;
    for (const fs::path& root : skin_ancestor_roots()) {
        ancestor_sounds.push_back(root / "Sounds");
    }

    fs::path path = sounds_path / screen_name;
    // A screen without its own sound folder still gets don/kat and the
    // global folder - those are screen-independent. Returning here also
    // took those away, leaving such screens (input_test, loading) silent.
    bool has_screen_sounds = fs::exists(path);
    for (const fs::path& dir : ancestor_sounds) {
        has_screen_sounds = has_screen_sounds || fs::exists(dir / screen_name);
    }
    if (!has_screen_sounds && warn) {
        spdlog::debug("Sounds for screen {} not found", screen_name);
    }

    want(sounds_path / "don.wav", "don", true);
    for (const fs::path& dir : ancestor_sounds) {
        want(dir / "don.wav", "don", true);
    }
    want(sounds_path / "ka.wav", "kat", true);
    for (const fs::path& dir : ancestor_sounds) {
        want(dir / "ka.wav", "kat", true);
    }

    if (has_screen_sounds) {
        scan(path);
        for (const fs::path& dir : ancestor_sounds) {
            scan(dir / screen_name);
        }
    }

    scan(sounds_path / "global", true);
    for (const fs::path& dir : ancestor_sounds) {
        scan(dir / "global", true);
    }
    size_t bytes = sizeof(queue);
    for (const Want& w : queue) {
        bytes += sizeof(Want) + w.file.native().size() * sizeof(fs::path::value_type) + w.name.size();
    }
    manifests.put(manifest_key, std::make_shared<std::vector<Want>>(queue), bytes);
    return queue;
}

void AudioEngine::predecode_screen_sounds(const std::string& screen_name, const std::string& mode) {
    if (!predecode_enabled() || !is_ready) {
        return;
    }
    if (auto b = current_batch(); b && b->screen == screen_name && !b->cancel.load(std::memory_order_acquire)) {
        return; // already under way
    }
    drop_batch("replaced");
    auto b = std::make_shared<SoundBatch>();
    b->screen = screen_name;
    {
        std::scoped_lock lock(batch_slot_mutex);
        batch_slot = b;
    }
    // what is resident now is reused by the load without decoding
    std::unordered_map<std::string, std::string> kept;
    {
        std::scoped_lock g(resident_lock);
        for (const auto& [name, r] : resident) {
            kept.emplace(name, r.path);
        }
    }
    const ComboVoices combo = combo_voices_for(screen_name, mode);
    jobs::submit(jobs::Priority::Background, [this, b, kept = std::move(kept), sounds = sounds_path,
                                              rate = target_sample_rate, mode, combo] {
        const auto start = std::chrono::steady_clock::now();
        size_t n = 0;
        for (const ScreenSound& w : screen_sound_files(sounds, b->screen, false, mode, combo)) {
            if (b->cancel.load(std::memory_order_acquire)) {
                break;
            }
            if (w.resident) {
                auto it = kept.find(w.name);
                if (it != kept.end() && it->second == path_to_string(w.file.lexically_normal())) {
                    continue;
                }
            }
#ifdef SUPPORT_FUMEN
            if (is_bank_file(w.file)) {
                continue;
            }
#endif
            if (first_use_sound(b->screen, w.file)) {
                continue; // loads on first use, not with the screen
            }
            PreSound ps;
            if (!file_stat(w.file, ps.size, ps.mtime)) {
                continue;
            }
            SF_INFO info;
            SNDFILE* file = open_sound_file(w.file, info);
            if (!file) {
                continue;
            }
            if (info.frames <= 0 || info.channels <= 0) {
                sf_close(file);
                continue;
            }
            if (info.frames > static_cast<sf_count_t>(info.samplerate) * kProgressiveMinSeconds) {
                if (lazy_long_sounds(b->screen)) {
                    sf_close(file);
                    continue; // loads on first use, not with the screen
                }
                // a long one (a bgm): its first seconds, as load_sound_progressive decodes them
                ps.head = ProgressiveHead::begin(file, info, w.file, rate);
                if (!ps.head) {
                    continue;
                }
                ps.bytes = ps.head->dec->written * ps.head->dec->channels *
                           (ps.head->dec->out16 ? sizeof(int16_t) : sizeof(float));
            } else if (read_short_sound(file, info, w.file, rate, ps.snd)) {
                compact_sound(ps.snd); // as store_sound keeps it
                ps.bytes = pcm_bytes(ps.snd);
            } else {
                continue;
            }
            const size_t bytes = ps.bytes;
            std::scoped_lock lock(b->mutex);
            if (b->cancel.load(std::memory_order_relaxed) || b->bytes + bytes > kPredecodeSoundCap) {
                free_pcm(ps.snd);
                break;
            }
            auto [it, inserted] = b->sounds.try_emplace(predecode_key(w.file), ps);
            if (!inserted) {
                free_pcm(ps.snd);
                continue;
            }
            b->bytes += bytes;
            ++n;
        }
        std::scoped_lock lock(b->mutex);
        b->done = true;
        b->ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        spdlog::info("Sound predecode for {}: {} sounds decoded ahead in {:.0f} ms ({:.1f} MB)", b->screen, n, b->ms,
                     b->bytes / 1048576.0);
    });
}

void AudioEngine::predecode_first_uses(const std::string& screen_name, std::vector<std::string> names) {
    if (!predecode_enabled() || !is_ready || !lazy_long_sounds(screen_name)) {
        return;
    }
    const unsigned generation = ahead_sounds().generation.load();
    jobs::submit(jobs::Priority::Background, [screen_name, names = std::move(names), sounds = sounds_path,
                                              rate = target_sample_rate, generation, this] {
        AheadSounds& a = ahead_sounds();
        const auto start = std::chrono::steady_clock::now();
        size_t n = 0, bytes = 0;
        auto decode = [&](const fs::path& path, bool whole) {
            const std::string key = predecode_key(path);
            PreSound ps;
            {
                std::scoped_lock lock(a.mutex);
                if (a.generation.load() != generation || a.sounds.contains(key)) {
                    return;
                }
            }
            if (!file_stat(path, ps.size, ps.mtime)) {
                return;
            }
#ifdef SUPPORT_FUMEN
            if (is_bank_file(path)) {
                return;
            }
#endif
            SF_INFO info;
            SNDFILE* file = open_sound_file(path, info);
            if (!file) {
                return;
            }
            // a long one (a bgm) starts from a short head on its first use anyway: about a millisecond
            if (info.frames <= 0 || info.channels <= 0 ||
                (!whole && info.frames > static_cast<sf_count_t>(info.samplerate) * kProgressiveMinSeconds)) {
                sf_close(file);
                return;
            }
            if (!read_short_sound(file, info, path, rate, ps.snd)) {
                return;
            }
            compact_sound(ps.snd); // as store_sound and decode_loop_intro keep it
            const size_t size = pcm_bytes(ps.snd);
            std::scoped_lock lock(a.mutex);
            if (a.generation.load() != generation || !a.sounds.try_emplace(key, ps).second) {
                free_pcm(ps.snd);
                return;
            }
            bytes += size;
            ++n;
        };
        for (const ScreenSound& w : screen_sound_files(sounds, screen_name, false, "", ComboVoices{})) {
            if (w.resident || std::ranges::find(names, w.name) == names.end()) {
                continue;
            }
            std::error_code ec;
            if (const fs::path intro = loop_intro_path(w.file); fs::exists(intro, ec)) {
                decode(intro, true); // decoded whole before its sound starts: most of a menu bgm's first use
            }
            decode(w.file, false);
        }
        if (n > 0) {
            spdlog::info("Sounds of {} decoded ahead of their first use: {} in {:.0f} ms ({:.1f} MB)", screen_name, n,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(),
                         bytes / 1048576.0);
        }
    });
}

void AudioEngine::cancel_predecoded_sounds(const std::string& screen_name) {
    if (auto b = current_batch(); b && b->screen == screen_name) {
        drop_batch("cancelled");
    }
}

bool AudioEngine::defer_long_sound(const fs::path& file_path, const std::string& name) {
    // 8 s of the smallest Ogg a skin ships is still well over this; smaller files are not opened twice
    constexpr uintmax_t kMinBytes = 48 * 1024;
    std::error_code ec;
    const uintmax_t size = fs::file_size(file_path, ec);
    if (ec || size < kMinBytes) {
        return false;
    }
#ifdef SUPPORT_FUMEN
    if (is_bank_file(file_path)) {
        return false;
    }
#endif
    SF_INFO info;
    SNDFILE* file = open_sound_file(file_path, info);
    if (!file) {
        return false;
    }
    const bool is_long = info.frames > static_cast<sf_count_t>(info.samplerate) * kProgressiveMinSeconds;
    sf_close(file);
    if (!is_long) {
        return false;
    }
    std::scoped_lock g(lazy_lock);
    if (lazy_sounds.insert_or_assign(name, file_path).second) {
        lazy_count.fetch_add(1, std::memory_order_release);
    }
    return true;
}

void AudioEngine::defer_sound(const fs::path& file_path, const std::string& name) {
    std::scoped_lock g(lazy_lock);
    if (lazy_sounds.insert_or_assign(name, file_path).second) {
        lazy_count.fetch_add(1, std::memory_order_release);
    }
}

bool AudioEngine::load_lazy_sound(const std::string& name) const {
    if (lazy_count.load(std::memory_order_acquire) == 0) {
        return false;
    }
    auto* self = const_cast<AudioEngine*>(this); // NOLINT(cppcoreguidelines-pro-type-const-cast): never a const engine
    fs::path file;
    {
        std::scoped_lock g(lazy_lock);
        auto it = self->lazy_sounds.find(name);
        if (it == self->lazy_sounds.end()) {
            return false;
        }
        file = std::move(it->second);
        self->lazy_sounds.erase(it);
        self->lazy_count.fetch_sub(1, std::memory_order_release);
    }
    const auto start = std::chrono::steady_clock::now();
    tl_first_use_load = true;
    self->load_sound(file, name);
    tl_first_use_load = false;
    spdlog::info("Sound {} loaded on first use ({:.1f} ms)", name,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    return true;
}

bool AudioEngine::is_lazy_sound(const std::string& name) const {
    if (lazy_count.load(std::memory_order_acquire) == 0) {
        return false;
    }
    std::scoped_lock g(lazy_lock);
    return lazy_sounds.contains(name);
}

void AudioEngine::forget_lazy_sound(const std::string& name) {
    if (lazy_count.load(std::memory_order_acquire) == 0) {
        return;
    }
    std::scoped_lock g(lazy_lock);
    if (lazy_sounds.erase(name) > 0) {
        lazy_count.fetch_sub(1, std::memory_order_release);
    }
}

void AudioEngine::load_screen_sounds(const std::string& screen_name, const std::string& mode) {
    if (auto b = current_batch(); b && b->screen != screen_name) {
        drop_batch("another screen loads"); // Z-DON predecode for another screen
    }
    const std::vector<ScreenSound> queue =
        screen_sound_files(sounds_path, screen_name, true, mode, combo_voices_for(screen_name, mode));
    using Want = ScreenSound;

    std::atomic<int> reused{0};
    std::atomic<int> deferred{0};
    const bool lazy = lazy_long_sounds(screen_name);
    auto load = [this, &queue, &reused, &deferred, lazy, &screen_name](size_t i) {
        const Want& w = queue[i];
        if (!w.resident) {
            if (first_use_sound(screen_name, w.file)) {
                defer_sound(w.file, w.name);
                deferred.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (lazy && defer_long_sound(w.file, w.name)) {
                deferred.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            load_sound(w.file, w.name);
            return;
        }
        bool r = false;
        load_resident_sound(w.file, w.name, &r);
        reused.fetch_add(r ? 1 : 0, std::memory_order_relaxed);
    };
    unsigned hw = std::thread::hardware_concurrency();
    size_t workers = std::min<size_t>(queue.size(), hw ? hw : 4);
    if (workers <= 1) {
        for (size_t i = 0; i < queue.size(); i++) {
            load(i);
        }
    } else {
        jobs::parallel_for(queue.size(), jobs::Priority::Critical, load, workers);
    }
    drop_batch(current_batch() ? "loaded" : nullptr); // Z-DON: what the load did not take
    for (const char* name : {"don", "kat"}) {         // fast menu hits ring out over each other, as on the arcade
        make_polyphonic(find_sound(name));
    }
    std::scoped_lock g(resident_lock);
    spdlog::info("Sounds for {}: {} files, {} resident reused ({} resident, {:.1f} MB), {} load on first use",
                 screen_name, queue.size(), reused.load(), resident.size(), resident_bytes / 1048576.0,
                 deferred.load());
}

void AudioEngine::unload_sound(const std::string& name) {
    if (fixed_step::on()) {
        fixed_step::audio_stop(name, false);
    }
    if (is_lazy_sound(name)) {
        forget_lazy_sound(name); // Z-DON: never loaded
        return;
    }
    const SoundId id = find_sound(name);
    SoundSlot* s = id == kNoSound ? nullptr : slot_at(id);
    if (!s || !s->pcm.load(std::memory_order_acquire)) {
        spdlog::warn("Sound {} not found", name);
        return;
    }
    for_each_voice(*s, [](SoundSlot& v) { v.is_playing.store(false, std::memory_order_relaxed); });
    sound* old = nullptr;
    {
        std::scoped_lock g(resident_lock);
        old = s->pcm.exchange(nullptr, std::memory_order_seq_cst);
        if (is_resident_locked(name, old)) {
            old = nullptr; // silent now; its PCM waits for the next load_resident_sound
        }
    }
    retire_sound(old);
}

void AudioEngine::unload_all_sounds() {
    std::vector<std::string> names;
    {
        std::shared_lock<std::shared_mutex> g(names_lock);
        for (const auto& [name, id] : sound_ids) {
            if (slot_at(id)->pcm.load(std::memory_order_acquire)) {
                names.push_back(name);
            }
        }
    }
    for (const auto& name : names) {
        unload_sound(name);
    }
    {
        std::scoped_lock g(lazy_lock);
        lazy_sounds.clear();
        lazy_count.store(0, std::memory_order_release);
    }

    spdlog::info("All sounds unloaded");
}

static float get_preset_volume(const VolumeConfig& volumes, VolumePreset preset) {
    struct PresetVolume {
        VolumePreset preset;
        float VolumeConfig::* member;
    };

    static constexpr PresetVolume presets[] = {
        {VolumePreset::SOUND, &VolumeConfig::sound},
        {VolumePreset::MUSIC, &VolumeConfig::music},
        {VolumePreset::VOICE, &VolumeConfig::voice},
        {VolumePreset::HITSOUND, &VolumeConfig::hitsound},
        {VolumePreset::ATTRACT_MODE, &VolumeConfig::attract_mode},
    };

    const auto match = std::ranges::find(presets, preset, &PresetVolume::preset);
    return match != std::end(presets) ? volumes.*(match->member) : 1.0f;
}

thread_local int PlayerSoundScope::current = 0;
PlayerSoundScope::PlayerSoundScope(PlayerNum player) : previous(current) {
    current = static_cast<int>(player);
}
PlayerSoundScope::~PlayerSoundScope() {
    current = previous;
}

void AudioEngine::set_two_player_mode(bool enabled) {
    two_player_mode.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        return;
    }
    std::shared_lock<std::shared_mutex> g(names_lock);
    for (const auto& [name, id] : sound_ids) {
        for (const auto& p : slot_at(id)->player_slot) {
            if (const SoundId pid = p.load(std::memory_order_acquire); pid != kNoSound) {
                for_each_voice(*slot_at(pid),
                               [](SoundSlot& v) { v.is_playing.store(false, std::memory_order_relaxed); });
            }
        }
    }
}

int AudioEngine::sound_player(const SoundSlot& s, VolumePreset preset) const {
    if (!two_player_mode.load(std::memory_order_relaxed) || preset == VolumePreset::MUSIC || s.name_kind == 1) {
        return -1;
    }
    const int player = PlayerSoundScope::player();
    if (player == 1 || player == 2) {
        return player - 1;
    }
    // Existing skins also identify player-specific announcements by name.
    if (s.name_kind == 2) {
        return 0;
    }
    if (s.name_kind == 3) {
        return 1;
    }
    return -1;
}

SoundSlot* AudioEngine::player_slot(SoundId id, int player) {
    SoundSlot& s = *slot_at(id);
    if (SoundSlot* p = existing_player_slot(s, player)) {
        return p;
    }
    std::unique_lock<std::shared_mutex> g(names_lock);
    if (SoundSlot* p = existing_player_slot(s, player)) {
        return p;
    }
    const uint32_t n = s.voices.load(std::memory_order_relaxed);
    if (slot_count.load(std::memory_order_relaxed) + 1 + n > kSlotChunk * kMaxSlotChunks) {
        return nullptr;
    }
    const SoundId pid = alloc_slot_locked();
    SoundSlot& p = *slot_at(pid);
    p.owner.store(id, std::memory_order_relaxed);
    p.route.store(static_cast<int8_t>(player), std::memory_order_relaxed);
    p.loop.store(s.loop.load(std::memory_order_relaxed), std::memory_order_relaxed);
    p.volume.store(s.volume.load(std::memory_order_relaxed), std::memory_order_relaxed);
    p.category.store(s.category.load(std::memory_order_relaxed), std::memory_order_relaxed);
    p.pan.store(s.pan.load(std::memory_order_relaxed), std::memory_order_relaxed);
    p.pitch.store(s.pitch.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (n) { // a polyphonic sound: the player's cursor gets a ring of its own
        const SoundId base = alloc_slot_locked();
        slot_at(base)->owner.store(pid, std::memory_order_relaxed);
        for (uint32_t k = 1; k < n; k++) {
            slot_at(alloc_slot_locked())->owner.store(pid, std::memory_order_relaxed); // consecutive ids
        }
        p.voice_base = base;
        p.voices.store(n, std::memory_order_release);
    }
    s.player_slot[player].store(pid, std::memory_order_release);
    return &p;
}

void AudioEngine::play_player_sound(const std::string& name, PlayerNum player, VolumePreset preset, float gain) {
    PlayerSoundScope scope(player);
    play_sound(name, preset, gain);
}

void AudioEngine::set_volume_presets(const VolumeConfig& presets) {
    volume_presets = presets;
    for (int c = 1; c <= static_cast<int>(VolumePreset::ATTRACT_MODE); c++) {
        category_volume[c].store(get_preset_volume(presets, static_cast<VolumePreset>(c)), std::memory_order_relaxed);
    }
}

uint64_t AudioEngine::sound_play_count(const std::string& name) {
    const SoundId id = find_sound(name);
    return id == kNoSound ? 0 : slot_at(id)->play_count.load(std::memory_order_relaxed);
}

void AudioEngine::play_sound(const std::string& name, VolumePreset volume_preset, float gain) {
    if (const int muted = muted_player.load(std::memory_order_relaxed);
        muted != 0 && muted == PlayerSoundScope::player() && volume_preset != VolumePreset::MUSIC) {
        return; // upstream: this player's sounds are dropped (mute_player_sounds)
    }
    load_lazy_sound(name);
    if (fixed_step::on() && has_sound(name)) {
        fixed_step::audio_play(name, false);
    }
    const SoundId id = sound_id(name);
    if (id != kNoSound && !slot_at(id)->pcm.load(std::memory_order_acquire) &&
        slot_at(id)->play_count.load(std::memory_order_relaxed) == 0) {
        spdlog::warn("Requested sound is not loaded: {}", name);
    }
    play_sound(id, volume_preset, gain);
}

void AudioEngine::play_sound(SoundId id, VolumePreset volume_preset, float gain) {
    if (const int muted = muted_player.load(std::memory_order_relaxed);
        muted != 0 && muted == PlayerSoundScope::player() && volume_preset != VolumePreset::MUSIC) {
        return; // upstream: this player's sounds are dropped (mute_player_sounds)
    }
    if (id == kNoSound) {
        return;
    }
    SoundSlot& name_slot = *slot_at(id);
    name_slot.play_count.fetch_add(1, std::memory_order_relaxed);
    if (!name_slot.pcm.load(std::memory_order_acquire)) {
        return;
    }
    // two-player mode: a player's sound plays on that player's own cursor, into its channel
    SoundSlot* route = &name_slot;
    const int player = sound_player(name_slot, volume_preset);
    if (player >= 0) {
        if (SoundSlot* p = player_slot(id, player)) {
            id = name_slot.player_slot[player].load(std::memory_order_relaxed);
            route = p;
        }
    }
    SoundSlot& snd = *route;
    if (player >= 0 && volume_preset == VolumePreset::HITSOUND) {
        snd.pan.store(player == 0 ? 0.0f : 1.0f, std::memory_order_relaxed); // upstream 1cd3844: 1P left, 2P right
    }
    if (volume_preset != VolumePreset::NONE) {
        snd.category.store(static_cast<uint8_t>(volume_preset), std::memory_order_relaxed); // the mixer applies it live
    }
    snd.playback_gain.store(std::max(gain, 0.0f), std::memory_order_relaxed);
    SoundSlot* voice = &snd;
    if (const uint32_t n = snd.voices.load(std::memory_order_acquire)) {
        // polyphonic: the oldest voice of the ring takes this play with the sound's parameters
        id = snd.voice_base + snd.next_voice.fetch_add(1, std::memory_order_relaxed) % n;
        voice = slot_at(id);
        if (audio_dev::stats_enabled()) {
            bool overlapped = false;
            for (uint32_t k = 0; k < n; k++) {
                overlapped = overlapped || slot_at(snd.voice_base + k)->is_playing.load(std::memory_order_relaxed);
            }
            audio_dev::record_poly_play(overlapped, voice->is_playing.load(std::memory_order_relaxed));
        }
        voice->loop.store(snd.loop.load(std::memory_order_relaxed), std::memory_order_relaxed);
        voice->volume.store(snd.volume.load(std::memory_order_relaxed), std::memory_order_relaxed);
        voice->category.store(snd.category.load(std::memory_order_relaxed), std::memory_order_relaxed);
        voice->playback_gain.store(snd.playback_gain.load(std::memory_order_relaxed), std::memory_order_relaxed);
        voice->pan.store(snd.pan.load(std::memory_order_relaxed), std::memory_order_relaxed);
        voice->pitch.store(snd.pitch.load(std::memory_order_relaxed), std::memory_order_relaxed);
        voice->route.store(snd.route.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    voice->current_frame.store(0, std::memory_order_relaxed);
    voice->frame_frac.store(0.0f, std::memory_order_relaxed);
    voice->is_playing.store(true, std::memory_order_release);
    activate(id);
}

// Vyukov's bounded MPMC queue (one consumer: the mixer). A full queue makes the mixer rescan.
void AudioEngine::activate(SoundId id) {
    size_t pos = activate_head.load(std::memory_order_relaxed);
    for (;;) {
        ActivateCell& cell = activate_cells[pos % kActivateCap];
        const size_t seq = cell.seq.load(std::memory_order_acquire);
        const intptr_t dif = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos);
        if (dif == 0) {
            if (activate_head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                cell.id = id;
                cell.seq.store(pos + 1, std::memory_order_release);
                return;
            }
        } else if (dif < 0) {
            activate_rescan.store(true, std::memory_order_release);
            return;
        } else {
            pos = activate_head.load(std::memory_order_relaxed);
        }
    }
}

bool AudioEngine::has_sound(const std::string& name) {
    return with_sound(name, [](SoundSlot&, const sound&) {});
}

void AudioEngine::stop_sound(const std::string& name) {
    if (fixed_step::on()) {
        fixed_step::audio_stop(name, false);
    }
    const bool found = with_sound(
        name,
        [this](SoundSlot& snd, const sound&) {
            for_each_route_voice(snd, [](SoundSlot& v) {
                v.is_playing.store(false, std::memory_order_relaxed);
                v.current_frame.store(0, std::memory_order_relaxed);
                v.frame_frac.store(0.0f, std::memory_order_relaxed);
            });
        },
        false);
    if (!found && !is_lazy_sound(name)) {
        spdlog::warn("Sound {} not found", name);
    }
}

void AudioEngine::stop_playing_sounds(bool loops) {
    std::vector<std::string> names;
    {
        std::shared_lock<std::shared_mutex> g(names_lock);
        for (const auto& [name, id] : sound_ids) {
            if (slot_at(id)->pcm.load(std::memory_order_acquire) &&
                (loops || !slot_at(id)->loop.load(std::memory_order_relaxed))) {
                names.push_back(name);
            }
        }
    }
    for (const auto& name : names) {
        if (is_sound_playing(name)) {
            stop_sound(name);
        }
    }
}

void AudioEngine::set_sound_loop(const std::string& name, bool loop) {
    if (fixed_step::on()) {
        fixed_step::audio_set_loop(name, loop);
    }
    with_sound(name, [this, loop](SoundSlot& snd, const sound&) {
        for_each_route_voice(snd, [loop](SoundSlot& v) { v.loop.store(loop, std::memory_order_relaxed); });
    });
}

bool AudioEngine::is_sound_playing(const std::string& name) {
    if (fixed_step::on()) {
        return has_sound(name) && fixed_step::audio_playing(name, false, get_sound_time_length(name));
    }
    bool playing = false;
    const bool found = with_sound(
        name,
        [this, &playing](SoundSlot& snd, const sound&) {
            for_each_route_voice(
                snd, [&playing](SoundSlot& v) { playing = playing || v.is_playing.load(std::memory_order_relaxed); });
        },
        false);
    if (!found && !is_lazy_sound(name)) {
        spdlog::warn("Sound {} not found", name);
    }
    return playing && !output_stalled();
}

bool AudioEngine::output_stalled() {
    const uint64_t epoch = mix_epoch.load(std::memory_order_relaxed);
    const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
    // nobody asked for a while (a long load, the app in the background): count from here
    if (now - stall_asked.exchange(now, std::memory_order_relaxed) >
        std::chrono::steady_clock::duration(std::chrono::milliseconds(500)).count()) {
        stall_since.store(0, std::memory_order_relaxed);
    }
    const bool runs = epoch != stall_epoch.exchange(epoch, std::memory_order_relaxed);
    if (runs) {
        stall_logged.store(false, std::memory_order_relaxed); // it came back by itself
    }
    if (runs || stall_since.load() == 0) {
        stall_since.store(now, std::memory_order_relaxed);
        return false;
    }
    const bool stalled = now - stall_since.load(std::memory_order_relaxed) >
                         std::chrono::steady_clock::duration(std::chrono::milliseconds(1500)).count();
    if (stalled && !stall_logged.exchange(true)) {
        spdlog::error("Audio: the output stopped; songs go on without sound");
        notify(open_device_type == 8 ? "Sound output lost. Restart the game to get it back."
                                     : "Sound output lost. It is opened again at the next screen.");
    }
    return stalled;
}

bool AudioEngine::wants_reopen() {
    const bool stalled = output_stalled();
    // stall_logged: known to be lost, though a long frame made the count start over
    return open_device_type != 8 && mix_epoch.load() != 0 && (stalled || stall_logged.load());
}

void AudioEngine::set_sound_volume(const std::string& name, float volume) {
    const bool found = with_sound(name, [this, volume](SoundSlot& snd, const sound&) {
        for_each_route_voice(snd, [volume](SoundSlot& v) {
            v.volume.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
            v.category.store(0, std::memory_order_relaxed); // an explicit volume overrides the preset
        });
    });
    if (!found) {
        spdlog::warn("Sound {} not found", name);
    }
}

void AudioEngine::set_sound_gain(const std::string& name, float gain) {
    with_sound(name, [this, gain](SoundSlot& snd, const sound&) {
        for_each_route_voice(
            snd, [gain](SoundSlot& v) { v.playback_gain.store(std::max(gain, 0.0f), std::memory_order_relaxed); });
    });
}

void AudioEngine::set_sound_pan(const std::string& name, float pan) {
    const bool found = with_sound(name, [this, pan](SoundSlot& snd, const sound&) {
        for_each_route_voice(
            snd, [pan](SoundSlot& v) { v.pan.store(std::clamp(pan, 0.0f, 1.0f), std::memory_order_relaxed); });
    });
    if (!found) {
        spdlog::warn("Sound {} not found", name);
    }
}

void AudioEngine::set_sound_pitch(const std::string& name, float pitch) {
    if (fixed_step::on()) {
        fixed_step::audio_set_pitch(name, std::isfinite(pitch) ? std::clamp(pitch, 0.01f, 16.0f) : 1.0f);
    }
    const bool found = with_sound(name, [this, pitch](SoundSlot& snd, const sound&) {
        const float p = std::clamp(std::isfinite(pitch) ? pitch : 1.0f, 0.01f, 16.0f);
        for_each_route_voice(snd, [p](SoundSlot& v) { v.pitch.store(p, std::memory_order_relaxed); });
    });
    if (!found) {
        spdlog::warn("Sound {} not found", name);
    }
}

float AudioEngine::get_sound_time_played(const std::string& name) const {
    if (fixed_step::on()) {
        return fixed_step::audio_time(name, false, get_sound_time_length(name));
    }
    float seconds = 0.0f;
    const bool found = with_sound(
        name,
        [&](SoundSlot& snd, const sound&) {
            unsigned int frame = latest_voice(route_slot(snd)).current_frame.load(std::memory_order_relaxed);
            seconds = static_cast<float>(frame) / static_cast<float>(target_sample_rate);
        },
        false);
    if (!found && !is_lazy_sound(name)) {
        spdlog::warn("Sound {} not found", name);
    }
    return seconds;
}

float AudioEngine::get_sound_time_length(const std::string& name) const {
    float seconds = 0.0f;
    const bool found = with_sound(name, [&](SoundSlot&, const sound& pcm) {
        seconds = static_cast<float>(pcm.frame_count) / static_cast<float>(target_sample_rate);
    });
    if (!found) {
        spdlog::warn("Sound {} not found", name);
    }
    return seconds;
}

void AudioEngine::seek_sound(const std::string& name, float position) {
    if (fixed_step::on()) {
        fixed_step::audio_seek(name, false, position);
    }
    const bool found = with_sound(name, [&](SoundSlot& snd, const sound& pcm) {
        unsigned int frame =
            static_cast<unsigned int>(std::max(position, 0.0f) * static_cast<float>(target_sample_rate));
        SoundSlot& v = latest_voice(route_slot(snd));
        v.current_frame.store(std::min(frame, pcm.frame_count), std::memory_order_relaxed);
        v.frame_frac.store(0.0f, std::memory_order_relaxed);
    });
    if (!found) {
        spdlog::warn("Sound {} not found", name);
    }
}

bool AudioEngine::prepare_nus3bank_pcm(const fs::path& file_path, PreparedPCM& out, bool quick_resample) {
#ifdef SUPPORT_FUMEN
    gen4::DecodedAudio decoded;
    if (!decode_bank(file_path, decoded)) {
        return false;
    }

    unsigned int frames = static_cast<unsigned int>(decoded.frame_count());
    unsigned int rate = static_cast<unsigned int>(decoded.sample_rate);
    float* data = adopt_decoded_pcm(decoded.samples, decoded.channels, frames, rate, target_sample_rate,
                                    quick_resample ? SRC_LINEAR : SRC_SINC_FASTEST);
    if (!data) {
        return false;
    }

    out.data.reset(data);
    out.frames = frames;
    out.rate = rate;
    out.channels = decoded.channels;
    out.preview_ms = decoded.preview_ms;
    out.source_path = file_path.string();
    return true;
#else
    (void)file_path;
    (void)out;
    (void)quick_resample;
    return false;
#endif
}

music::~music() {
    if (file_handle) {
        sf_close(file_handle);
    }
    if (resampler) {
        src_delete(resampler);
    }
    delete[] pcm_data;
    delete[] stream_buffer;
    delete[] resample_buffer;
}

// Frames one decoder read can produce at most (the resampler's budget, as the mixer used to have it).
static unsigned long long stream_max_out(const music& mus, double target_rate) {
    if (!mus.resampler) {
        return mus.buffer_size;
    }
    return static_cast<unsigned long long>(mus.buffer_size *
                                           (target_rate / static_cast<double>(mus.file_info.samplerate))) +
           256;
}

// Sets up the decode ring of a file-backed stream (~370 ms at 44.1 kHz).
static void alloc_stream_ring(music& mus, double target_rate) {
    mus.ring_frames = std::max<unsigned long long>(16384, stream_max_out(mus, target_rate) * 2);
    mus.ring = std::make_unique<float[]>(mus.ring_frames * static_cast<unsigned long long>(mus.file_info.channels));
}

std::shared_ptr<music> AudioEngine::find_music(const std::string& name) const {
    std::scoped_lock g(music_lock);
    auto it = music_streams.find(name);
    return it == music_streams.end() ? nullptr : it->second;
}

// Under music_lock: the callback's stream list follows music_streams. Returns the old list, to retire.
AudioEngine::StreamList* AudioEngine::publish_streams() {
    auto* list = new StreamList();
    list->streams.reserve(music_streams.size());
    for (auto& [name, mus] : music_streams) {
        list->streams.push_back(mus.get());
    }
    return mixer_streams.exchange(list, std::memory_order_seq_cst);
}

// Replaces any music stream stored under name with mus.
void AudioEngine::install_music(const std::string& name, const std::shared_ptr<music>& mus) {
    unload_music_stream(name);
    StreamList* old_list = nullptr;
    std::shared_ptr<music> replaced;
    {
        std::scoped_lock g(music_lock);
        auto& entry = music_streams[name];
        replaced = std::move(entry); // only if another thread installed the same name meanwhile
        entry = mus;
        old_list = publish_streams();
    }
    if (mus->file_handle) {
        start_decoder();
        {
            std::scoped_lock g(decoder_mutex);
            decoder_streams.push_back(mus);
            if (replaced) {
                std::erase(decoder_streams, replaced);
            }
            decoder_kick = true;
        }
        decoder_cv.notify_one();
    }
    retire([old_list, replaced] mutable {
        delete old_list;
        replaced.reset();
    });
}

void AudioEngine::unload_music_stream(const std::string& name) {
    if (fixed_step::on()) {
        fixed_step::audio_stop(name, true);
    }
    std::shared_ptr<music> old;
    StreamList* old_list = nullptr;
    {
        std::scoped_lock g(music_lock);
        auto it = music_streams.find(name);
        if (it == music_streams.end()) {
            // load_* call this to release a previous entry; nothing to unload is normal (upstream fd5bafe)
            spdlog::debug("Music stream {} not found", name);
            return;
        }
        old = std::move(it->second);
        music_streams.erase(it);
        old_list = publish_streams();
    }
    old->is_playing.store(false, std::memory_order_relaxed);
    if (old->file_handle) {
        std::scoped_lock g(decoder_mutex);
        std::erase(decoder_streams, old);
    }
    // the decoder may still be inside a read of it: it holds its own reference until done
    retire([old_list, old] mutable {
        delete old_list;
        old.reset();
    });
    spdlog::debug("Unloaded music stream: {}", name);
}

void AudioEngine::unload_all_music() {
    std::vector<std::string> names;
    {
        std::scoped_lock g(music_lock);
        for (const auto& entry : music_streams) {
            names.push_back(entry.first);
        }
    }
    for (const auto& name : names) {
        unload_music_stream(name);
    }

    spdlog::info("All music streams unloaded");
}

// ---- the stream decoder thread: file reads, decoding and resampling, off the callback ----
void AudioEngine::start_decoder() {
    std::scoped_lock g(decoder_mutex);
    if (decoder_running) {
        return;
    }
    decoder_running = true;
    decoder_thread = std::thread([this] { decoder_main(); });
}

void AudioEngine::stop_decoder() {
    {
        std::scoped_lock g(decoder_mutex);
        if (!decoder_running) {
            return;
        }
        decoder_running = false;
    }
    decoder_cv.notify_one();
    if (decoder_thread.joinable()) {
        decoder_thread.join();
    }
}

void AudioEngine::kick_decoder() {
    {
        std::scoped_lock g(decoder_mutex);
        decoder_kick = true;
    }
    decoder_cv.notify_one();
}

// One read of a file-backed stream into its ring; false when there was no room or nothing more to read.
bool AudioEngine::decode_into_ring(music& mus, double target_rate) {
    const unsigned int channels = static_cast<unsigned int>(mus.file_info.channels);
    const unsigned long long wp = mus.write_pos.load(std::memory_order_relaxed);
    const unsigned long long used = wp - mus.read_pos.load(std::memory_order_acquire);
    if (mus.decoder_eof || mus.ring_frames - used < stream_max_out(mus, target_rate)) {
        return false;
    }

    auto end_of_stream = [&mus] {
        mus.decoder_eof = true;
        mus.eof.store(true, std::memory_order_release);
        return false;
    };

    sf_count_t frames_read = sf_readf_float(mus.file_handle, mus.stream_buffer, mus.buffer_size);
    if (frames_read == 0) {
        if (!mus.loop) {
            return end_of_stream();
        }
        sf_seek(mus.file_handle, 0, SEEK_SET);
        frames_read = sf_readf_float(mus.file_handle, mus.stream_buffer, mus.buffer_size);
        if (mus.resampler) {
            src_reset(mus.resampler);
        }
        if (frames_read == 0) {
            // Empty/broken stream even after seeking to the start -- stop
            return end_of_stream();
        }
    }

    const float* produced = mus.stream_buffer;
    unsigned long long frames = static_cast<unsigned long long>(frames_read);
    if (mus.resampler) {
        double ratio = target_rate / static_cast<double>(mus.file_info.samplerate);
        const long output_budget = static_cast<long>(frames_read * ratio) + 256;

        sf_count_t input_consumed = 0;
        long output_generated = 0;

        while (input_consumed < frames_read && output_generated < output_budget) {
            SRC_DATA src_data;
            src_data.data_in = mus.stream_buffer + input_consumed * channels;
            src_data.input_frames = frames_read - input_consumed;
            src_data.data_out = mus.resample_buffer + output_generated * channels;
            src_data.output_frames = output_budget - output_generated;
            src_data.src_ratio = ratio;
            src_data.end_of_input = 0;

            int error = src_process(mus.resampler, &src_data);
            if (error) {
                spdlog::error("Resampling error for music stream {}: {}", mus.file_path, src_strerror(error));
                return end_of_stream();
            }

            input_consumed += src_data.input_frames_used;
            output_generated += src_data.output_frames_gen;

            if (src_data.input_frames_used == 0 && src_data.output_frames_gen == 0) {
                spdlog::error("Resampler stalled for music stream {}", mus.file_path);
                return end_of_stream();
            }
        }
        produced = mus.resample_buffer;
        frames = static_cast<unsigned long long>(output_generated);
    }

    for (unsigned long long done = 0; done < frames;) {
        const unsigned long long at = (wp + done) % mus.ring_frames;
        const unsigned long long n = std::min(frames - done, mus.ring_frames - at);
        std::memcpy(mus.ring.get() + at * channels, produced + done * channels, n * channels * sizeof(float));
        done += n;
    }
    mus.write_pos.store(wp + frames, std::memory_order_release);
    return true;
}

void AudioEngine::decoder_main() {
    std::vector<std::shared_ptr<music>> local;
    std::unique_lock<std::mutex> lk(decoder_mutex);
    while (decoder_running) {
        local = decoder_streams;
        decoder_kick = false;
        lk.unlock();

        bool busy = false;
        for (auto& mp : local) {
            music& mus = *mp;
            const uint32_t gen = mus.cmd_gen.load(std::memory_order_acquire);
            if (gen != mus.decoder_gen) { // a seek or stop
                sf_seek(mus.file_handle, mus.cmd_source_frame.load(std::memory_order_relaxed), SEEK_SET);
                if (mus.resampler) {
                    src_reset(mus.resampler);
                }
                mus.decoder_gen = gen;
                mus.decoder_eof = false;
                mus.eof.store(false, std::memory_order_relaxed);
                mus.flush_pos.store(mus.write_pos.load(std::memory_order_relaxed), std::memory_order_relaxed);
                mus.ring_gen.store(gen, std::memory_order_release);
                busy = true;
            }
            // a few reads, then the next stream; come back at once while there is room
            for (int k = 0; k < 4 && mus.cmd_gen.load(std::memory_order_relaxed) == gen; k++) {
                if (!decode_into_ring(mus, target_sample_rate)) {
                    break;
                }
                busy = true;
            }
        }
        local.clear(); // an unloaded stream may be destroyed here, off the main thread
        reclaim();

        lk.lock();
        if (!busy && decoder_running && !decoder_kick) {
            decoder_cv.wait_for(lk, std::chrono::milliseconds(5));
        }
    }
}

bool AudioEngine::prepare_music_pcm(const fs::path& file_path, PreparedPCM& out, const std::atomic<bool>& cancelled) {
#ifdef __EMSCRIPTEN__
    (void)file_path;
    (void)out;
    (void)cancelled;
    return false;
#else
    if (cancelled.load(std::memory_order_relaxed)) {
        return false;
    }
    float* data = nullptr;
    sf_count_t frames = 0;
    unsigned rate = 0, channels = 0;
    if (!ffmpeg_decode_float(path_to_string(file_path).c_str(), &data, &frames, &rate, &channels,
                             static_cast<unsigned int>(target_sample_rate), &cancelled)) {
        return false;
    }
    out.data.reset(data);
    out.frames = static_cast<unsigned>(frames);
    out.rate = rate;
    out.channels = static_cast<int>(channels);
    out.source_path = file_path.string();
    return !cancelled.load(std::memory_order_relaxed);
#endif
}

std::string AudioEngine::load_music_stream_prepared(PreparedPCM&& pcm, const std::string& name) {
    if (!pcm.data || pcm.frames == 0 || pcm.channels <= 0) {
        return "";
    }

    auto mus = std::make_shared<music>();
    mus->file_info.channels = pcm.channels;
    mus->file_info.samplerate = static_cast<int>(pcm.rate);
    mus->file_path = pcm.source_path;
    mus->normalization_gain = name == "preview" ? loaded_song_gain(pcm.source_path, pcm.channels) : 1.0f;
    mus->pcm_data = pcm.data.release();
    mus->pcm_total_frames = pcm.frames;
    install_music(name, mus);
    spdlog::info("Loaded prepared music stream: {} ({} frames, {} Hz, {} ch)", name, pcm.frames, pcm.rate,
                 pcm.channels);
    return name;
}

std::string AudioEngine::load_music_stream(const fs::path& file_path, const std::string& name) {
#ifdef SUPPORT_FUMEN
    if (is_bank_file(file_path)) {
        PreparedPCM pcm;
        if (!prepare_nus3bank_pcm(file_path, pcm)) {
            return "";
        }
        return load_music_stream_prepared(std::move(pcm), name);
    }
#endif
    return install_opened_stream(open_music_stream(file_path, name), file_path, name);
}

std::string AudioEngine::install_opened_stream(const std::shared_ptr<music>& mus, const fs::path& file_path,
                                               const std::string& name) {
    if (!mus) {
        return "";
    }
    if (name == "preview") {
        mus->normalization_gain = loaded_song_gain(file_path, static_cast<unsigned int>(mus->file_info.channels));
    }
    install_music(name, mus);
    return name;
}

std::shared_ptr<music> AudioEngine::open_music_stream(const fs::path& file_path, const std::string& name) const {
    try {
        SF_INFO file_info;
        SNDFILE* file = open_sound_file(file_path, file_info);

        if (!file) {
#ifndef __EMSCRIPTEN__ // FFmpeg decodes what libsndfile cannot
            float* ff_data = nullptr;
            sf_count_t ff_frames = 0;
            unsigned int ff_rate = 0, ff_ch = 0;
            std::string path_str2 = path_to_string(file_path);
            if (!ffmpeg_decode_float(path_str2.c_str(), &ff_data, &ff_frames, &ff_rate, &ff_ch,
                                     static_cast<unsigned int>(target_sample_rate))) {
                spdlog::error("Failed to open music file: {} - {} (ffmpeg fallback also failed)", file_path.string(),
                              sf_strerror(nullptr));
                return nullptr;
            }

            if (ff_rate != target_sample_rate) {
                double ratio = target_sample_rate / ff_rate;
                long out_frames = static_cast<long>(ff_frames * ratio) + 1;
                float* rs = new float[out_frames * ff_ch];
                SRC_DATA sd{};
                sd.data_in = ff_data;
                sd.input_frames = ff_frames;
                sd.data_out = rs;
                sd.output_frames = out_frames;
                sd.src_ratio = ratio;
                sd.end_of_input = 1;
                int err = src_simple(&sd, SRC_SINC_FASTEST, static_cast<int>(ff_ch));
                if (err) {
                    delete[] ff_data;
                    delete[] rs;
                    return nullptr;
                }
                delete[] ff_data;
                ff_data = rs;
                ff_frames = sd.output_frames_gen;
                ff_rate = static_cast<unsigned int>(target_sample_rate);
            }

            auto mus = std::make_shared<music>();
            mus->file_info.channels = static_cast<int>(ff_ch);
            mus->file_info.samplerate = static_cast<int>(ff_rate);
            mus->file_path = file_path.string();
            mus->pcm_data = ff_data;
            mus->pcm_total_frames = ff_frames;
            spdlog::debug("Loaded music stream (ffmpeg): {} ({} frames, {} Hz, {} ch)", name, ff_frames, ff_rate,
                          ff_ch);
            return mus;
#else
            spdlog::error("Failed to open music file: {} - {}", file_path.string(), sf_strerror(nullptr));
            return nullptr;
#endif
        }

        auto mus = std::make_shared<music>();
        mus->file_handle = file;
        mus->file_info = file_info;
        mus->file_path = file_path.string();

        mus->buffer_size = 4096; // source frames per decoder read
        mus->stream_buffer = new float[mus->buffer_size * file_info.channels];

        if (file_info.samplerate != target_sample_rate) {
            int error;
            mus->resampler = src_new(SRC_SINC_FASTEST, file_info.channels, &error);
            if (!mus->resampler) {
                spdlog::error("Failed to create resampler for music stream {}: {}", name, src_strerror(error));
                return nullptr; // ~music closes the file
            }

            double ratio = target_sample_rate / file_info.samplerate;
            unsigned int resample_buffer_size = static_cast<unsigned int>(mus->buffer_size * ratio) + 256;
            mus->resample_buffer = new float[resample_buffer_size * file_info.channels];

            spdlog::info("Music stream {} will be resampled from {} Hz to {} Hz", name, file_info.samplerate,
                         target_sample_rate);
        }
        alloc_stream_ring(*mus, target_sample_rate);

        spdlog::debug("Loaded music stream: {} ({} frames, {} Hz, {} channels)", name, file_info.frames,
                      file_info.samplerate, file_info.channels);

        return mus;

    } catch (const std::exception& e) {
        spdlog::error("Error loading music stream {}: {}", file_path.string(), e.what());
        return nullptr;
    }
}

#ifndef __EMSCRIPTEN__
std::string AudioEngine::load_music_stream_memory(const av::AVAudioStream& audio_stream, const std::string& name) {
    try {
        std::vector<uint8_t> encoded = audio_stream.encoded_bytes();
        if (encoded.empty()) {
            spdlog::error("load_music_stream_memory: no audio data for stream '{}'", name);
            return "";
        }

        // the stream lives on the heap, so vio_cursor keeps the address sf_open_virtual stores
        auto mus = std::make_shared<music>();
        mus->memory_buffer = std::make_shared<std::vector<uint8_t>>(std::move(encoded));
        mus->file_path = "<memory:" + name + ">";
        mus->buffer_size = 4096;
        mus->vio_cursor = VirtualFile{mus->memory_buffer, 0};

        // a previous stream of this name goes even if this one fails to open
        if (is_music_stream_valid(name)) {
            unload_music_stream(name);
        }

        SF_VIRTUAL_IO vio{};
        vio.get_filelen = vf_get_filelen;
        vio.seek = vf_seek;
        vio.read = vf_read;
        vio.write = vf_write;
        vio.tell = vf_tell;

        SF_INFO file_info{};

        mus->file_handle = sf_open_virtual(&vio, SFM_READ, &file_info, &mus->vio_cursor);
        if (!mus->file_handle) {
            spdlog::error("load_music_stream_memory: sf_open_virtual failed for '{}': {}", name, sf_strerror(nullptr));
            return "";
        }

        mus->file_info = file_info;
        mus->stream_buffer = new float[mus->buffer_size * file_info.channels];

        if (file_info.samplerate != target_sample_rate) {
            int error;
            mus->resampler = src_new(SRC_SINC_FASTEST, file_info.channels, &error);
            if (!mus->resampler) {
                spdlog::error("Failed to create resampler for memory stream '{}': {}", name, src_strerror(error));
                return "";
            }
            double ratio = target_sample_rate / file_info.samplerate;
            unsigned int resample_buf_size = static_cast<unsigned int>(mus->buffer_size * ratio) + 256;
            mus->resample_buffer = new float[resample_buf_size * file_info.channels];
            spdlog::info("Memory music stream '{}' will be resampled from {} Hz to {} Hz", name, file_info.samplerate,
                         target_sample_rate);
        }
        alloc_stream_ring(*mus, target_sample_rate);

        install_music(name, mus);

        spdlog::debug("Loaded memory music stream: '{}' ({} frames, {} Hz, {} channels)", name, file_info.frames,
                      file_info.samplerate, file_info.channels);
        return name;

    } catch (const std::exception& e) {
        spdlog::error("Error loading memory music stream '{}': {}", name, e.what());
        return "";
    }
}
#endif // __EMSCRIPTEN__

void AudioEngine::play_music_stream(const std::string& name, VolumePreset volume_preset) {
    if (fixed_step::on() && is_music_stream_valid(name)) {
        fixed_step::audio_play(name, true);
    }
    std::shared_ptr<music> mus = find_music(name);
    if (!mus) {
        spdlog::warn("Sound {} not found", name);
        return;
    }
    if (volume_preset != VolumePreset::NONE) {
        mus->category.store(static_cast<uint8_t>(volume_preset),
                            std::memory_order_relaxed); // the mixer applies it live
    }
    if (mus->pcm_data) {
        // the read position of a decoded stream is its current_frame: restart via the mixer
        mus->cmd_out_frame.store(0, std::memory_order_relaxed);
        mus->cmd_gen.fetch_add(1, std::memory_order_release);
    }
    mus->current_frame.store(0, std::memory_order_relaxed);
    mus->is_playing.store(true, std::memory_order_release);
}

float AudioEngine::get_music_time_length(const std::string& name) const {
    std::shared_ptr<music> mus = find_music(name);
    if (mus) {
        if (mus->pcm_data) {
            return static_cast<float>(mus->pcm_total_frames) / static_cast<float>(target_sample_rate);
        }
        // file_info.frames/samplerate are in the source file's own rate --
        // pcm_data above is already resampled to target_sample_rate, but
        // this file-backed stream is not.
        return static_cast<float>(mus->file_info.frames) / static_cast<float>(mus->file_info.samplerate);
    }
    spdlog::warn("Music stream {} not found", name);
    return 0.0f;
}

float AudioEngine::get_music_time_played(const std::string& name) const {
    if (fixed_step::on()) {
        return fixed_step::audio_time(name, true, get_music_time_length(name));
    }
    std::shared_ptr<music> mus = find_music(name);
    if (mus) {
        unsigned long long frame = mus->current_frame.load(std::memory_order_relaxed);
        return static_cast<float>(frame) / static_cast<float>(target_sample_rate);
    }
    spdlog::warn("Music stream {} not found", name);
    return 0.0f;
}

void AudioEngine::set_music_volume(const std::string& name, float volume) {
    std::shared_ptr<music> mus = find_music(name);
    if (mus) {
        mus->volume.store(std::clamp(volume, 0.0f, 1.0f), std::memory_order_relaxed);
        mus->category.store(0, std::memory_order_relaxed);
    } else {
        spdlog::warn("Sound {} not found", name);
    }
}

bool AudioEngine::is_music_stream_valid(const std::string& name) const {
    return find_music(name) != nullptr;
}

bool AudioEngine::is_music_stream_playing(const std::string& name) const {
    if (fixed_step::on()) {
        return is_music_stream_valid(name) && fixed_step::audio_playing(name, true, get_music_time_length(name));
    }
    std::shared_ptr<music> mus = find_music(name);
    if (mus) {
        return mus->is_playing.load(std::memory_order_relaxed);
    }
    spdlog::warn("Sound {} not found", name);
    return false;
}

// Seek command: the decoder (file-backed) or the mixer (decoded) carries it out; until then the
// stream plays nothing and its position stays at out_frame.
static void command_seek(music& mus, long long source_frame, unsigned long long out_frame) {
    mus.cmd_source_frame.store(source_frame, std::memory_order_relaxed);
    mus.cmd_out_frame.store(out_frame, std::memory_order_relaxed);
    mus.current_frame.store(out_frame, std::memory_order_relaxed);
    mus.cmd_gen.fetch_add(1, std::memory_order_release);
}

void AudioEngine::stop_music_stream(const std::string& name) {
    if (fixed_step::on()) {
        fixed_step::audio_stop(name, true);
    }
    std::shared_ptr<music> mus = find_music(name);
    if (!mus) {
        spdlog::warn("Music stream {} not found", name);
        return;
    }
    mus->is_playing.store(false, std::memory_order_release);
    command_seek(*mus, 0, 0);
    if (mus->file_handle) {
        kick_decoder();
    }
}

void AudioEngine::seek_music_stream(const std::string& name, float position) {
    if (fixed_step::on()) {
        fixed_step::audio_seek(name, true, position);
    }
    std::shared_ptr<music> mus = find_music(name);
    if (!mus) {
        spdlog::warn("Music stream {} not found", name);
        return;
    }
    if (mus->file_handle) {
        sf_count_t frame_position = static_cast<sf_count_t>(position * mus->file_info.samplerate);

        frame_position = std::max<sf_count_t>(frame_position, 0);
        if (frame_position >= mus->file_info.frames) {
            frame_position = mus->file_info.frames - 1;
        }
        command_seek(
            *mus, frame_position,
            static_cast<unsigned long long>(std::max(position, 0.0f) * static_cast<float>(target_sample_rate)));
        kick_decoder();
    } else if (mus->pcm_data) {
        unsigned long long frame_pos =
            static_cast<unsigned long long>(std::max(position, 0.0f) * static_cast<float>(target_sample_rate));
        frame_pos = std::min(frame_pos, static_cast<unsigned long long>(mus->pcm_total_frames));
        command_seek(*mus, 0, frame_pos);
    }
}

void AudioEngine::dev_pause_device(bool pause) {
    if (sdl_stream) {
        if (pause) {
            SDL_PauseAudioStreamDevice(sdl_stream);
        } else {
            SDL_ResumeAudioStreamDevice(sdl_stream);
        }
    }
#if defined(YATAIDON_HAS_RTAUDIO)
    if (rt_audio && rt_audio->isStreamOpen()) {
        if (pause && rt_audio->isStreamRunning()) {
            rt_audio->stopStream();
        } else if (!pause && !rt_audio->isStreamRunning()) {
            rt_audio->startStream();
        }
    }
#endif
}

// With the device paused (the selftest mixes on this thread): until each file-backed stream has
// carried out its last command and filled its ring (or reached the end), so the next mix() has
// what the old synchronous reads would have produced.
void AudioEngine::dev_wait_streams() {
    std::vector<std::shared_ptr<music>> streams;
    {
        std::scoped_lock g(music_lock);
        for (auto& [name, mus] : music_streams) {
            if (mus->file_handle) {
                streams.push_back(mus);
            }
        }
    }
    for (auto& mp : streams) {
        music& mus = *mp;
        for (;;) {
            if (mus.ring_gen.load(std::memory_order_acquire) == mus.cmd_gen.load(std::memory_order_acquire)) {
                apply_stream_flush(mus);
                const unsigned long long used =
                    mus.write_pos.load(std::memory_order_acquire) - mus.read_pos.load(std::memory_order_relaxed);
                if (mus.eof.load(std::memory_order_acquire) ||
                    mus.ring_frames - used < stream_max_out(mus, target_sample_rate)) {
                    break;
                }
            }
            kick_decoder();
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    }
}

// Z-DON recording (zdon_record.h): the device is paused and the main thread is the mixer. Waits for what a
// live callback would have had (the streams' rings, the decoded part of each playing long sound), then
// mixes `frames` stereo frames into out.
void AudioEngine::dev_mix_offline(float* out, unsigned int frames) {
    dev_wait_streams();
    const uint32_t n = slot_count.load(std::memory_order_acquire);
    for (SoundId id = 0; id < n; id++) {
        const SoundSlot& snd = *slot_at(id);
        if (!snd.is_playing.load(std::memory_order_acquire)) {
            continue;
        }
        const SoundId owner = snd.owner.load(std::memory_order_acquire);
        const sound* pcm = (owner == kNoSound ? snd : *slot_at(owner)).pcm.load(std::memory_order_acquire);
        if (!pcm || !pcm->decode_job) {
            continue;
        }
        const SoundDecodeJob& job = *pcm->decode_job;
        const double need = snd.current_frame.load(std::memory_order_relaxed) +
                            static_cast<double>(frames) * snd.pitch.load(std::memory_order_relaxed) + 1.0;
        while (!job.done.load(std::memory_order_acquire) && job.frames_ready.load(std::memory_order_acquire) < need) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    mix(out, frames, this);
}

void AudioEngine::dev_wait_decoded(const std::string& name) {
    for (;;) {
        std::shared_ptr<SoundDecodeJob> job;
        with_sound(name, [&job](SoundSlot&, const sound& pcm) { job = pcm.decode_job; }, false);
        if (!job || job->done.load(std::memory_order_acquire)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

AudioEngine audio;
