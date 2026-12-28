#pragma once

#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../gfx.h" // IWYU pragma: keep
#include "../gfx/sdl_compat.h"
#include "../global_data.h"

extern std::atomic<bool> input_thread_running;
extern std::thread input_thread;

extern std::atomic<bool> touch_drum_pressed;

void input_polling_thread();
void poll_keyboard_once();
void poll_touch_once();

// --- Raw keyboard / mouse / clipboard (SDL) --------------------------------
// Keys are SDL_Scancode values. Per-frame state (pressed edges, typed characters, wheel) is
// snapshotted by poll_input_events(), which replaces poll_window_events().
void poll_input_events();
bool key_down(int scancode);
bool key_pressed(int scancode);
// Z-DON: this frame's key presses are used up (a text box: its Enter, arrows, letters reach nothing else)
void consume_frame_keys();
// Next key pressed this frame (scancode), 0 when none left; consumes it.
int key_pressed_next();
// Next typed codepoint this frame, 0 when none left; consumes it.
int char_pressed();
float mouse_wheel();
Vec2 mouse_position();
bool mouse_down(int button); // SDL_BUTTON_LEFT etc.
bool mouse_pressed(int button);
bool mouse_moved();            // Z-DON: the mouse (not a touch) moved this frame
bool mouse_click_from_touch(); // Z-DON: this frame's button press is SDL's copy of a touch
// Z-DON: a menu press as a drum gives it (zdon_mouse.h): -1 kat left, 1 kat right, 0 don, 2 the back key
void inject_menu_press(int action);
void show_cursor();
void hide_cursor();

// Check if a key was pressed since the last check
// This consumes the key press event
bool check_key_pressed(int key, float* strength = nullptr);

// Most recent controller button press, as the bare button number the
// config stores (-1 if none since the last call, which this consumes; 0 is
// a valid real button, so it can't double as the "no event" sentinel).
// Covers mapped gamepads and plain SDL joysticks alike.
int take_gamepad_button_pressed();

// Inject a discrete gamepad-style press into the shared input buffer. Button
// numbers use the same IDs stored in config.toml.
void submit_gamepad_button_press(int button, float strength = 1.0f);

// Z-DON: a hit on a pad (early_hit.h EARLY_HIT_*) of one player's drum, from any thread
void submit_drum_hit(PlayerNum player, int pad, float strength = 1.0f);
// game thread, once a frame while such a device is on: the keys submit_drum_hit sends (from the bindings)
void refresh_drum_hit_keys();

void start_midi_input(const MidiConfig& config);
void process_midi_events();
void shutdown_midi_input();
// Z-DON MIDI set-up (settings screen)
void ensure_midi_listening();               // watches the ports even with no device configured
std::vector<std::string> midi_port_names(); // the input ports seen so far
int midi_ports_version();                   // grows when that list changes
void midi_select_device(const std::string& device);
bool midi_device_connected();
void midi_reload_mapping(const MidiConfig& config); // [midi] notes / buttons / channel, applied at once
void midi_set_learning(bool on);                    // on: the next note-on is kept for midi_take_learned_note
int midi_take_learned_note();                       // -1 when none
void dev_inject_midi_note(int note, int velocity);  // dev hook YATAIDON_FAKE_MIDI

double get_last_input_ms();
double input_poll_rate_hz(); // Z-DON: the input thread's polls a second (0 before the first two seconds)

// Clear all buffered input events
// Useful when changing screens or locking input
void clear_input_buffers();
// Dev hook (YATAIDON_FAKE_KEYS): queue a key press as if typed in the game window
void dev_inject_key(int key);
void dev_inject_mouse(float x, float y, int button, float wheel); // Z-DON dev hook
void shutdown_sdl_joysticks();

// Platform-independent keyboard visibility control
void set_keyboard_visible(bool visible, const std::string& initial_text = {});

bool is_text_input_key(int key);
// Z-DON: a settings row is waiting for the key to bind: the exit key is only a key then (and just after)
void note_key_capture();
bool key_capture_recent();

// Enable/disable touch drum
void set_touch_drum_enabled(bool enabled);
// With the drum off, turn each finger press into a press_touch_drum() at that point.
void set_touch_taps_as_drum(bool enabled);

// Latest finger press since the last call, 0..1 across the window; works with the drum disabled
std::optional<Vec2> take_touch_tap();

// Latest finger to go down, 0..1 across the window; works with the drum disabled.
// Once the finger lifts, one call returns it with down == false and clears it.
struct TouchPointer {
    Vec2 start;
    Vec2 pos;
    bool down;
};
std::optional<TouchPointer> take_touch_pointer();
// Drops the current gesture; the rest of it (motion, lift) is ignored.
void clear_touch_pointer();
// A 0..1 window position in the skin's virtual canvas (tex.screen_width x tex.screen_height).
Vec2 touch_to_world(Vec2 normalized);
// take_touch_pointer() with start and pos in the canvas.
std::optional<TouchPointer> take_touch_pointer_world();
// A lifted gesture that stayed within the tap slop.
bool touch_is_tap(const TouchPointer& pointer);
// Feeds a tap at a canvas position to drum-driven menus: left third = left kat, right third = right kat,
// middle = don (player 1).
void press_touch_drum(Vec2 world);
// For drum-driven overlays on a TouchInput::SCREEN screen: call each frame to turn taps into drum hits.
void poll_touch_drum_taps();

// Also draws the touch back button where platform_touch_back_button() asks for one.
void draw_touch_drum(Camera2D camera);
void push_second_screen_touch(bool down, int id, float x, float y, int w, int h);

bool is_input_key_pressed(const std::vector<int>& keys, const std::vector<int>& gamepad_buttons,
                          float* strength = nullptr);
bool is_l_don_pressed(PlayerNum player_num = PlayerNum::ALL, float* strength = nullptr);
bool is_r_don_pressed(PlayerNum player_num = PlayerNum::ALL, float* strength = nullptr);
bool is_l_kat_pressed(PlayerNum player_num = PlayerNum::ALL, float* strength = nullptr);
bool is_r_kat_pressed(PlayerNum player_num = PlayerNum::ALL, float* strength = nullptr);
// Menu navigation: drum input plus arrow keys / Enter (not for P2)
bool menu_left_pressed(PlayerNum player_num = PlayerNum::ALL);
bool menu_right_pressed(PlayerNum player_num = PlayerNum::ALL);
bool menu_confirm_pressed(PlayerNum player_num = PlayerNum::ALL);

bool is_kat_held(bool left, PlayerNum player_num = PlayerNum::ALL);

// --- Unified keyboard text editing ---------------------------------------
// Result of one frame of keyboard-driven text-field editing.
enum class TextEditAction {
    None,
    Confirm,
    Cancel
};

// Polls the keyboard for text-field editing and applies the edits to `text`:
//   * Backspace removes one UTF-8 code point.
//   * Ctrl+V pastes the clipboard (first line only, UTF-8).
//   * Typed characters (GetCharPressed) are appended as UTF-8; `accept` may
//     reject a code point (return false to skip it).
//   * Enter / Escape (IsKeyPressed) and a typed '\n'/'\r' map to
//     Confirm / Cancel, which are returned so the caller can finalize or
//     abort its edit session.
TextEditAction poll_text_edit(std::string& text, const std::function<bool(int)>& accept = nullptr);

// Desktop: keeps SDL text input (and with it the OS IME) on only while a text field is being
// edited, i.e. poll_text_edit ran since the last call. Call once per frame after the screen update.
void sync_text_input();
