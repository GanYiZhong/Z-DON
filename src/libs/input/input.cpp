#include "input.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "../../platform/platform.h"
#include "../density.h"
#include "../gfx.h"
#include "../gfx/texture.h"
#include "../math/animation.h"
#include "../profiler.h"
#include "../test_mode.h"
#include "../time.h"
#include "../zdon_online.h"
#include "../zdon_os.h"
#include "early_hit.h"
#include "ime_ui.h"
#include "spdlog/spdlog.h"
#include "zdon_usio_detect.h"

#if defined(YATAIDON_HAS_MIDI)
#include <libremidi/libremidi.hpp>
#ifdef _WIN32
#include <roapi.h>
#endif
#endif

// Only Windows has a platform-specific keyboard helper that input.cpp still calls
// directly: win32_is_key_down_native (native key state).
#include "../../platform/platform_windows.h"
#include "../gfx/camera_utils.h"
#include "../gfx/sdl_compat.h"
#include "../gfx/text.h"
#include "../screen.h"
std::atomic<bool> input_thread_running{true};
std::thread input_thread;

static std::atomic<double> last_input_ms{0.0};

static std::unordered_map<SDL_JoystickID, SDL_Joystick*> sdl_joysticks;
// Joysticks with an SDL gamepad mapping, ordered by id; position is the slot in previous_gamepad_states.
static std::map<SDL_JoystickID, SDL_Gamepad*> sdl_gamepads;
// keyed by joy_id * 256 + button_index
static std::unordered_map<int64_t, bool> sdl_prev_button;
// keyed by joy_id * 256 + axis_index
static std::unordered_map<int64_t, float> sdl_prev_axis;
static bool sdl_joysticks_init_done = false;

static void refresh_sdl_joysticks() {
    bool& init_done = sdl_joysticks_init_done;
    if (!init_done) {
        if (!SDL_InitSubSystem(SDL_INIT_JOYSTICK)) {
            spdlog::error("Failed to init SDL joystick subsystem: {}", SDL_GetError());
            return; // retry on the next call instead of latching a failed init
        }
        init_done = true;
    }

    int count = 0;
    SDL_JoystickID* ids = SDL_GetJoysticks(&count);
    std::unordered_set<SDL_JoystickID> current(ids, ids + count);

    for (auto it = sdl_joysticks.begin(); it != sdl_joysticks.end();) {
        if (!current.contains(it->first)) {
            SDL_CloseJoystick(it->second);
            it = sdl_joysticks.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = sdl_gamepads.begin(); it != sdl_gamepads.end();) {
        if (!current.contains(it->first)) {
            SDL_CloseGamepad(it->second);
            it = sdl_gamepads.erase(it);
        } else {
            ++it;
        }
    }

    for (int i = 0; i < count; i++) {
        if (SDL_IsGamepad(ids[i])) {
            if (!sdl_gamepads.contains(ids[i])) {
                SDL_Gamepad* gp = SDL_OpenGamepad(ids[i]);
                if (gp) {
                    sdl_gamepads[ids[i]] = gp;
                    spdlog::info("Gamepad: opened '{}' (id {})", SDL_GetGamepadName(gp), static_cast<int>(ids[i]));
                }
            }
            continue;
        }
        if (!sdl_joysticks.contains(ids[i])) {
            SDL_Joystick* joy = SDL_OpenJoystick(ids[i]);
            if (joy) {
                sdl_joysticks[ids[i]] = joy;
                spdlog::info("Joystick fallback: opened '{}' (id {})", SDL_GetJoystickName(joy),
                             static_cast<int>(ids[i]));
            }
        }
    }

    SDL_free(ids);
}

// Not exposed in input.h: every access must go through check_key_pressed/
// clear_input_buffers below, which hold input_mutex --
// keeping these file-local prevents external code from touching the
// containers without the lock.
static std::mutex input_mutex;
static std::unordered_multimap<int, float> pressed_keys;

static const int TOUCH_L_KAT = 40001;
static const int TOUCH_R_KAT = 40002;
static const int TOUCH_L_DON = 40003;
static const int TOUCH_R_DON = 40004;

static std::unordered_map<SDL_FingerID, int> touch_id_to_vkey;
static std::optional<Vec2> last_touch_tap;
static std::optional<TouchPointer> touch_pointer;
static std::optional<SDL_FingerID> touch_pointer_id;
static std::optional<Rect> back_button_hit; // 0..1 across the window, set while the button is drawn

std::atomic<bool> touch_drum_pressed{false};

// Track if touch drum is enabled (drawing + input, controlled by screens)
static std::atomic<bool> touch_drum_enabled{true};
static std::atomic<bool> drum_on_second_screen{false};
static std::atomic<bool> touch_taps_as_drum{false};

void set_touch_taps_as_drum(bool enabled) {
    touch_taps_as_drum.store(enabled, std::memory_order_relaxed);
}

void set_touch_drum_enabled(bool enabled) {
    touch_drum_enabled.store(enabled, std::memory_order_relaxed);
}

static std::array<bool, SDL_SCANCODE_COUNT> previous_key_states{};
static std::array<std::array<bool, 19>, 4> previous_gamepad_states{};

// Gamepad/joystick buttons and axes are folded into the key space at these
// offsets (config stores the bare button number).
static constexpr int GAMEPAD_VKEY_BASE = 10000;
static constexpr int AXIS_VKEY_BASE = 20000;
static std::atomic<int> last_gamepad_vkey{0};
// set_keyboard_visible started SDL's on-screen keyboard (only where the platform has one)
static std::atomic<bool> screen_keyboard_started{false};
// The OS dismissed the on-screen keyboard / the touch Back button was tapped; poll_text_edit consumes them
static std::atomic<bool> text_edit_keyboard_hidden{false};
static std::atomic<bool> text_edit_back_tapped{false};
// Each gamepad press is also reported once per pad slot, so 2P can tell the pads apart.
static constexpr int PAD_SLOT_VKEY_BASE = 50000;
static constexpr int pad_slot_key(int slot, int button) {
    return PAD_SLOT_VKEY_BASE + slot * 100 + button;
}

// A shared key and its per-slot key report one press: consuming either consumes both.
static void consume_pad_alias(int key) {
    if (key > GAMEPAD_VKEY_BASE && key <= GAMEPAD_VKEY_BASE + 18) {
        for (int slot = 0; slot < 4; ++slot) {
            if (auto alias = pressed_keys.find(pad_slot_key(slot, key - GAMEPAD_VKEY_BASE));
                alias != pressed_keys.end()) {
                pressed_keys.erase(alias);
                return;
            }
        }
    } else if (key >= PAD_SLOT_VKEY_BASE && key < pad_slot_key(4, 0)) {
        const int button = (key - PAD_SLOT_VKEY_BASE) % 100;
        if (button >= 1 && button <= 18) {
            if (auto alias = pressed_keys.find(GAMEPAD_VKEY_BASE + button); alias != pressed_keys.end()) {
                pressed_keys.erase(alias);
            }
        }
    }
}

// Pads keep the slot they were first seen in, so P1/P2 don't swap when another reconnects.
class ControllerSlots {
    std::array<int, 4> ids{-1, -1, -1, -1};

public:
    void update(std::span<const int> connected) {
        for (auto& id : ids) {
            if (std::ranges::find(connected, id) == connected.end()) {
                id = -1;
            }
        }
        for (int id : connected) {
            if (slot(id) >= 0) {
                continue;
            }
            auto empty = std::ranges::find(ids, -1);
            if (empty != ids.end()) {
                *empty = id;
            }
        }
    }
    int slot(int id) const {
        auto found = id < 0 ? ids.end() : std::ranges::find(ids, id);
        return found == ids.end() ? -1 : static_cast<int>(found - ids.begin());
    }
    int device(int slot) const { return ids[slot]; }
    int count() const {
        return static_cast<int>(std::ranges::count_if(ids, [](int id) { return id >= 0; }));
    }
};
static ControllerSlots controller_slots;     // input thread only
static std::atomic<int> slotted_gamepads{0}; // controller_slots.count(), for the game thread

static bool is_gameplay_screen(std::string_view screen) {
    return screen == "GAME" || screen == "GAME_2P" || screen == "WAIWAI_GAME" || screen == "GAME_DAN" ||
           screen == "GAME_PRACTICE" || screen == "AI_GAME" || screen == "BATTLE_GAME" || screen == "INPUT_TEST" ||
           screen == "INPUT_CALI" || screen == "TUTORIAL";
}

// With two pads in 2P, pad 1 plays P1 and pad 2 plays P2 even when their bindings overlap.
// One pad keeps the shared behaviour, so a single controller can still be split between players.
static bool separate_players() {
    if (global_data.zdon_ai.active || zdon_online.active()) {
        return false; // one player at the drum: whichever controller they use
    }
    return (global_data.current_screen == "GAME_2P" || global_data.current_screen == "WAIWAI_GAME") &&
           slotted_gamepads.load(std::memory_order_relaxed) >= 2;
}

// Optional fixed gamepad layout for menus (keys.gamepad_menu_layout): D-pad/shoulders move,
// South confirms, East/touchpad go back, Start restarts. It replaces the drum bindings in menus,
// where pads whose drum layout uses the face buttons would otherwise confirm and go back at once.
enum class MenuAction {
    None,
    Left,
    Right,
    Confirm
};
static constexpr int PAD_EAST = 6, PAD_START = 15, PAD_TOUCHPAD = 18;
static constexpr MenuAction menu_action(int button) {
    switch (button) {
    case 1:
    case 4:
    case 9:
        return MenuAction::Left;
    case 2:
    case 3:
    case 11:
        return MenuAction::Right;
    case 7:
        return MenuAction::Confirm;
    default:
        return MenuAction::None;
    }
}

static bool uses_menu_layout() {
    return global_data.config && global_data.config->keys.gamepad_menu_layout &&
           !is_gameplay_screen(global_data.current_screen);
}

static bool menu_layout_pressed(MenuAction action, PlayerNum player, float* strength) {
    if (player != PlayerNum::ALL && player != PlayerNum::P1 && player != PlayerNum::P2) {
        return false;
    }
    const int first_slot = player == PlayerNum::P2 ? 1 : 0;
    const int end_slot = player == PlayerNum::ALL ? 4 : first_slot + 1;
    for (int slot = first_slot; slot < end_slot; ++slot) {
        for (int button = 1; button <= 18; ++button) {
            if (menu_action(button) == action && check_key_pressed(pad_slot_key(slot, button), strength)) {
                return true;
            }
        }
    }
    // Unassigned menu actions also accept injected/unmapped controller input.
    // Explicit player checks must retain identity, especially for joining P2.
    if (player == PlayerNum::ALL) {
        for (int button = 1; button <= 18; ++button) {
            if (menu_action(button) == action && check_key_pressed(GAMEPAD_VKEY_BASE + button, strength)) {
                return true;
            }
        }
    }
    return false;
}

bool is_input_key_pressed(const std::vector<int>& keys, const std::vector<int>& gamepad_buttons, float* strength) {

    for (int key : keys) {
        if (check_key_pressed(key, strength)) {
            return true;
        }
    }

    return std::ranges::any_of(
        gamepad_buttons, [strength](int button) { return check_key_pressed(GAMEPAD_VKEY_BASE + button, strength); });
}

static bool player_input_pressed(const std::vector<int>& keys, const std::vector<int>& buttons, PlayerNum player,
                                 float* strength) {
    if (separate_players()) {
        for (int key : keys) {
            if (check_key_pressed(key, strength)) {
                return true;
            }
        }
        const int slot = player == PlayerNum::P2 ? 1 : 0;
        return std::ranges::any_of(
            buttons, [slot, strength](int button) { return check_key_pressed(pad_slot_key(slot, button), strength); });
    }
    return is_input_key_pressed(keys, buttons, strength);
}

static bool keys_held(const std::vector<int>& keys, const std::vector<int>& pad, PlayerNum player) {
    for (int k : keys) {
        if (k >= 0 && k < std::ssize(previous_key_states) && previous_key_states[k]) {
            return true;
        }
    }
    for (int b : pad) {
        if (b < 1 || b > 18) {
            continue;
        }
        if (separate_players()) {
            if (previous_gamepad_states[player == PlayerNum::P2 ? 1 : 0][b]) {
                return true;
            }
            continue;
        }
        for (auto& g : previous_gamepad_states) {
            if (g[b]) {
                return true;
            }
        }
    }
    return false;
}

bool is_kat_held(bool left, PlayerNum player_num) {
    const auto& c = *global_data.config;
    bool p1 = player_num == PlayerNum::P1 || player_num == PlayerNum::ALL;
    bool p2 = player_num == PlayerNum::P2 || player_num == PlayerNum::ALL;
    return (p1 && keys_held(left ? c.keys_1p.left_kat : c.keys_1p.right_kat,
                            left ? c.gamepad_1p.left_kat : c.gamepad_1p.right_kat, PlayerNum::P1)) ||
           (p2 && keys_held(left ? c.keys_2p.left_kat : c.keys_2p.right_kat,
                            left ? c.gamepad_2p.left_kat : c.gamepad_2p.right_kat, PlayerNum::P2));
}

struct DrumInput {
    std::vector<int> DrumBindings::* member;
    int touch_key;
    MenuAction menu_action;
};

static constexpr DrumInput drum_inputs[] = {
    {&DrumBindings::left_kat, TOUCH_L_KAT, MenuAction::Left},
    {&DrumBindings::left_don, TOUCH_L_DON, MenuAction::Confirm},
    {&DrumBindings::right_don, TOUCH_R_DON, MenuAction::Confirm},
    {&DrumBindings::right_kat, TOUCH_R_KAT, MenuAction::Right},
};

static bool drum_input_pressed(const DrumInput& input, PlayerNum player_num, float* strength) {
    if (player_num == PlayerNum::ALL && separate_players()) {
        return drum_input_pressed(input, PlayerNum::P1, strength) || drum_input_pressed(input, PlayerNum::P2, strength);
    }

    if (uses_menu_layout()) {
        return menu_layout_pressed(input.menu_action, player_num, strength);
    }

    if (player_num != PlayerNum::P1 && player_num != PlayerNum::P2 && player_num != PlayerNum::ALL) {
        return false;
    }

    const auto& c = *global_data.config;
    const auto member = input.member;

    if (player_num == PlayerNum::P1) {
        return player_input_pressed(c.keys_1p.*member, c.gamepad_1p.*member, PlayerNum::P1, strength) ||
               check_key_pressed(input.touch_key, strength);
    }
    if (player_num == PlayerNum::P2) {
        return player_input_pressed(c.keys_2p.*member, c.gamepad_2p.*member, PlayerNum::P2, strength);
    }

    std::vector<int> keys = c.keys_1p.*member;
    const auto& keys_2p = c.keys_2p.*member;
    keys.insert(keys.end(), keys_2p.begin(), keys_2p.end());

    std::vector<int> gamepad_buttons = c.gamepad_1p.*member;
    const auto& gp2 = c.gamepad_2p.*member;
    gamepad_buttons.insert(gamepad_buttons.end(), gp2.begin(), gp2.end());

    return is_input_key_pressed(keys, gamepad_buttons, strength) || check_key_pressed(input.touch_key, strength);
}

bool is_l_don_pressed(PlayerNum player_num, float* strength) {
    return drum_input_pressed(drum_inputs[1], player_num, strength);
}

bool is_r_don_pressed(PlayerNum player_num, float* strength) {
    return drum_input_pressed(drum_inputs[2], player_num, strength);
}

bool menu_left_pressed(PlayerNum p) {
    return is_l_kat_pressed(p) || (p != PlayerNum::P2 && key_pressed(SDL_SCANCODE_LEFT));
}

bool menu_right_pressed(PlayerNum p) {
    return is_r_kat_pressed(p) || (p != PlayerNum::P2 && key_pressed(SDL_SCANCODE_RIGHT));
}

bool menu_confirm_pressed(PlayerNum p) {
    return is_l_don_pressed(p) || is_r_don_pressed(p) || (p != PlayerNum::P2 && key_pressed(SDL_SCANCODE_RETURN));
}

bool is_l_kat_pressed(PlayerNum player_num, float* strength) {
    return drum_input_pressed(drum_inputs[0], player_num, strength);
}

bool is_r_kat_pressed(PlayerNum player_num, float* strength) {
    return drum_input_pressed(drum_inputs[3], player_num, strength);
}

static float touch_drum_size() {
    return std::clamp(global_data.config->general.touch_drum_size, 0.25f, 2.0f);
}

static int touch_quadrant_vkey(Vec2 pos, int sw, int sh) {
    bool left = pos.x < sw / 2.0f;
    bool top = pos.y < sh / 2.0f;
    if (top) {
        return left ? TOUCH_L_KAT : TOUCH_R_KAT;
    }

    float render_scale =
        std::min(static_cast<float>(sw) / tex.screen_width, static_cast<float>(sh) / tex.screen_height);
    float cx = sw * 0.5f;
    float cy = sh * 0.5f + tex.screen_height * render_scale * 0.5f;

    float rx = tex.screen_width * 0.262f * render_scale * touch_drum_size();
    float ry = tex.screen_width * 0.242f * render_scale * touch_drum_size();

    float nx = (pos.x - cx) / rx;
    float ny = (pos.y - cy) / ry;
    bool in_drum = (nx * nx + ny * ny) <= 1.0f;
    if (in_drum) {
        return left ? TOUCH_L_DON : TOUCH_R_DON;
    }
    return left ? TOUCH_L_KAT : TOUCH_R_KAT;
}

// Second screen: the drum's bottom centre sits on the screen's bottom edge, as large as the screen allows.
static float second_drum_zoom(int sw, int sh) {
    const auto w = static_cast<float>(tex.screen_width);
    return std::min(static_cast<float>(sw) / (w * 0.6f), static_cast<float>(sh) / (w * 0.25f));
}

static int second_screen_vkey(Vec2 pos, int sw, int sh) {
    const float zoom = second_drum_zoom(sw, sh);
    const float nx = (pos.x - sw * 0.5f) / (tex.screen_width * 0.262f * zoom);
    const float ny = (pos.y - static_cast<float>(sh)) / (tex.screen_width * 0.242f * zoom);
    const bool left = pos.x < sw * 0.5f;
    if (nx * nx + ny * ny <= 1.0f) {
        return left ? TOUCH_L_DON : TOUCH_R_DON;
    }
    return left ? TOUCH_L_KAT : TOUCH_R_KAT;
}

// A drum on a dual-screen device's second screen is always on: that screen is only ever the drum, so the
// per-screen touch modes (hidden drum, taps, gestures) leave it alone.
static bool touch_drum_accepts() {
    return global_data.config && global_data.config->general.touch_input &&
           (touch_drum_enabled.load(std::memory_order_relaxed) ||
            drum_on_second_screen.load(std::memory_order_relaxed));
}

static void press_touch(SDL_FingerID id, int vkey) {
    if (!touch_id_to_vkey.try_emplace(id, vkey).second) {
        return;
    }
    touch_drum_pressed.store(true, std::memory_order_relaxed);
    last_input_ms.store(get_current_ms(), std::memory_order_relaxed);
    pressed_keys.emplace(vkey, 1.0f);
}

static void release_touch(SDL_FingerID id) {
    auto it = touch_id_to_vkey.find(id);
    if (it != touch_id_to_vkey.end()) {
        touch_id_to_vkey.erase(it);
    }
    touch_drum_pressed.store(!touch_id_to_vkey.empty(), std::memory_order_relaxed);
}

void push_second_screen_touch(bool down, int id, float x, float y, int w, int h) {
    if (is_input_locked()) {
        return;
    }
    const SDL_FingerID key = (SDL_FingerID{1} << 63) | static_cast<uint32_t>(id); // apart from SDL's finger ids
    std::scoped_lock lock(input_mutex);
    if (!down) {
        release_touch(key);
    } else if (touch_drum_accepts()) {
        press_touch(key, second_screen_vkey({x, y}, w, h));
    }
}

static bool touch_watch_registered = false;

static int char_to_raylib_key(unsigned char c) {
    if (c >= 'a' && c <= 'z') {
        return c - 32;
    }
    if (c >= 32 && c <= 96) {
        return c;
    }
    return 0;
}

#if defined(__linux__) && !defined(__ANDROID__)
static bool handle_linux_text_input(SDL_Event* event) {
    if (is_input_locked()) {
        return false;
    }
    if (event->type != SDL_EVENT_TEXT_INPUT || !event->text.text) {
        return false;
    }

    const auto* key_state = SDL_GetKeyboardState(nullptr);
    std::scoped_lock lock(input_mutex);
    for (const char* p = event->text.text; *p; p++) {
        unsigned char c = static_cast<unsigned char>(*p);
        int key = char_to_raylib_key(c);
        if (!key) {
            continue;
        }
        SDL_Keycode keycode = (c >= 'A' && c <= 'Z') ? (c + 32) : c;
        SDL_Keymod mod = SDL_KMOD_NONE;
        SDL_Scancode sc = SDL_GetScancodeFromKey(keycode, &mod);
        if (sc != SDL_SCANCODE_UNKNOWN && key_state && key_state[sc]) {
            continue;
        }
        pressed_keys.emplace(key, 1.0f);
    }
    return true;
}
#endif

static YD_EventFilterRet SDLCALL touch_event_watch(void* /*userdata*/, SDL_Event* event) {
    if (is_input_locked()) {
        return true;
    }

#if defined(__linux__) && !defined(__ANDROID__)
    if (handle_linux_text_input(event)) {
        return true;
    }
#endif

    if (event->type == SDL_EVENT_KEY_DOWN && yd_key_scancode(*event) == SDL_SCANCODE_AC_BACK) {
        std::scoped_lock lock(input_mutex);
        pressed_keys.emplace(SDL_SCANCODE_ESCAPE, 1.0f);
        return false;
    }
    if (event->type == SDL_EVENT_KEY_UP && yd_key_scancode(*event) == SDL_SCANCODE_AC_BACK) {
        return false;
    }

    if (event->type == SDL_EVENT_FINGER_DOWN) {
        if (drum_on_second_screen.load(std::memory_order_relaxed)) {
            return true;
        }
        {
            std::scoped_lock lock(input_mutex);
            const float fx = event->tfinger.x;
            const float fy = event->tfinger.y;
            if (const auto& hit = back_button_hit; hit && global_data.config && fx >= hit->x &&
                                                   fx < hit->x + hit->width && fy >= hit->y &&
                                                   fy < hit->y + hit->height) {
                pressed_keys.emplace(global_data.config->keys.back_key, 1.0f);
                text_edit_back_tapped.store(true, std::memory_order_relaxed);
                return true;
            }
            // The OS keyboard swallows its own taps, so any touch reaching us is outside it.
            if (screen_keyboard_started.load(std::memory_order_relaxed)) {
                text_edit_keyboard_hidden.store(true, std::memory_order_relaxed);
            }
            last_touch_tap = Vec2{event->tfinger.x, event->tfinger.y};
            touch_pointer_id = yd_finger_id(*event);
            touch_pointer = TouchPointer{*last_touch_tap, *last_touch_tap, true};
        }
        if (!touch_drum_accepts() && touch_taps_as_drum.load(std::memory_order_relaxed)) {
            const int vkey = event->tfinger.x < 1.0f / 3.0f    ? TOUCH_L_KAT
                             : event->tfinger.x >= 2.0f / 3.0f ? TOUCH_R_KAT
                                                               : TOUCH_L_DON;
            std::scoped_lock lock(input_mutex);
            pressed_keys.emplace(vkey, 1.0f);
            return true;
        }
        if (!touch_drum_accepts() || drum_on_second_screen.load(std::memory_order_relaxed)) {
            return true;
        }
        SDL_FingerID id = yd_finger_id(*event);
        std::scoped_lock lock(input_mutex);
        if (!touch_id_to_vkey.contains(id)) {
            int sw = get_screen_width();
            int sh = get_screen_height();
            Vec2 pos = {event->tfinger.x * sw, event->tfinger.y * sh};
            press_touch(id, touch_quadrant_vkey(pos, sw, sh));
        }
    } else if (event->type == SDL_EVENT_FINGER_MOTION) {
        std::scoped_lock lock(input_mutex);
        if (touch_pointer && touch_pointer_id == yd_finger_id(*event)) {
            touch_pointer->pos = {event->tfinger.x, event->tfinger.y};
        }
    } else if (event->type == SDL_EVENT_FINGER_UP || event->type == SDL_EVENT_FINGER_CANCELED) {
        std::scoped_lock lock(input_mutex);
        release_touch(yd_finger_id(*event));
        if (touch_pointer && touch_pointer_id == yd_finger_id(*event)) {
            touch_pointer->pos = {event->tfinger.x, event->tfinger.y};
            touch_pointer->down = false;
            touch_pointer_id.reset();
        }
    }
    return true;
}

std::optional<Vec2> take_touch_tap() {
    std::scoped_lock lock(input_mutex);
    return std::exchange(last_touch_tap, std::nullopt);
}

std::optional<TouchPointer> take_touch_pointer() {
    std::scoped_lock lock(input_mutex);
    if (touch_pointer && !touch_pointer->down) {
        return std::exchange(touch_pointer, std::nullopt);
    }
    return touch_pointer;
}

void clear_touch_pointer() {
    std::scoped_lock lock(input_mutex);
    touch_pointer.reset();
    touch_pointer_id.reset();
}

static void draw_drum_texture(float size, double fade) {
    if (!touch_drum_accepts()) {
        return;
    }

    auto* touch_drum_resize = static_cast<TextureResizeAnimation*>(global_tex.get_animation(66));
    if (!touch_drum_resize) {
        return;
    }

    if (!touch_drum_resize->isStarted()) {
        touch_drum_resize->start();
    }
    if (touch_drum_pressed.exchange(false, std::memory_order_relaxed)) {
        touch_drum_resize->restart();
    }
    touch_drum_resize->update(get_current_ms());
    const float scale = touch_drum_resize->attribute * size;
    float y_fix = 0.0f;
    auto drum_it = global_tex.textures.find("overlay/touch_drum");
    if (drum_it != global_tex.textures.end()) {
        y_fix = drum_it->second->height * 0.5f * (1.0f - scale);
    }
    global_tex.draw_texture(global_tex.get_texture("overlay/touch_drum"),
                            {.scale = scale, .center = true, .y = y_fix, .fade = fade});
}

// The camera works in render pixels, which differ from window units on high-density displays.
Vec2 touch_to_world(Vec2 normalized) {
    return get_screen_to_world_2d(
        {normalized.x * static_cast<float>(get_render_width()), normalized.y * static_cast<float>(get_render_height())},
        compute_camera2d(tex.screen_width, tex.screen_height));
}

std::optional<TouchPointer> take_touch_pointer_world() {
    auto pointer = take_touch_pointer();
    if (!pointer) {
        return std::nullopt;
    }
    pointer->start = touch_to_world(pointer->start);
    pointer->pos = touch_to_world(pointer->pos);
    return pointer;
}

bool touch_is_tap(const TouchPointer& pointer) {
    static constexpr float TAP_SLOP_BASE = 20.0f;
    return !pointer.down && std::hypot(pointer.pos.x - pointer.start.x, pointer.pos.y - pointer.start.y) <=
                                TAP_SLOP_BASE * tex.screen_scale;
}

void press_touch_drum(Vec2 world) {
    const float third = tex.screen_width / 3.0f;
    const int vkey = world.x < third ? TOUCH_L_KAT : world.x >= 2.0f * third ? TOUCH_R_KAT : TOUCH_L_DON;
    std::scoped_lock lock(input_mutex);
    pressed_keys.emplace(vkey, 1.0f);
}

void poll_touch_drum_taps() {
    if (const auto touch = take_touch_pointer_world(); touch && touch_is_tap(*touch)) {
        press_touch_drum(touch->start);
    }
}

// 1280x720 canvas values like the skins. Top right stays clear of the landscape notch, which sits mid-side.
static constexpr float BACK_WIDTH_BASE = 150.0f;
static constexpr float BACK_HEIGHT_BASE = 52.0f;
static constexpr float BACK_MARGIN_BASE = 20.0f;
static constexpr float BACK_FONT_BASE = 30.0f;
static constexpr float BACK_LINE_BASE = 3.0f;

static void draw_touch_back_button() {
    if (!platform_touch_back_button()) {
        return;
    }
    const float s = tex.screen_scale;
    const Rect rect{(tex.screen_width - (BACK_WIDTH_BASE * s)) / 2.0f, BACK_MARGIN_BASE * s, BACK_WIDTH_BASE * s,
                    BACK_HEIGHT_BASE * s};
    draw_rectangle_rounded(rect, 1.0f, 16, fade(Color::BLACK, 0.7f));
    draw_rectangle_rounded_lines_ex(rect, 1.0f, 16, BACK_LINE_BASE * s, Color::WHITE);

    const char* label = "Back";
    const float size = std::floor(BACK_FONT_BASE * s);
    const Font font = font_manager.get_font(label, static_cast<int>(size));
    const Vec2 text_size = measure_text_ex(font, label, size, 1);
    const Vec2 pos{rect.x + ((rect.width - text_size.x) / 2.0f), rect.y + ((rect.height - text_size.y) / 2.0f)};
    const float outline = 2.0f * s;
    for (const float dx : {-outline, 0.0f, outline}) {
        for (const float dy : {-outline, 0.0f, outline}) {
            draw_text_ex(font, label, {pos.x + dx, pos.y + dy}, size, 1, Color::BLACK);
        }
    }
    draw_text_ex(font, label, pos, size, 1, Color::WHITE);

    const auto sw = static_cast<float>(get_render_width());
    const auto sh = static_cast<float>(get_render_height());
    const float left = static_cast<float>(virtual_to_screen_x(rect.x)) / sw;
    const float top = static_cast<float>(virtual_to_screen_y(rect.y)) / sh;
    const Rect hit{left, top, (static_cast<float>(virtual_to_screen_x(rect.x + rect.width)) / sw) - left,
                   (static_cast<float>(virtual_to_screen_y(rect.y + rect.height)) / sh) - top};
    std::scoped_lock lock(input_mutex);
    back_button_hit = hit;
}

void draw_touch_drum(Camera2D camera) {
    draw_touch_back_button();
    const bool second = begin_second_screen();
    drum_on_second_screen.store(second, std::memory_order_relaxed);
    if (!second) {
        draw_drum_texture(touch_drum_size(), 0.5);
        return;
    }
    const auto sw = static_cast<float>(get_render_width());
    const auto sh = static_cast<float>(get_render_height());
    if (auto bg = global_tex.textures.find("overlay/touch_bg"); bg != global_tex.textures.end()) {
        const auto bw = static_cast<float>(bg->second->width);
        const auto bh = static_cast<float>(bg->second->height);
        begin_mode_2d({{sw * 0.5f, sh * 0.5f}, {bw * 0.5f, bh * 0.5f}, 0.0f, std::max(sw / bw, sh / bh)});
        global_tex.draw_texture(bg->second.get());
    }
    const float zoom = second_drum_zoom(static_cast<int>(sw), static_cast<int>(sh));
    begin_mode_2d({{sw * 0.5f, sh}, {tex.screen_width * 0.5f, static_cast<float>(tex.screen_height)}, 0.0f, zoom});
    draw_drum_texture(1.0f, 1.1);
    end_second_screen();
    begin_mode_2d(camera);
}

void poll_touch_once() {
    if (!touch_watch_registered) {
        SDL_AddEventWatch(touch_event_watch, nullptr);
        touch_watch_registered = true;
    }
}

// Scan all keyboard keys once and push press/release events.
// Used by the polling thread on desktop and called directly per-frame on web.
// Z-DON: the hit sound and press time on this thread (early_hit.h)
namespace {
    constexpr double kEarlyHitStaleMs =
        250.0; // a lane that has not ticked for this long is paused or gone (not just a stall)
    constexpr double kEarlyHitPendingMs = 250.0; // a press nobody claimed by then went elsewhere (a menu)
    constexpr size_t kEarlyHitMaxPending = 16;

    struct EarlyHitKey {
        int vkey;
        int pad;
        int drum = 0; // whose bindings (0 = 1P's, 1 = 2P's): one player on both drums has two locks
    };
    struct EarlyHitOwner {
        double last_tick_ms = -1e18;
        PlayerNum sound_player = PlayerNum::ALL;
        SoundId don = kNoSound;
        SoundId kat = kNoSound;
        bool play_sound = false;
        bool key_lock = false;
        std::array<zdon_usio::DrumLock, 2> lock; // by drum
        std::vector<EarlyHitKey> keys;
        std::array<std::deque<double>, EARLY_HIT_PAD_COUNT> pending;
    };
    std::mutex early_hit_mutex;
    std::array<EarlyHitOwner, 8> early_hit_owners; // by PlayerNum, so P1's bindings are tried before P2's
    std::atomic<double> early_hit_last_tick{-1e18};

    void early_hit_add_keys(EarlyHitOwner& owner, int pad, const std::vector<int>& keys,
                            const std::vector<int>& buttons, int slot, bool separate) {
        for (int key : keys) {
            if (key != 0) {
                owner.keys.push_back({key, pad, slot});
            }
        }
        for (int button : buttons) {
            owner.keys.push_back({separate ? pad_slot_key(slot, button) : GAMEPAD_VKEY_BASE + button, pad, slot});
        }
    }

    void early_hit_rebuild_keys(EarlyHitOwner& owner, PlayerNum input_player) {
        owner.keys.clear();
        const auto& c = *global_data.config;
        const bool separate = separate_players();
        if (input_player == PlayerNum::P1 || input_player == PlayerNum::ALL) {
            early_hit_add_keys(owner, EARLY_HIT_L_DON, c.keys_1p.left_don, c.gamepad_1p.left_don, 0, separate);
            early_hit_add_keys(owner, EARLY_HIT_R_DON, c.keys_1p.right_don, c.gamepad_1p.right_don, 0, separate);
            early_hit_add_keys(owner, EARLY_HIT_L_KAT, c.keys_1p.left_kat, c.gamepad_1p.left_kat, 0, separate);
            early_hit_add_keys(owner, EARLY_HIT_R_KAT, c.keys_1p.right_kat, c.gamepad_1p.right_kat, 0, separate);
        }
        if (input_player == PlayerNum::P2 || input_player == PlayerNum::ALL) {
            early_hit_add_keys(owner, EARLY_HIT_L_DON, c.keys_2p.left_don, c.gamepad_2p.left_don, 1, separate);
            early_hit_add_keys(owner, EARLY_HIT_R_DON, c.keys_2p.right_don, c.gamepad_2p.right_don, 1, separate);
            early_hit_add_keys(owner, EARLY_HIT_L_KAT, c.keys_2p.left_kat, c.gamepad_2p.left_kat, 1, separate);
            early_hit_add_keys(owner, EARLY_HIT_R_KAT, c.keys_2p.right_kat, c.gamepad_2p.right_kat, 1, separate);
        }
    }

    // Drops the presses (keyboard, pads, MIDI) that fall in their lane's lockout. The keys of one poll are tried dons
    // first, so of keys that went down together the don counts.
    void key_lock_filter(std::vector<int>& pressed) {
        const double now = get_current_ms();
        if (pressed.empty() || now - early_hit_last_tick.load(std::memory_order_relaxed) > kEarlyHitStaleMs) {
            return;
        }
        std::scoped_lock lock(early_hit_mutex);
        static const bool log_drops = std::getenv("YATAIDON_INPUT_STATS") != nullptr;
        std::vector<int> dropped;
        for (const bool don_turn : {true, false}) {
            for (int vkey : pressed) {
                for (EarlyHitOwner& owner : early_hit_owners) {
                    if (now - owner.last_tick_ms > kEarlyHitStaleMs) {
                        continue;
                    }
                    auto key = std::ranges::find(owner.keys, vkey, &EarlyHitKey::vkey);
                    if (key == owner.keys.end()) {
                        continue;
                    }
                    const bool don = key->pad == EARLY_HIT_L_DON || key->pad == EARLY_HIT_R_DON;
                    if (owner.key_lock && don == don_turn &&
                        !owner.lock[key->drum].take(zdon_usio::DrumLock::frame_at(now), don)) {
                        dropped.push_back(vkey);
                        if (log_drops) {
                            spdlog::info("[lock] {} {} ignored at {:.1f}", don ? "don" : "kat", vkey, now);
                        }
                        // a pad's button is in the list twice, by itself and by slot: one press
                        if (vkey > GAMEPAD_VKEY_BASE && vkey <= GAMEPAD_VKEY_BASE + 18) {
                            for (int slot = 0; slot < 4; slot++) {
                                dropped.push_back(pad_slot_key(slot, vkey - GAMEPAD_VKEY_BASE));
                            }
                        } else if (vkey >= PAD_SLOT_VKEY_BASE && vkey < pad_slot_key(4, 0)) {
                            dropped.push_back(GAMEPAD_VKEY_BASE + ((vkey - PAD_SLOT_VKEY_BASE) % 100));
                        }
                    }
                    break; // one press, one lane
                }
            }
        }
        std::erase_if(pressed, [&](int vkey) { return std::ranges::contains(dropped, vkey); });
    }

    // Before the keys reach pressed_keys: a key the game thread can see always has its entry here.
    void early_hit_on_presses(std::span<const int> pressed, float strength = 1.0f) {
        const double now = get_current_ms();
        if (pressed.empty() || now - early_hit_last_tick.load(std::memory_order_relaxed) > kEarlyHitStaleMs) {
            return;
        }
        std::scoped_lock lock(early_hit_mutex);
        for (int vkey : pressed) {
            for (EarlyHitOwner& owner : early_hit_owners) {
                if (now - owner.last_tick_ms > kEarlyHitStaleMs) {
                    continue;
                }
                auto key = std::ranges::find(owner.keys, vkey, &EarlyHitKey::vkey);
                if (key == owner.keys.end()) {
                    continue;
                }
                auto& pending = owner.pending[key->pad];
                if (pending.size() >= kEarlyHitMaxPending) {
                    pending.pop_front();
                }
                pending.push_back(now);
                if (owner.play_sound) {
                    PlayerSoundScope scope(owner.sound_player);
                    const bool don = key->pad == EARLY_HIT_L_DON || key->pad == EARLY_HIT_R_DON;
                    audio.play_sound(don ? owner.don : owner.kat, VolumePreset::HITSOUND, strength);
                }
                break; // one press, one lane: the game thread's first check consumes it the same way
            }
        }
    }
} // namespace

void early_hit_tick(const EarlyHitTick& tick) {
    if (tick.owner < 0 || tick.owner >= std::ssize(early_hit_owners) || !global_data.config) {
        return;
    }
    const double now = get_current_ms();
    std::scoped_lock lock(early_hit_mutex);
    EarlyHitOwner& owner = early_hit_owners[tick.owner];
    if (now - owner.last_tick_ms > kEarlyHitStaleMs) {
        early_hit_rebuild_keys(owner, tick.input_player);
    }
    owner.sound_player = tick.sound_player;
    owner.don = tick.don;
    owner.kat = tick.kat;
    owner.play_sound = tick.play_sound;
    owner.key_lock = tick.key_lock;
    owner.last_tick_ms = now;
    early_hit_last_tick.store(now, std::memory_order_relaxed);
}

std::optional<double> early_hit_take(int owner_index, int pad) {
    if (owner_index < 0 || owner_index >= std::ssize(early_hit_owners) || pad < 0 || pad >= EARLY_HIT_PAD_COUNT) {
        return std::nullopt;
    }
    const double now = get_current_ms();
    std::scoped_lock lock(early_hit_mutex);
    auto& pending = early_hit_owners[owner_index].pending[pad];
    while (!pending.empty() && now - pending.front() > kEarlyHitPendingMs) {
        pending.pop_front();
    }
    if (pending.empty()) {
        return std::nullopt;
    }
    const double press_ms = pending.front();
    pending.pop_front();
    return press_ms;
}

// Z-DON: the presses found by one poll, from the keyboard's or the pads' thread
static void publish_presses(std::vector<int>& pressed) {
    if (pressed.empty()) {
        return;
    }
    // SDL's startup-added event can expose an already-open controller more
    // than once. One physical edge must not register twice.
    std::ranges::sort(pressed);
    pressed.erase(std::ranges::unique(pressed).begin(), pressed.end());

    // Remember the newest controller press separately from pressed_keys so
    // the keybind screen can read it: the pressed_keys entry is consumed by
    // whatever navigates the menu before the option box ever sees it.
    for (int vkey : pressed) {
        if (vkey >= GAMEPAD_VKEY_BASE && vkey < AXIS_VKEY_BASE) {
            last_gamepad_vkey.store(vkey, std::memory_order_relaxed);
            break;
        }
    }
    last_input_ms.store(get_current_ms(), std::memory_order_relaxed);

    key_lock_filter(pressed);
    early_hit_on_presses(pressed);

    if (!pressed.empty()) {
        std::scoped_lock lock(input_mutex);
        for (int key : pressed) {
            pressed_keys.emplace(key, 1.0f);
        }
    }
}

static void poll_pads_once();

// Z-DON: on Windows and Linux the pads have a thread of their own (pad_polling_thread)
static std::atomic<bool> pads_on_own_thread{false};

void poll_keyboard_once() {
    // A modal on-screen keyboard (a console dialog) owns the keys while it is up.
    if (screen_keyboard_started.load(std::memory_order_relaxed)) {
        if (SDL_Window* window = main_window(); window && SDL_ScreenKeyboardShown(window)) {
            return;
        }
    }
    if (is_input_locked() || zdon_test_mode()) { // test runs take only YATAIDON_FAKE_KEYS
        return;
    }
    thread_local std::vector<int> local_pressed;
    local_pressed.clear();

    // Only press edges are consumed downstream; releases are not tracked (Z-DON).

#ifdef _WIN32
    const bool app_focused = win32_app_has_focus(); // once per poll, not once per key
    constexpr int key_count = SDL_SCANCODE_COUNT;
#else
    int num_keys = 0;
    const auto* kb_state = SDL_GetKeyboardState(&num_keys);
    const int key_count = std::min(num_keys, (int)SDL_SCANCODE_COUNT);
#endif
    for (int key = 0; key < key_count; key++) {
#ifdef _WIN32
        const bool current_state = app_focused && win32_key_down_unchecked(key);
#else
        const bool current_state = kb_state[key];
#endif
        if (current_state && !previous_key_states[key]) {
            local_pressed.push_back(key);
        }
        previous_key_states[key] = current_state;
    }
    publish_presses(local_pressed);

    if (!pads_on_own_thread.load(std::memory_order_relaxed)) {
        poll_pads_once();
    }
}

static void poll_pads_once() {
    // YATAIDON_TEST_PADS=1: a test run reads the pads all the same, to try this thread
    static const bool test_run = zdon_test_mode() && std::getenv("YATAIDON_TEST_PADS") == nullptr;
    if (is_input_locked() || test_run) {
        return;
    }
    thread_local std::vector<int> local_pressed;
    local_pressed.clear();

    refresh_sdl_joysticks();
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__) && !defined(__SWITCH__))
    // SDL reads the devices only when the main thread pumps events, once a frame: a pad's or HID drum's hit waited
    // for the frame, and one pressed and let go inside a long frame was lost. Read them here, as the keyboard is.
    // Without a pad open, twice a second is enough to notice one being plugged in.
    static double looked_at_ms = -1e9;
    if (const double now = get_current_ms();
        !sdl_gamepads.empty() || !sdl_joysticks.empty() || now - looked_at_ms > 500.0) {
        looked_at_ms = now;
        SDL_UpdateJoysticks();
    }
#endif

    // Button numbers follow raylib's GamepadButton enum, which is what config.toml stores.
    static constexpr std::pair<SDL_GamepadButton, int> GAMEPAD_BUTTONS[] = {
        {SDL_GAMEPAD_BUTTON_DPAD_UP, 1},       {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 2},
        {SDL_GAMEPAD_BUTTON_DPAD_DOWN, 3},     {SDL_GAMEPAD_BUTTON_DPAD_LEFT, 4},
        {SDL_GAMEPAD_BUTTON_NORTH, 5},         {SDL_GAMEPAD_BUTTON_EAST, 6},
        {SDL_GAMEPAD_BUTTON_SOUTH, 7},         {SDL_GAMEPAD_BUTTON_WEST, 8},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 9}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 11},
        {SDL_GAMEPAD_BUTTON_BACK, 13},         {SDL_GAMEPAD_BUTTON_GUIDE, 14},
        {SDL_GAMEPAD_BUTTON_START, 15},        {SDL_GAMEPAD_BUTTON_LEFT_STICK, 16},
        {SDL_GAMEPAD_BUTTON_RIGHT_STICK, 17},  {SDL_GAMEPAD_BUTTON_TOUCHPAD, 18},
    };
    constexpr float TRIGGER_THRESHOLD = 0.1f;

    std::vector<int> connected;
    connected.reserve(sdl_gamepads.size());
    for (const auto& [id, gp] : sdl_gamepads) {
        connected.push_back(static_cast<int>(id));
    }
    const ControllerSlots previous_slots = controller_slots;
    controller_slots.update(connected);
    slotted_gamepads.store(controller_slots.count(), std::memory_order_relaxed);
    for (int slot = 0; slot < 4; ++slot) {
        if (previous_slots.device(slot) != controller_slots.device(slot)) {
            previous_gamepad_states[slot].fill(false);
        }
    }
    for (auto& [id, gp] : sdl_gamepads) {
        const int gamepad = controller_slots.slot(static_cast<int>(id));
        if (gamepad < 0) {
            continue; // more than four pads
        }
        std::array<bool, 19> state{};
        for (const auto& [sdl_btn, btn] : GAMEPAD_BUTTONS) {
            state[btn] = SDL_GetGamepadButton(gp, sdl_btn);
        }
        state[10] = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) / 32767.0f > TRIGGER_THRESHOLD;
        state[12] = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) / 32767.0f > TRIGGER_THRESHOLD;
        for (int btn = 1; btn <= 18; btn++) {
            int key = GAMEPAD_VKEY_BASE + btn;
            bool& previous_state = previous_gamepad_states[gamepad][btn];
            if (state[btn] && !previous_state) {
                local_pressed.push_back(key);
                local_pressed.push_back(pad_slot_key(gamepad, btn));
            }
            previous_state = state[btn];
        }
    }

    constexpr float JOYSTICK_AXIS_THRESHOLD = 0.5f;

    for (auto& [joy_id, joy] : sdl_joysticks) {
        int num_buttons = SDL_GetNumJoystickButtons(joy);
        for (int btn = 0; btn < num_buttons && btn < 32; btn++) {
            bool cur = SDL_GetJoystickButton(joy, btn);
            bool& prev = sdl_prev_button[static_cast<int64_t>(joy_id) * 256 + btn];
            // Use 1-indexed encoding to match raylib gamepad button convention
            if (cur && !prev) {
                local_pressed.push_back(GAMEPAD_VKEY_BASE + btn + 1);
            }
            prev = cur;
        }

        int num_axes = SDL_GetNumJoystickAxes(joy);
        for (int axis = 0; axis < num_axes && axis < 8; axis++) {
            float value = SDL_GetJoystickAxis(joy, axis) / 32767.0f;
            float& prev = sdl_prev_axis[static_cast<int64_t>(joy_id) * 256 + axis];
            int key_pos = AXIS_VKEY_BASE + axis * 2;
            int key_neg = key_pos + 1;
            const bool cur_pos = value > JOYSTICK_AXIS_THRESHOLD;
            const bool cur_neg = value < -JOYSTICK_AXIS_THRESHOLD;
            const bool prev_pos = prev > JOYSTICK_AXIS_THRESHOLD;
            const bool prev_neg = prev < -JOYSTICK_AXIS_THRESHOLD;
            if (cur_pos && !prev_pos) {
                local_pressed.push_back(key_pos);
            }
            if (cur_neg && !prev_neg) {
                local_pressed.push_back(key_neg);
            }
            prev = value;
        }
    }

    publish_presses(local_pressed);
}

double get_last_input_ms() {
    return last_input_ms.load(std::memory_order_relaxed);
}

int take_gamepad_button_pressed() {
    int vkey = last_gamepad_vkey.exchange(0, std::memory_order_relaxed);
    if (vkey < GAMEPAD_VKEY_BASE || vkey >= AXIS_VKEY_BASE) {
        return -1;
    }
    return vkey - GAMEPAD_VKEY_BASE;
}

void submit_gamepad_button_press(int button, float strength) {
    if (is_input_locked()) {
        return;
    }

    // The SDL joystick fallback currently exposes at most 32 buttons.
    if (button < 1 || button > 32) {
        return;
    }

    const int vkey = GAMEPAD_VKEY_BASE + button;
    last_gamepad_vkey.store(vkey, std::memory_order_relaxed);
    last_input_ms.store(get_current_ms(), std::memory_order_relaxed);

    // Z-DON: the lockout, the hit sound and the press time as for the other devices
    std::vector<int> pressed{vkey};
    key_lock_filter(pressed);
    if (pressed.empty()) {
        return;
    }
    early_hit_on_presses(pressed, std::max(strength, 0.0f));

    std::scoped_lock lock(input_mutex);
    pressed_keys.emplace(vkey, std::max(strength, 0.0f));
}

// Z-DON: a drum hit from a device that names the pad itself (USIO): it arrives as that player's first bound key,
// so the game, the menus and the early hit sound see what a keyboard press of that key gives
// the vkey each (player, pad) arrives as, resolved on the game thread (refresh_drum_hit_keys) so the USIO thread
// never reads the config's binding vectors while the settings screen may rewrite them
static std::array<std::atomic<int>, 8> drum_hit_keys{};

void refresh_drum_hit_keys() {
    if (!global_data.config) {
        return;
    }
    const auto& c = *global_data.config;
    for (int p = 0; p < 2; p++) {
        const bool p2 = p == 1;
        const DrumBindings& keys = p2 ? c.keys_2p : c.keys_1p;
        const DrumBindings& pads = p2 ? c.gamepad_2p : c.gamepad_1p;
        for (int pad = 0; pad < EARLY_HIT_PAD_COUNT; pad++) {
            auto pick = [pad](const DrumBindings& b) -> const std::vector<int>& {
                switch (pad) {
                case EARLY_HIT_L_DON:
                    return b.left_don;
                case EARLY_HIT_R_DON:
                    return b.right_don;
                case EARLY_HIT_L_KAT:
                    return b.left_kat;
                default:
                    return b.right_kat;
                }
            };
            int vkey = 0;
            for (int key : pick(keys)) {
                if (key != 0) {
                    vkey = key;
                    break;
                }
            }
            if (vkey == 0 && !pick(pads).empty()) {
                vkey =
                    separate_players() ? pad_slot_key(p, pick(pads).front()) : GAMEPAD_VKEY_BASE + pick(pads).front();
            }
            drum_hit_keys[static_cast<size_t>((p * 4) + pad)].store(vkey, std::memory_order_relaxed);
        }
    }
}

void submit_drum_hit(PlayerNum player, int pad, float strength) {
    if (is_input_locked() || pad < 0 || pad >= EARLY_HIT_PAD_COUNT) {
        return;
    }
    const int vkey = drum_hit_keys[static_cast<size_t>(((player == PlayerNum::P2 ? 1 : 0) * 4) + pad)].load(
        std::memory_order_relaxed);
    if (vkey == 0) {
        return;
    }
    last_input_ms.store(get_current_ms(), std::memory_order_relaxed);
    const std::array<int, 1> pressed{vkey};
    early_hit_on_presses(pressed);
    std::scoped_lock lock(input_mutex);
    pressed_keys.emplace(vkey, std::max(strength, 0.0f));
}

// Z-DON: the note -> button mapping and the settings screen's learning live outside the port state, so they can
// change while the port stays open and the YATAIDON_FAKE_MIDI hook works without a device
namespace {
    std::mutex midi_map_mutex;
    std::unordered_map<int, int> midi_note_to_button;
    int midi_channel = 0; // 1-16, 0 = any
    std::atomic<bool> midi_learning{false};
    std::atomic<int> midi_learned_note{-1};

    void midi_note_on(int channel, int note, int velocity) {
        if (midi_learning.load(std::memory_order_acquire)) {
            midi_learned_note.store(note, std::memory_order_release); // set-up: kept, not played
            return;
        }
        int button = 0;
        {
            std::scoped_lock lock(midi_map_mutex);
            if (midi_channel != 0 && midi_channel != channel) {
                return;
            }
            const auto mapping = midi_note_to_button.find(note);
            if (mapping == midi_note_to_button.end()) {
                return;
            }
            button = mapping->second;
        }
        constexpr float minimum_strength = 0.5f;
        constexpr float maximum_strength = 1.15f;
        constexpr int normal_velocity = 80;
        const float strength = velocity <= normal_velocity
                                   ? minimum_strength + ((1.0f - minimum_strength) * static_cast<float>(velocity - 1) /
                                                         (normal_velocity - 1))
                                   : 1.0f + ((maximum_strength - 1.0f) *
                                             static_cast<float>(velocity - normal_velocity) / (127 - normal_velocity));
        submit_gamepad_button_press(button, strength);
    }
} // namespace

void midi_reload_mapping(const MidiConfig& config) {
    std::unordered_map<int, int> mapping;
    const std::size_t mapping_count = std::min(config.notes.size(), config.buttons.size());
    if (config.notes.size() != config.buttons.size()) {
        spdlog::warn("MIDI notes/buttons have different lengths; using the first {} pairs", mapping_count);
    }
    for (std::size_t i = 0; i < mapping_count; ++i) {
        const int note = config.notes[i];
        const int button = config.buttons[i];
        if (note < 0 || note > 127 || button < 1 || button > 32) {
            spdlog::warn("Skipping invalid MIDI mapping: note {} -> gamepad button {}", note, button);
            continue;
        }
        if (!mapping.emplace(note, button).second) {
            spdlog::warn("Duplicate MIDI note {} ignored after its first mapping", note);
        }
    }
    std::scoped_lock lock(midi_map_mutex);
    midi_note_to_button = std::move(mapping);
    midi_channel = config.channel;
}

void midi_set_learning(bool on) {
    midi_learned_note.store(-1, std::memory_order_release);
    midi_learning.store(on, std::memory_order_release);
}

int midi_take_learned_note() {
    return midi_learned_note.exchange(-1, std::memory_order_acq_rel);
}

void dev_inject_midi_note(int note, int velocity) {
    midi_note_on(midi_channel == 0 ? 1 : midi_channel, note, velocity);
}

#if defined(YATAIDON_HAS_MIDI)
namespace {

    struct MidiPortEvent {
        libremidi::input_port port;
        bool added;
    };

    struct MidiInput {
        std::string device;
        std::mutex events_mutex;
        std::vector<MidiPortEvent> events;
        std::atomic<bool> events_pending{false};
        std::vector<libremidi::input_port> known; // Z-DON: every input port seen so far (settings device list)
        std::optional<libremidi::input_port> selected;
        std::unique_ptr<libremidi::midi_in> port;
        std::unique_ptr<libremidi::observer> observer;
    };

    std::unique_ptr<MidiInput> midi_input;

    // Z-DON: the listener is made on its own thread: the first use of Windows' MIDI service can take 10 s, which froze
    // the settings screen (or the start, with a device set). process_midi_events() takes it when it is ready.
    struct MidiStart {
        std::atomic<bool> done{false};
        std::unique_ptr<MidiInput> made; // null: MIDI is not available
        std::string device;              // the device wanted by then (main thread only)
    };
    std::shared_ptr<MidiStart> midi_start;
    int midi_ports_changes = 0;

#ifdef _WIN32
    constexpr auto midi_api = libremidi::API::WINDOWS_UWP;
#else
    constexpr auto midi_api = libremidi::midi1::default_api();
#endif

    void midi_message_received(const libremidi::message& message) {
        if (zdon_test_mode()) {
            return;
        }
        const auto& bytes = message.bytes;
        if (bytes.size() != 3 || (bytes[0] & 0xf0) != 0x90 || bytes[2] == 0) {
            return;
        }
        midi_note_on((bytes[0] & 0x0f) + 1, bytes[1], bytes[2]);
    }

    // Device notifications can arrive on background threads; open and close ports on the main thread.
    void queue_midi_port_event(MidiInput& state, const libremidi::input_port& port, bool added) {
        std::scoped_lock lock(state.events_mutex);
        state.events.push_back({port, added});
        state.events_pending.store(true, std::memory_order_release);
    }

    bool midi_port_matches(const MidiInput& state, const libremidi::input_port& port) {
        return !state.device.empty() &&
               (port.display_name.contains(state.device) || port.device_name.contains(state.device));
    }

    void open_midi_port(MidiInput& state, const libremidi::input_port& port_info) {
        libremidi::input_configuration input_config;
        input_config.on_message = [](const libremidi::message& message) { midi_message_received(message); };
        input_config.on_error = [](std::string_view error, const libremidi::source_location&) {
            spdlog::warn("MIDI input: {}", error);
        };
        auto port = std::make_unique<libremidi::midi_in>(input_config, libremidi::midi_in_configuration_for(midi_api));
        const auto error = port->open_port(port_info, "YataiDON MIDI Input");
        if (error != stdx::error{}) {
            const auto description = error.message();
            spdlog::warn("Could not connect MIDI input '{}': {}", port_info.display_name,
                         std::string_view(description.data(), description.size()));
            return;
        }
        state.selected = port_info;
        state.port = std::move(port);
        spdlog::info("MIDI input connected to '{}'", port_info.display_name);
    }

    // The port watcher; with an empty device it only lists the ports (the settings screen's device list)
    std::unique_ptr<MidiInput> make_midi_listener() {
        auto state = std::make_unique<MidiInput>();
#ifdef _WIN32
        // the multithreaded apartment is kept for the process: the objects outlive the thread that makes them
        using IncrementMta = HRESULT(WINAPI*)(void**); // combaseapi.h hides it at this Windows version
        static const HRESULT result = [] {
            void* cookie = nullptr;
            const auto fn = reinterpret_cast<IncrementMta>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ole32.dll"), "CoIncrementMTAUsage")));
            return fn ? fn(&cookie) : E_NOTIMPL;
        }();
        if (FAILED(result)) {
            spdlog::warn("Could not initialize Windows MIDI services: {}", static_cast<long>(result));
            return nullptr;
        }
#endif
        auto* listener = state.get();
        libremidi::observer_configuration observer_config;
        observer_config.on_error = [](std::string_view error, const libremidi::source_location&) {
            spdlog::warn("MIDI device observer: {}", error);
        };
        observer_config.input_added = [listener](const libremidi::input_port& port) {
            queue_midi_port_event(*listener, port, true);
        };
        observer_config.input_removed = [listener](const libremidi::input_port& port) {
            queue_midi_port_event(*listener, port, false);
        };
        observer_config.track_virtual = true;
        observer_config.track_any = true;
        state->observer =
            std::make_unique<libremidi::observer>(observer_config, libremidi::observer_configuration_for(midi_api));
        if (state->observer->get_current_api() != midi_api) {
            spdlog::warn("MIDI backend is unavailable");
            return nullptr;
        }
        return state;
    }

    void start_midi_listener(const std::string& device) {
        if (midi_start) {
            midi_start->device = device;
            return;
        }
        midi_start = std::make_shared<MidiStart>();
        midi_start->device = device;
        std::thread([start = midi_start] {
            const auto t0 = std::chrono::steady_clock::now();
            try {
                start->made = make_midi_listener();
            } catch (const std::exception& e) {
                spdlog::warn("MIDI input: {}", e.what());
            } catch (...) {
                spdlog::warn("MIDI input: the listener could not be started");
            }
            spdlog::info(
                "MIDI listener started in {} ms",
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
            start->done.store(true, std::memory_order_release);
        }).detach();
    }

} // namespace
#endif

void start_midi_input(const MidiConfig& config) {
    midi_reload_mapping(config); // Z-DON: also without a device (the YATAIDON_FAKE_MIDI hook)
    if (config.device.empty()) {
        return;
    }
#if defined(YATAIDON_HAS_MIDI)
    if (midi_input) {
        spdlog::warn("MIDI input listener was already started");
        return;
    }
    {
        std::scoped_lock lock(midi_map_mutex);
        if (midi_note_to_button.empty()) {
            spdlog::warn("MIDI input is active with no valid note/button mappings");
        }
    }
    start_midi_listener(config.device);
#else
    spdlog::warn("MIDI input is not supported on this platform");
#endif
}

void ensure_midi_listening() {
#if defined(YATAIDON_HAS_MIDI)
    if (!midi_input && !midi_start) {
        start_midi_listener(global_data.config ? global_data.config->midi.device : std::string());
    }
    process_midi_events();
#endif
}

std::vector<std::string> midi_port_names() {
    std::vector<std::string> names;
#if defined(YATAIDON_HAS_MIDI)
    if (midi_input) {
        for (const auto& port : midi_input->known) {
            if (!std::ranges::contains(names, port.display_name)) {
                names.push_back(port.display_name);
            }
        }
    }
#endif
    return names;
}

int midi_ports_version() {
#if defined(YATAIDON_HAS_MIDI)
    return midi_ports_changes;
#else
    return 0;
#endif
}

void midi_select_device(const std::string& device) {
#if defined(YATAIDON_HAS_MIDI)
    if (!midi_input) {
        if (device.empty() && !midi_start) {
            return;
        }
        start_midi_listener(device);
        return;
    }
    auto& state = *midi_input;
    if (state.device == device && (state.port || device.empty())) {
        return;
    }
    state.port.reset();
    state.selected.reset();
    state.device = device;
    for (const auto& port : state.known) {
        if (midi_port_matches(state, port)) {
            open_midi_port(state, port);
            break;
        }
    }
#endif
}

bool midi_device_connected() {
#if defined(YATAIDON_HAS_MIDI)
    return midi_input && midi_input->port;
#else
    return false;
#endif
}

void process_midi_events() {
#if defined(YATAIDON_HAS_MIDI)
    const bool started = midi_start && midi_start->done.load(std::memory_order_acquire);
    if (started) {
        midi_input = std::move(midi_start->made);
        if (midi_input) {
            midi_input->device = midi_start->device;
        }
        midi_start.reset();
    }
    if (!midi_input || !midi_input->events_pending.exchange(false, std::memory_order_acquire)) {
        if (started && midi_input && !midi_input->device.empty()) {
            spdlog::warn("No MIDI input port matches device substring '{}'; waiting for device", midi_input->device);
        }
        return;
    }
    midi_ports_changes++;
    auto& state = *midi_input;
    std::vector<MidiPortEvent> events;

    {
        std::scoped_lock lock(state.events_mutex);
        events.swap(state.events);
    }

    auto same_port = [](const libremidi::input_port& a, const libremidi::input_port& b) {
        return a.api == b.api && a.port == b.port && a.port_name == b.port_name;
    };
    for (const auto& event : events) {
        if (!event.added) {
            std::erase_if(state.known, [&](const libremidi::input_port& p) { return same_port(p, event.port); });
            if (state.selected && same_port(*state.selected, event.port)) {
                state.port.reset();
                state.selected.reset();
                spdlog::info("MIDI input disconnected from '{}'", event.port.display_name);
            }
            continue;
        }

        spdlog::info("MIDI input available: {}", event.port.display_name);
        if (std::ranges::none_of(state.known,
                                 [&](const libremidi::input_port& p) { return same_port(p, event.port); })) {
            state.known.push_back(event.port);
        }
        if (state.port || !midi_port_matches(state, event.port)) {
            continue;
        }
        open_midi_port(state, event.port);
    }
    if (started && !state.device.empty() && !state.port) {
        spdlog::warn("No MIDI input port matches device substring '{}'; waiting for device", state.device);
    }
#endif
}

void shutdown_midi_input() {
#if defined(YATAIDON_HAS_MIDI)
    midi_start.reset(); // one still starting is left to its thread
    midi_input.reset();
#endif
}

// Z-DON: the input thread's polls per second over the last two seconds, for the input test screen
static std::atomic<double> input_poll_hz{0.0};
double input_poll_rate_hz() {
    return input_poll_hz.load(std::memory_order_relaxed);
}

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__) && !defined(__SWITCH__))
// Z-DON: Windows says "a device changed" now and then while playing, and SDL then looks for pads for 70-230 ms. On the
// main thread that held a frame, on the keyboard's it would hold the key presses: the pads get a thread of their own.
static void pad_polling_thread() {
    PROFILE_THREAD_NAME("pads");
    zdon_os::raise_thread_priority(true);
    while (input_thread_running) {
        poll_pads_once();
        if (!zdon_os::precise_sleep_us(500)) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }
}
#endif

void input_polling_thread() {
    PROFILE_THREAD_NAME("input");
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__) && !defined(__SWITCH__))
    // the main thread's event pump reads the pads too, by default
    SDL_SetHint(SDL_HINT_AUTO_UPDATE_JOYSTICKS, "0");
    pads_on_own_thread = true;
    std::thread pads(pad_polling_thread);
    struct Join {
        std::thread& thread;
        ~Join() {
            thread.join();
            pads_on_own_thread = false;
        }
    } const join_pads{pads};
#endif
    zdon_os::raise_thread_priority(true); // Z-DON: press times stay exact while other programs load the CPU
    // Z-DON: std::this_thread::sleep_for(500 us) overshoots to the 15.6 ms scheduler tick on
    // Windows, so keys were sampled ~64 times a second; a high-resolution waitable timer keeps
    // the intended ~0.5 ms. YATAIDON_INPUT_SLEEP=plain restores the old sleep (A/B);
    // YATAIDON_INPUT_STATS=1 logs the poll interval every 2 s.
    const char* sleep_mode = std::getenv("YATAIDON_INPUT_SLEEP");
    const bool plain_sleep = sleep_mode && std::string_view(sleep_mode) == "plain";
    const char* stats_env = std::getenv("YATAIDON_INPUT_STATS");
    const bool stats = stats_env && *stats_env == '1';
    std::vector<double> intervals;
    auto last = std::chrono::steady_clock::now();
    auto window_start = last;
    auto rate_start = last;
    long long rate_polls = 0;
    while (input_thread_running) {
        poll_keyboard_once();
        if (plain_sleep || !zdon_os::precise_sleep_us(500)) {
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        rate_polls++;
        if (const auto now = std::chrono::steady_clock::now(); now - rate_start >= std::chrono::seconds(2)) {
            input_poll_hz.store(static_cast<double>(rate_polls) /
                                    std::chrono::duration<double>(now - rate_start).count(),
                                std::memory_order_relaxed);
            rate_polls = 0;
            rate_start = now;
        }
        if (stats) {
            const auto now = std::chrono::steady_clock::now();
            intervals.push_back(std::chrono::duration<double, std::milli>(now - last).count());
            last = now;
            if (now - window_start >= std::chrono::seconds(2) && !intervals.empty()) {
                std::ranges::sort(intervals);
                double sum = 0;
                for (double v : intervals) {
                    sum += v;
                }
                spdlog::info("[input] {} polls, interval ms: avg {:.3f} p50 {:.3f} p99 {:.3f} max {:.3f}",
                             intervals.size(), sum / intervals.size(), intervals[intervals.size() / 2],
                             intervals[intervals.size() * 99 / 100], intervals.back());
                intervals.clear();
                window_start = now;
            }
        }
    }
}

static void dev_push_frame_key(int scancode); // below, next to the frame event watch

void dev_inject_key(int key) {
    // the hook takes raylib key codes (ASCII for letters, digits, space); input is keyed by SDL scancode
    if (key > 0 && key < 128) {
        SDL_Keymod mod = SDL_KMOD_NONE;
        const SDL_Scancode sc = SDL_GetScancodeFromKey(std::tolower(key), &mod);
        if (sc != SDL_SCANCODE_UNKNOWN) {
            key = sc;
        }
    } else if (key >= 256) {
        // raylib's special keys (Esc, Enter, arrows, F1..F12)
        static const std::unordered_map<int, int> special = {{256, SDL_SCANCODE_ESCAPE}, {257, SDL_SCANCODE_RETURN},
                                                             {258, SDL_SCANCODE_TAB},    {259, SDL_SCANCODE_BACKSPACE},
                                                             {262, SDL_SCANCODE_RIGHT},  {263, SDL_SCANCODE_LEFT},
                                                             {264, SDL_SCANCODE_DOWN},   {265, SDL_SCANCODE_UP},
                                                             {266, SDL_SCANCODE_PAGEUP}, {267, SDL_SCANCODE_PAGEDOWN}};
        if (auto it = special.find(key); it != special.end()) {
            key = it->second;
        } else if (key >= 290 && key <= 301) {
            key = SDL_SCANCODE_F1 + (key - 290);
        }
    }
    // YATAIDON_FAKE_KEYS_RAW=1: the key also reaches the per-frame keyboard queue (key_pressed /
    // key_pressed_next), as a real key press does -- for testing keybind capture.
    static const bool raw = std::getenv("YATAIDON_FAKE_KEYS_RAW") != nullptr;
    if (raw && key > 0 && key < SDL_SCANCODE_COUNT) {
        dev_push_frame_key(key);
    }
    std::vector<int> pressed{key};
    key_lock_filter(pressed);
    if (pressed.empty()) {
        return;
    }
    early_hit_on_presses(pressed);
    std::scoped_lock lock(input_mutex);
    pressed_keys.emplace(key, 1.0f);
}

bool check_key_pressed(int key, float* strength) {
    std::scoped_lock lock(input_mutex);
    if (key != 0 && global_data.config && global_data.config->keys.gamepad_menu_layout) {
        const bool gameplay = is_gameplay_screen(global_data.current_screen);
        auto pad = [](int button) { return GAMEPAD_VKEY_BASE + button; };
        if (key == global_data.config->keys.restart_key && gameplay && pressed_keys.contains(pad(PAD_START))) {
            key = pad(PAD_START);
        } else if (key == global_data.config->keys.back_key) {
            if (pressed_keys.contains(pad(PAD_TOUCHPAD))) {
                key = pad(PAD_TOUCHPAD);
            } else if (!gameplay && pressed_keys.contains(pad(PAD_EAST))) {
                key = pad(PAD_EAST);
            }
        }
    }
    auto it = pressed_keys.find(key);
    if (it != pressed_keys.end()) {
        if (strength) {
            *strength = it->second;
        }
        pressed_keys.erase(it);
        consume_pad_alias(key);
        return true;
    }
    return false;
}

void clear_input_buffers() {
    std::scoped_lock lock(input_mutex);
    pressed_keys.clear();
}

// Caller must join input_polling_thread (which owns refresh_sdl_joysticks())
// before calling this -- sdl_joysticks is unsynchronized, so concurrent
// access here would race on the map and use-after-free a closed joystick.
void shutdown_sdl_joysticks() {
    for (auto& [id, joy] : sdl_joysticks) {
        SDL_CloseJoystick(joy);
    }
    sdl_joysticks.clear();
    for (auto& [id, gp] : sdl_gamepads) {
        SDL_CloseGamepad(gp);
    }
    sdl_gamepads.clear();
    controller_slots = {};
    slotted_gamepads.store(0, std::memory_order_relaxed);
    for (auto& state : previous_gamepad_states) {
        state.fill(false);
    }
    sdl_prev_button.clear();
    sdl_prev_axis.clear();
    SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
    sdl_joysticks_init_done = false;
}

static bool keyboard_editing = false;

static double key_capture_ms = -1e9; // main thread

void note_key_capture() {
    key_capture_ms = get_current_ms();
}

bool key_capture_recent() {
    return get_current_ms() - key_capture_ms < 300.0;
}

bool is_text_input_key(int key) {
    if (!keyboard_editing) {
        return false;
    }

    return (key >= SDL_SCANCODE_A &&
            key <= SDL_SCANCODE_SLASH) || // letters, digits, enter/esc/bksp/tab/space, punctuation
           (key >= SDL_SCANCODE_INSERT && key <= SDL_SCANCODE_UP) ||
           (key >= SDL_SCANCODE_KP_DIVIDE && key <= SDL_SCANCODE_KP_PERIOD) || key == SDL_SCANCODE_KP_EQUALS ||
           (key >= SDL_SCANCODE_LCTRL && key <= SDL_SCANCODE_RGUI);
}

static bool text_input_active = true; // assume on so the first sync stops it (raylib starts it with the window)

void set_keyboard_visible(bool visible, const std::string& initial_text) {
    text_edit_keyboard_hidden.store(false, std::memory_order_relaxed);
    text_edit_back_tapped.store(false, std::memory_order_relaxed);
    // Read by platforms whose on-screen keyboard is a native dialog that edits the whole text.
    SDL_SetHint("YATAIDON_TEXT_INPUT_INITIAL", initial_text.c_str());
    keyboard_editing = visible;
    if (!SDL_HasScreenKeyboardSupport()) {
        return;
    }
    SDL_Window* win = main_window();
    if (!win) {
        return;
    }
    if (visible) {
        SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "1");
#ifndef YATAIDON_USE_SDL2
        SDL_SetHint(SDL_HINT_RETURN_KEY_HIDES_IME, "1");
#endif
        SDL_StartTextInput(win);
    } else {
        SDL_StopTextInput(win);
        SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
    }
    screen_keyboard_started.store(visible, std::memory_order_relaxed);
    text_input_active = visible; // keep sync_text_input from redundantly restarting it
}

static bool text_input_wanted = false;

void sync_text_input() {
#if defined(YATAIDON_HAS_SDL_TEXT_INPUT)
    if (text_input_wanted != text_input_active) {
        if (SDL_Window* win = main_window()) {
            if (text_input_wanted) {
                SDL_StartTextInput(win);
            } else {
                SDL_StopTextInput(win);
            }
            text_input_active = text_input_wanted;
            ime_ui_text_input_changed(text_input_active);
        }
    }
#endif
    text_input_wanted = false;
}

TextEditAction poll_text_edit(std::string& text, const std::function<bool(int)>& accept) {
    text_input_wanted = true;
    if (platform_take_text_replacement()) {
        text.clear();
    }
    // Ctrl+V pastes the clipboard (first line only, UTF-8).
    if ((key_down(SDL_SCANCODE_LCTRL) || key_down(SDL_SCANCODE_RCTRL)) && key_pressed(SDL_SCANCODE_V)) {
        char* clip = SDL_GetClipboardText();
        if (clip) {
            std::string s(clip);
            SDL_free(clip);
            const size_t eol = s.find_first_of("\r\n");
            if (eol != std::string::npos) {
                s.resize(eol);
            }
            text += s;
        }
        while (char_pressed() > 0) {
        } // the 'v' itself is not typed
        return TextEditAction::None;
    }

    TextEditAction action = TextEditAction::None;
    if (text_edit_back_tapped.exchange(false, std::memory_order_relaxed)) {
        return TextEditAction::Cancel;
    }
    if (text_edit_keyboard_hidden.exchange(false, std::memory_order_relaxed)) {
        action = TextEditAction::Confirm;
    } else if (key_pressed(SDL_SCANCODE_BACKSPACE)) {
        // Remove one whole UTF-8 code point (continuation bytes first).
        while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80) {
            text.pop_back();
        }
        if (!text.empty()) {
            text.pop_back();
        }
    } else if (key_pressed(SDL_SCANCODE_ESCAPE)) {
        action = TextEditAction::Cancel;
    } else if (key_pressed(SDL_SCANCODE_RETURN)) {
        action = TextEditAction::Confirm;
    }

    int key = char_pressed();
    while (key > 0) {
        if (key == '\n' || key == '\r') {
            if (action == TextEditAction::None) {
                action = TextEditAction::Confirm;
            }
        } else if (key >= 0x20 && (!accept || accept(key))) {
            // char_pressed yields a Unicode code point (IME-composed CJK
            // included); store it as UTF-8.
            int n = 0;
            const char* utf8 = codepoint_to_utf8(key, &n);
            text.append(utf8, n);
        }
        key = char_pressed();
    }
    return action;
}

// --- Raw keyboard / mouse state ------------------------------------------------------------
// Events are accumulated by an SDL event watch into `pending`; poll_input_events() publishes
// them as `frame` right after pumping, so reads see exactly this frame's input (and an event
// that lands between pumps is carried over rather than lost).
namespace {
    struct FrameInput {
        std::bitset<SDL_SCANCODE_COUNT> key_pressed;
        std::deque<int> key_queue;
        std::deque<int> char_queue;
        std::bitset<8> mouse_pressed;
        float wheel = 0.0f;
        bool mouse_moved = false;       // Z-DON: by a mouse, not a touch
        bool mouse_touch_click = false; // Z-DON: a button press SDL made from a touch
    };

    std::mutex frame_mutex;
    FrameInput pending;
    FrameInput frame;
    bool frame_watch_registered = false;

    // Decode one UTF-8 code point from the front of `s`, advancing it.
    int next_codepoint(const char*& s) {
        const auto* p = reinterpret_cast<const unsigned char*>(s);
        int len = p[0] < 0x80 ? 1 : p[0] < 0xE0 ? 2 : p[0] < 0xF0 ? 3 : 4;
        int cp = len == 1 ? p[0] : p[0] & (0xFF >> (len + 1));
        for (int i = 1; i < len && p[i]; i++) {
            cp = (cp << 6) | (p[i] & 0x3F);
        }
        s += len;
        return cp;
    }

    YD_EventFilterRet SDLCALL frame_event_watch(void* /*userdata*/, SDL_Event* event) {
        std::scoped_lock lock(frame_mutex);
        switch (event->type) {
        case SDL_EVENT_KEY_DOWN: {
            const int sc = yd_key_scancode(*event);
            if (!event->key.repeat && sc > 0 && sc < SDL_SCANCODE_COUNT) {
                pending.key_pressed.set(sc);
                pending.key_queue.push_back(sc);
            }
            break;
        }
        case SDL_EVENT_TEXT_INPUT:
            if (event->text.text) {
                const char* s = event->text.text;
                while (*s) {
                    pending.char_queue.push_back(next_codepoint(s));
                }
            }
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            pending.wheel += event->wheel.y;
            break;
#ifndef YATAIDON_USE_SDL2
        case SDL_EVENT_SCREEN_KEYBOARD_HIDDEN:
            text_edit_keyboard_hidden.store(true, std::memory_order_relaxed);
            break;
#endif
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (event->button.button < pending.mouse_pressed.size()) {
                pending.mouse_pressed.set(event->button.button);
            }
            if (event->button.which == SDL_TOUCH_MOUSEID) {
                pending.mouse_touch_click = true;
            }
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (event->motion.which != SDL_TOUCH_MOUSEID) {
                pending.mouse_moved = true;
            }
            break;
        default:
            break;
        }
        return false;
    }
} // namespace

static void dev_push_frame_key(int scancode) {
    std::scoped_lock lock(frame_mutex);
    pending.key_pressed.set(scancode);
    pending.key_queue.push_back(scancode);
}

// Z-DON dev hook (YATAIDON_FAKE_MOUSE): from now on the mouse is at x, y (render px); button > 0 is pressed
// and wheel scrolled in the next frame. No OS input.
static bool dev_mouse_set = false;
static Vec2 dev_mouse_pos = {0, 0};

void dev_inject_mouse(float x, float y, int button, float wheel) {
    std::scoped_lock lock(frame_mutex);
    dev_mouse_set = true;
    dev_mouse_pos = {x, y};
    if (button > 0 && button < static_cast<int>(pending.mouse_pressed.size())) {
        pending.mouse_pressed.set(button);
    }
    pending.wheel += wheel;
}

void poll_input_events() {
    if (!frame_watch_registered) {
        SDL_AddEventWatch(frame_event_watch, nullptr);
#if defined(YATAIDON_HAS_SDL_TEXT_INPUT)
        SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0"); // raylib sets this; set it for every backend
#endif
        frame_watch_registered = true;
    }
    poll_window_events(); // the backend only drains SDL's queue; input reads it through event watches
    std::scoped_lock lock(frame_mutex);
    frame = std::move(pending);
    pending = FrameInput{};
}

bool key_down(int scancode) {
    int n = 0;
    const auto* state = SDL_GetKeyboardState(&n);
    return scancode >= 0 && scancode < n && state[scancode];
}

bool key_pressed(int scancode) {
    std::scoped_lock lock(frame_mutex);
    return scancode >= 0 && scancode < SDL_SCANCODE_COUNT && frame.key_pressed.test(scancode);
}

void consume_frame_keys() {
    std::scoped_lock lock(frame_mutex);
    frame.key_pressed.reset();
}

int key_pressed_next() {
    std::scoped_lock lock(frame_mutex);
    if (frame.key_queue.empty()) {
        return 0;
    }
    const int sc = frame.key_queue.front();
    frame.key_queue.pop_front();
    return sc;
}

int char_pressed() {
    std::scoped_lock lock(frame_mutex);
    if (frame.char_queue.empty()) {
        return 0;
    }
    const int cp = frame.char_queue.front();
    frame.char_queue.pop_front();
    return cp;
}

float mouse_wheel() {
    std::scoped_lock lock(frame_mutex);
    return frame.wheel;
}

Vec2 mouse_position() {
    {
        std::scoped_lock lock(frame_mutex);
        if (dev_mouse_set) {
            return dev_mouse_pos;
        }
    }
    float x = 0.0f, y = 0.0f;
#ifndef YATAIDON_USE_SDL2
    SDL_GetMouseState(&x, &y);
#else
    int ix = 0, iy = 0;
    SDL_GetMouseState(&ix, &iy);
    x = ix;
    y = iy;
#endif
    // SDL reports window units; callers map through the camera, which works in render pixels.
    if (SDL_Window* win = main_window()) {
        int ww = 0, wh = 0, pw = 0, ph = 0;
        SDL_GetWindowSize(win, &ww, &wh);
        SDL_GetWindowSizeInPixels(win, &pw, &ph);
        if (ww > 0 && wh > 0) {
            x *= static_cast<float>(pw) / ww;
            y *= static_cast<float>(ph) / wh;
        }
    }
    return density::window_to_render({x, y}); // Z-DON texture density: the target's pixels
}

bool mouse_down(int button) {
    return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_MASK(button)) != 0;
}

bool mouse_moved() {
    std::scoped_lock lock(frame_mutex);
    return frame.mouse_moved;
}

bool mouse_click_from_touch() {
    std::scoped_lock lock(frame_mutex);
    return frame.mouse_touch_click;
}

void inject_menu_press(int action) {
    int key = 0;
    if (action < 0) {
        key = TOUCH_L_KAT;
    } else if (action == 1) {
        key = TOUCH_R_KAT;
    } else if (action == 0) {
        key = TOUCH_L_DON;
    } else if (global_data.config) {
        key = global_data.config->keys.back_key;
    }
    if (key == 0) {
        return;
    }
    last_input_ms.store(get_current_ms(), std::memory_order_relaxed);
    std::scoped_lock lock(input_mutex);
    pressed_keys.emplace(key, 1.0f);
}

bool mouse_pressed(int button) {
    std::scoped_lock lock(frame_mutex);
    return button >= 0 && button < std::ssize(frame.mouse_pressed) && frame.mouse_pressed.test(button);
}

void show_cursor() {
#ifndef YATAIDON_USE_SDL2
    SDL_ShowCursor();
#else
    SDL_ShowCursor(SDL_ENABLE);
#endif
}

void hide_cursor() {
#ifndef YATAIDON_USE_SDL2
    SDL_HideCursor();
#else
    SDL_ShowCursor(SDL_DISABLE);
#endif
}
