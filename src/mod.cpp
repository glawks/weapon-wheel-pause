// SPDX-License-Identifier: GPL-3.0-or-later
//
// Weapon Wheel Pause (originally by Moritz Wallinger and glawks): Going Commando's weapon quick select in Ratchet & Clank, running
// Going Commando's own code.
//
// The quick select is Going Commando's, copied (src/gc/*.c, from rac2-decomp): its update (the
// stick's sectors, the d-pad's neighbours, the click, the commit as Triangle is let go), its draw
// (the selected weapon's ammo and name; Ratchet & Clank's own ring), its init, and its pause: Triangle
// pressed in play opens Going Commando's game mode 4 with modal mode 7 (the gate, then
// UpdateModalState's case 7 and gfx_render_frame_extra_layers), which here runs in Ratchet & Clank's
// game mode 4, the freeze mode, with a freeze kind of the mod's own. The translation layer
// (src/gc/rac1_shim.hpp) runs it on Ratchet & Clank's memory and functions.
//
// Six hook points:
//   rac1.level.update_play          game mode 0's tick: Going Commando's gate before it; when the
//                                   gate opens the quick select, the tick is skipped (the world held)
//   rac1.freeze.update              the freeze mode's tick: the mod's kind runs UpdateModalState
//                                   (case 7), then the game's (the sound)
//   rac1.freeze.draw                the freeze mode's picture: the mod's kind draws Going Commando's
//                                   (the world and its HUD, no dialog)
//   rac1.hud.quick_select.init      the quick select's HUD record: Going Commando's init,
//   rac1.hud.quick_select.update    update and draw, paused or not ("Pause while open" off: Ratchet &
//   rac1.hud.quick_select.draw      Clank's own Triangle opens it, Going Commando's code runs it)
// The first three need OpenRAC with mod interface 1.39 and those hook points (sdk.lock's commit).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "openrac/games/rac1.hpp"
#include "openrac/mod.hpp"

#include "gc/rac1_shim.hpp"
#include "layout.hpp"
#include "overlay_label.hpp"
#include "mouse_wheel.hpp"


namespace {

namespace gcw = gc_weapon_wheel;
namespace gc = gc_weapon_wheel::gc;
namespace rac1 = openrac::rac1;

openrac::Mod* g_mod = nullptr;
gcw::OverlayLabel g_label;
const eqs_wheel_service_v1* eqs_page_service = nullptr;
// EQS 2.0.2+: the player's "Use in-game font for page label" choice. Absent: keep Oxanium.
const eqs_label_style_v1* eqs_label_style = nullptr;
// The label-style ABI must match EQS's copy: a 32-bit size, then the function pointer.
static_assert(std::is_standard_layout<eqs_label_style_v1>::value, "eqs_label_style_v1 layout");
static_assert(offsetof(eqs_label_style_v1, size) == 0, "eqs_label_style_v1 size offset");
static_assert(offsetof(eqs_label_style_v1, native_font) ==
                  (sizeof(std::uint32_t) + alignof(int (*)(void)) - 1) / alignof(int (*)(void)) *
                      alignof(int (*)(void)),
              "eqs_label_style_v1 native_font offset");
static_assert(sizeof(eqs_label_style_v1) ==
                  offsetof(eqs_label_style_v1, native_font) + sizeof(int (*)(void)),
              "eqs_label_style_v1 size");
bool owner_registered = false;
int wheel_owner_ready() {
    return owner_registered && eqs_page_service && eqs_page_service->page ? 1 : 0;
}
const eqs_wheel_owner_v1 wheel_owner{sizeof(eqs_wheel_owner_v1), wheel_owner_ready};
bool g_report_valid = false;
std::uint8_t g_report_high = 0xff;

gc::Shim& layer() { return gc::shim(); }

// EQS's in-game font choice, drawn as EQS draws it on its own wheel: one HUD line in the game's
// small font, a little below the full-size print's place.
constexpr float kSmallLabelDrop = 33.f;
constexpr float kSmallLabelScale = 1.f;
// Frames since the small label's HUD line was last set; -1 with no line up.
int g_hud_label_age = -1;
std::string g_label_path_logged;

bool eqs_wants_native_font() { return eqs_label_style && eqs_label_style->native_font() == 1; }

// Logged once per change, so testers can report which renderer drew the label.
void log_label_path(const std::string& path) {
    if (g_label_path_logged == path) return;
    g_label_path_logged = path;
    g_mod->info("Weapon Wheel Pause: in-game font page label drawn with " + path);
}
void clear_small_label() {
    if (g_hud_label_age < 0) return;
    g_mod->hud_text_set({});
    g_hud_label_age = -1;
}
// A HUD line stays until it is replaced, so it is taken off once the wheel stops drawing it.
void age_small_label() {
    if (g_hud_label_age < 0) return;
    // Allow a frame of slack between the HUD draw and the frame callback.
    if (++g_hud_label_age > 2 || !eqs_wants_native_font()) clear_small_label();
}
// For play and this mod's own pause: the pause counts as a menu phase, but its picture draws the
// game's HUD, and the HUD's lines with it. Other menus hide them. False: the caller prints the label.
bool publish_small_label(int x, int y, int lines, unsigned fade, const char* label) {
    const auto phase = g_mod->play_status().phase;
    if (phase != OPENRAC_PLAY_PLAYING && !(phase == OPENRAC_PLAY_MENU && layer().in_wheel_freeze())) {
        log_label_path("native print (play phase " + std::to_string(phase) + ")");
        return false;
    }
    const float screen_h = (lines == 448 || lines == 512) ? static_cast<float>(lines) : 448.f;
    openrac_hud_text line{};
    std::snprintf(line.text, sizeof line.text, "%s", label);
    line.x = std::clamp(static_cast<float>(x) / 512.f, 0.f, 1.f);
    line.y = std::clamp((static_cast<float>(y) + kSmallLabelDrop) / screen_h, 0.f, 1.f);
    line.scale = kSmallLabelScale;
    line.rgba[0] = line.rgba[1] = line.rgba[2] = 0xf0;
    line.rgba[3] = static_cast<std::uint8_t>((fade * 255u + 4u) / 8u);
    line.flags = OPENRAC_HUD_SMALL | OPENRAC_HUD_SHADOW;
    if (!g_mod->hud_text_set({line})) {
        log_label_path("native print (hud_text_set refused)");
        return false;
    }
    log_label_path("small HUD font");
    g_hud_label_age = 0;
    return true;
}

struct KeyboardWheelBindings {
    bool loaded = false;
    bool capture = true;
    float dead_zone = 30.f;
    std::vector<int> quick, previous, next, movement;
};
KeyboardWheelBindings g_keyboard;
bool g_keyboard_freeze = false;
bool g_mouse_capture_requested = false;
gcw::MouseWheelPointer g_mouse_pointer;

void append_binds(std::vector<int>& out, std::string_view value) {
    for (std::size_t i = 0; i < value.size();) {
        const auto start = value.find_first_not_of(", ", i);
        if (start == std::string_view::npos) break;
        const auto end = value.find_first_of(", ", start);
        const int bind = openrac::bind_from_name(value.substr(start, end == std::string_view::npos ? end : end-start));
        if (bind != OPENRAC_BIND_NONE) out.push_back(bind);
        if (end == std::string_view::npos) break;
        i = end + 1;
    }
}
void refresh_keyboard_bindings() {
    g_keyboard = {};
    for (const auto& entry : g_mod->mods()) {
        if (entry.id != "keyboard-mouse") continue;
        std::string quick, first, aim, crouch;
        bool has_quick = false;
        for (const auto& setting : g_mod->mod_settings(entry.index)) {
            if (setting.key == "quick_select") { quick = setting.value; has_quick = true; }
            else if (setting.key == "first_person") first = setting.value;
            else if (setting.key == "aim") aim = setting.value;
            else if (setting.key == "crouch") crouch = setting.value;
            else if (setting.key == "move_forward" || setting.key == "move_back" ||
                     setting.key == "move_left" || setting.key == "move_right")
                append_binds(g_keyboard.movement, setting.value);
            else if (setting.key == "capture_cursor") g_keyboard.capture =
                setting.value != "false" && setting.value != "0";
            else if (setting.key == "quick_select_dead_zone") {
                try {
                    const float zone = std::stof(setting.value);
                    if (std::isfinite(zone)) g_keyboard.dead_zone = std::clamp(zone, 5.f, 200.f);
                } catch (const std::exception&) {}
            }
        }
        if (!has_quick) {
            g_mod->warn("WWP keyboard: built-in keyboard-mouse bindings unavailable");
            return;
        }
        append_binds(g_keyboard.quick, quick);
        append_binds(g_keyboard.previous, first);
        append_binds(g_keyboard.previous, aim);
        append_binds(g_keyboard.next, crouch);
        g_keyboard.loaded = true;
        layer().log_once("eqs keyboard bindings", "WWP keyboard: Quick Select=" + quick +
                         "; L1=" + first + "/" + aim + "; R1=" + crouch);
        return;
    }
}
bool bind_held(const openrac::Input& input, const std::vector<int>& binds) {
    for (int bind : binds)
        if (input.held(bind) || input.pressed(bind)) return true;
    return false;
}
void restore_keyboard_wheel(std::uint32_t report, std::int32_t size) {
    const bool frozen = g_mod->loaded_level() >= 0 && layer().in_wheel_freeze();
    if (!frozen) {
        g_keyboard_freeze = false;
        g_mouse_pointer.reset();
        // On the return to play the built-in keyboard-mouse mod owns capture
        // again. Do not undo its request from this very same pad poll.
        if (g_mouse_capture_requested && g_mod->play_status().phase != OPENRAC_PLAY_PLAYING)
            g_mod->capture_mouse(false);
        g_mouse_capture_requested = false;
        return;
    }
    if (!g_keyboard_freeze) {
        refresh_keyboard_bindings();
        g_mouse_pointer.reset();
        g_keyboard_freeze = true;
    }
    if (!g_keyboard.loaded || !g_mod->has_input()) return;
    const auto input = g_mod->input();
    if (!input.focused() || input.overlay() || !bind_held(input, g_keyboard.quick)) {
        g_mouse_pointer.reset();
        if (g_mouse_capture_requested) g_mod->capture_mouse(false);
        g_mouse_capture_requested = false;
        return;
    }
    // The built-in mod releases its cursor in the dialog context. Restore
    // capture only during our own keyboard-held wheel, respecting its setting.
    if (g_keyboard.capture) {
        g_mod->capture_mouse(true);
        g_mouse_capture_requested = true;
    }
    // Direction keys take precedence over a previously accumulated mouse
    // direction. Leave the mapped keyboard stick alone, and let the next
    // mouse movement start a fresh direction when the keys are released.
    const bool keyboard_direction = bind_held(input, g_keyboard.movement);
    g_mouse_pointer.sample(input.tick(), input.mouse_dx(), input.mouse_dy(),
                           g_keyboard.dead_zone, keyboard_direction);
    auto memory = g_mod->memory();
    const auto before = memory.read<std::uint8_t>(report + 1);
    const auto after = eqs_restore_keyboard_report(before, true,
        bind_held(input, g_keyboard.previous), bind_held(input, g_keyboard.next));
    memory.write<std::uint8_t>(report + 1, after);
    if (size >= 6) {
        std::uint8_t x = 0x80, y = 0x80;
        if (g_mouse_pointer.stick(g_keyboard.dead_zone, x, y)) {
            memory.write<std::uint8_t>(report + 4, x);
            memory.write<std::uint8_t>(report + 5, y);
            layer().log_once("eqs mouse direction", "WWP keyboard: mouse Quick Select direction active");
        }
    }
    // Match the button pressures in OpenRAC's 18-byte report.
    if (size >= 18) {
        if (!(after & 0x10u)) memory.write<std::uint8_t>(report + 10, 0xff);
        if (!(after & 0x04u)) memory.write<std::uint8_t>(report + 14, 0xff);
        if (!(after & 0x08u)) memory.write<std::uint8_t>(report + 15, 0xff);
    }
}

// "Hold before pausing": the HUD-open request's countdown, Going Commando's 4 frames or longer.
int open_delay_frames(const std::string& choice) {
    if (choice == "going_commando") {
        return gc::kGcOpenDelay;
    }
    if (choice == "longer") {
        return gc::kOpenDelayLonger;
    }
    return gc::kOpenDelayLittleLonger;
}

void read_settings(openrac::Mod& mod) {
    layer().set_options(mod.setting<bool>("pause"), mod.setting<bool>("click"),
                        open_delay_frames(mod.setting<std::string>("open_delay")));
    layer().set_clank_pause(mod.setting<bool>("clank_pause"));
}

void connect() { layer().connect(g_mod->loaded_level()); }

// The first time each hook point runs, in the log.
void first(const char* hook) {
    layer().log_once(std::string("hook ") + hook, std::string("first call of ") + hook);
}

template <class Fn>
Fn optional_function(openrac::Mod& mod, const char* name) {
    return mod.function<Fn>(name);
}

// OpenRAC's interface 1.43 adds guest_block, the fourth member past 1.42's last. The SDK released so
// far is 1.42, so its place is spelled out here (the interface only grows at its end). Remove this
// for Mod::guest_block when sdk.lock has 1.43.
struct Api143 {
    openrac_api v142;
    void* other[4];  // play_card, text_table, ui_specials_item, moby_visual_register
    openrac_gaddr (*guest_block)(openrac_mod* mod, const char* name, std::uint32_t size, std::uint32_t align);
};
static_assert(OPENRAC_MOD_API_MINOR == 42, "use Mod::guest_block with an SDK of 1.43 or newer");
std::uint32_t guest_block(openrac::Mod& mod, std::uint32_t size) {
    const openrac_api& api = mod.api();
    if (api.api_minor < 43 || api.size < sizeof(Api143)) return 0;
    const auto call = reinterpret_cast<const Api143&>(api).guest_block;
    return call != nullptr ? call(mod.handle(), "weapon pictures", size, 64) : 0;
}

void connect_game(openrac::Mod& mod, bool ntsc) {
    gc::Game& g = layer().game;
    openrac::Mod* m = &mod;
    g.memory = gc::Memory{mod.memory().base()};
    g.disc = gcw::disc_for(ntsc);
    const gcw::FunctionNames n = gcw::function_names(ntsc);

    g.relocate = [m](std::uint32_t a) { return m->relocate_level(0, a); };
    g.relocate_exe = [m](std::uint32_t a) { return m->relocate(a); };
    // A level's copy of a function, at its place from the decomps' catalogues (layout.hpp): taken
    // only when the disc's function table has the function of that name there.
    g.code_matches = [m](std::uint32_t address, const char* name) {
        using Any = void (*)();
        const Any at = m->function_at<Any>(address);
        return at != nullptr && at == m->function<Any>(name);
    };
    using V = void (*)();
    using VI = void (*)(int);
    using II = int (*)(int);
    const auto freeze_init = mod.required_function<void (*)(unsigned int, int, int)>(n.mode_freeze_init);
    g.mode_freeze_init = [freeze_init](int kind, int a, int b) { freeze_init(static_cast<unsigned int>(kind), a, b); };
    g.update_hud_elements = mod.required_function<II>(n.update_hud_elements);
    if (const auto help = optional_function<V>(mod, n.help_update)) {
        g.help_update = help;
    }
    g.music_unpause = mod.required_function<V>(n.music_unpause);
    g.music_pause = mod.required_function<VI>(n.music_pause);
    g.snd_pause_group = mod.required_function<VI>(n.snd_pause_group);
    g.snd_continue_group = mod.required_function<VI>(n.snd_continue_group);
    const auto flush = mod.required_function<int (*)()>(n.snd_flush);
    g.snd_flush = [flush] { flush(); };
    g.draw_hud_sprite = mod.required_function<void (*)(int, int, int, int, int, int)>(n.draw_hud_sprite);
    g.get_icon_frame = mod.required_function<int (*)(int, int)>(n.get_icon_frame);
    const auto frame = mod.required_function<void (*)(std::uint32_t, int, int, int, unsigned int, int)>(n.hud_frame);
    g.hud_frame = [frame](std::uint32_t rec, int f, int x, int y, std::uint32_t scale, int alpha) {
        frame(rec, f, x, y, scale, alpha);
    };
    // FontPrintCenter takes the text's game address: the text goes on the game's stack for the call.
    const auto print = mod.required_function<int (*)(int, int, unsigned long long, int, int)>(n.font_print_center);
    g.font_print_center = [m, print](int x, int y, std::uint32_t colour, const char* text, int length) {
        const std::size_t size = std::strlen(text) + 1;
        const openrac::StackFrame frame(*m, static_cast<std::uint32_t>(size));
        std::memcpy(m->memory().pointer(frame.address()), text, size);
        print(x, y, colour, static_cast<int>(frame.address()), length);
    };
    const auto msg = mod.required_function<int (*)(int)>(n.msg_string);
    g.msg_string = [msg](int id) { return static_cast<std::uint32_t>(msg(id)); };
    const auto tween = mod.required_function<unsigned long long (*)(unsigned int, unsigned int, float)>(n.fast_tween_color);
    g.fast_tween_color = [tween](std::uint32_t a, std::uint32_t b, float t) { return static_cast<std::uint32_t>(tween(a, b, t)); };
    // hud_screen_position writes through pointers to its x and y: they go on the game's stack.
    const auto position = mod.required_function<int (*)(std::uint32_t, std::uint32_t, std::uint32_t)>(n.hud_screen_position);
    g.hud_screen_position = [m, position](std::uint32_t rec, int& x, int& y) {
        const openrac::StackFrame frame(*m, 8);
        const openrac::Memory memory = m->memory();
        memory.write<std::int32_t>(frame.address(), x);
        memory.write<std::int32_t>(frame.address() + 4, y);
        position(rec, frame.address(), frame.address() + 4);
        x = memory.read<std::int32_t>(frame.address());
        y = memory.read<std::int32_t>(frame.address() + 4);
    };
    g.show_health_hud = mod.required_function<int (*)()>(n.show_health_hud);
    g.hud_keep_visible = mod.required_function<int (*)(int, int)>(n.hud_keep_visible);
    const auto queue = mod.required_function<int (*)(int, int, int, int, int, int, int)>(n.queue_animation_update);
    g.queue_animation_update = [queue](int key, int a, std::uint32_t init, std::uint32_t update, std::uint32_t draw,
                                       std::uint32_t data, int b) {
        return queue(key, a, static_cast<int>(init), static_cast<int>(update), static_cast<int>(draw),
                     static_cast<int>(data), b);
    };
    g.remove_hud_item = mod.required_function<II>(n.remove_hud_item);
    g.append_gif_transfer_packet = mod.required_function<V>(n.append_gif_transfer_packet);
    g.draw_debug_profiler = mod.required_function<V>(n.draw_debug_profiler);
    const auto bank = mod.required_function<int (*)(int, int, int)>(n.play_bank_sound);
    g.play_click = [bank] { bank(0, 1, 0); };

    // The math: Ratchet & Clank's own where its build has them by these names.
    if (const auto f = optional_function<float (*)(float)>(mod, n.square_root)) g.square_root = f;
    if (const auto f = optional_function<float (*)(float, float)>(mod, n.fast_arc_tan)) g.fast_arc_tan = f;
    if (const auto f = optional_function<float (*)(float, float)>(mod, n.diff_rots)) g.diff_rots = f;
    if (const auto f = optional_function<float (*)(float, float)>(mod, n.sub_rots)) g.sub_rots = f;
    if (const auto f = optional_function<float (*)(float)>(mod, n.normalize_angle)) g.normalize_angle = f;
    if (const auto f = optional_function<float (*)(float, float)>(mod, n.add_rots)) g.add_rots = f;
    if (const auto f = optional_function<float (*)(float)>(mod, n.sin)) g.sin = f;
    if (const auto f = optional_function<float (*)(float)>(mod, n.cos)) g.cos = f;
    if (const auto f = optional_function<float (*)(int)>(mod, n.int_to_float)) g.int_to_float = f;
    if (const auto f = optional_function<int (*)(float)>(mod, n.float_to_int)) g.float_to_int = f;

    // Discover EQS on demand: either mod may be loaded first.
    g.eqs_page = [](uint32_t event, uint32_t held, eqs_wheel_page_v2* out) -> int {
        if (!wheel_owner_ready()) return 0;
        return eqs_page_service->page(event, held, out);
    };
    g.report_buttons = [](std::uint32_t held) {
        return g_report_valid ? eqs_report_buttons(held, g_report_high) : held;
    };
    g.eqs_label = [m, ntsc](int x, int y, unsigned fade, const char* label) {
        const auto lines = m->memory().read<std::int32_t>(m->relocate(ntsc ? 0x0013E504u : 0x0013E604u));
        const float sy = (lines == 448 || lines == 512) ? 448.f / lines : 1.f;
        // Asked on every draw, so a change in the launcher applies while the game runs.
        if (eqs_wants_native_font()) {
            g_label.clear();
            // Refused: the shim prints the label in the game's own (large) font.
            return publish_small_label(x, y, lines, fade, label);
        }
        return g_label.publish(static_cast<float>(x), y * sy, fade, label);
    };
    g.eqs_label_clear = [] {
        g_label.clear();
        clear_small_label();
    };
    g.guest_block = [m](std::uint32_t size) { return guest_block(*m, size); };
    g.log = [m](const char* what) { m->warn(std::string("Weapon Wheel Pause: ") + what); };
    g.info = [m](const char* what) { m->info(std::string("Weapon Wheel Pause: ") + what); };
}

void load(openrac::Mod& mod) {
    if (mod.game() != "rac1") {
        throw openrac::Error("this mod is for Ratchet & Clank");
    }
    const bool ntsc = mod.version() == "ntsc";
    if (!ntsc && mod.version() != "pal") {
        throw openrac::Error("this mod knows the PAL and NTSC-U discs only");
    }
    g_mod = &mod;
    connect_game(mod, ntsc);
    read_settings(mod);
    g_label.init(mod);
    if (mod.has_services()) {
        owner_registered = mod.provide(WWP_WHEEL_SERVICE, EQS_WHEEL_SERVICE_VERSION, wheel_owner);
        if (owner_registered) {
            mod.on_mods_loaded([&mod]() {
                const auto* service = mod.service<eqs_wheel_service_v1>(EQS_WHEEL_SERVICE, EQS_WHEEL_SERVICE_VERSION);
                if (service && service->size >= sizeof(eqs_wheel_service_v1) && service->page) {
                    eqs_page_service = service;
                    mod.info("Weapon Wheel Pause: EQS wheel-page service connected");
                }
                const auto* style = mod.service<eqs_label_style_v1>(EQS_LABEL_SERVICE, EQS_LABEL_SERVICE_VERSION);
                if (style && style->size >= sizeof(eqs_label_style_v1) && style->native_font) {
                    eqs_label_style = style;
                    mod.info("Weapon Wheel Pause: EQS label-style service connected");
                }
            });
        } else mod.warn("Weapon Wheel Pause: could not register EQS wheel-owner service");
    }
    g_report_valid = false;
    mod.hook<rac1::Pad_ProcessReport>([ntsc](auto original, std::uint32_t pad,
                                            std::uint32_t report, std::int32_t size) {
        // The port builds this active-low report after controller and keyboard
        // remapping, before the game's own reader (or EQS) filters input.
        if (pad == g_mod->relocate(gcw::disc_for(ntsc).pad)) {
            g_report_valid = report != 0 && size >= 2;
            if (g_report_valid) {
                restore_keyboard_wheel(report, size);
                g_report_high = g_mod->memory().read<std::uint8_t>(report + 1);
            }
        }
        original(pad, report, size);
    });
    mod.on_frame([] {
        age_small_label();
        const auto status = g_mod->play_status();
        if (g_mod->loaded_level() < 0 ||
            (status.phase != OPENRAC_PLAY_PLAYING && status.phase != OPENRAC_PLAY_MENU))
            g_label.clear();
    });

    mod.hook<rac1::Level_UpdatePlay>([](auto original) {
        connect();
        first("rac1.level.update_play");
        layer().update_play([&] { original(); });
    });
    mod.hook<rac1::Freeze_Update>([](auto original) {
        connect();
        first("rac1.freeze.update");
        layer().freeze_update([&] { original(); });
    });
    mod.hook<rac1::Freeze_Draw>([](auto original) {
        connect();
        first("rac1.freeze.draw");
        layer().freeze_draw([&] { original(); });
    });
    mod.hook<rac1::Hud_QuickSelect_Init>([](auto, std::uint32_t record) {
        connect();
        first("rac1.hud.quick_select.init");
        layer().selector_init(record);
    });
    mod.hook<rac1::Hud_QuickSelect_Update>([](auto, std::uint32_t record) {
        connect();
        first("rac1.hud.quick_select.update");
        layer().selector_update(record);
    });
    mod.hook<rac1::Hud_QuickSelect_Draw>([](auto, std::uint32_t record) -> std::int32_t {
        connect();
        first("rac1.hud.quick_select.draw");
        return layer().selector_draw(record);
    });

    if (mod.has_settings_set()) {
        mod.on_settings([] { read_settings(*g_mod); });
    }
    mod.info("Weapon Wheel Pause: Going Commando's quick select on Triangle (its own code)");
}

}  // namespace

OPENRAC_MOD_CPP("weapon-wheel-pause", "2.0.5", load)
