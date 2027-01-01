// SPDX-License-Identifier: GPL-3.0-or-later
//
// The translation layer with the copied Going Commando code (src/gc/*.c) on a fake Ratchet & Clank:
// a game memory filled with a quick select's words and tables at the disc's addresses, and fake
// game functions that do what Ratchet & Clank's do with them (mode_freeze_init, queue_animation_update
// and update_hud_elements on one HUD record, the sound and music calls counted, the draws recorded).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "gc/rac1_shim.hpp"
#include "layout.hpp"
#include "mouse_wheel.hpp"

namespace {

namespace gcw = gc_weapon_wheel;
namespace gc = gc_weapon_wheel::gc;

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(cond)) {                                                                \
            ++g_failures;                                                             \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                             \
    } while (0)

#define CHECK_EQ(a, b)                                                                              \
    do {                                                                                            \
        ++g_checks;                                                                                 \
        const long long va = static_cast<long long>(a), vb = static_cast<long long>(b);             \
        if (va != vb) {                                                                             \
            ++g_failures;                                                                           \
            std::fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, va, vb); \
        }                                                                                           \
    } while (0)

constexpr float kPi = 3.1415927f;
constexpr std::uint32_t kMemory = 0x200000;
// The quick select's HUD record (hud_chan_slots + 3 * 0x90 on PAL) and a place for the game's texts.
constexpr std::uint32_t kRecord = 0x00199C60u + 3 * 0x90;
constexpr std::uint32_t kTexts = 0x001E0000u;
constexpr std::uint32_t kStack = 0x001F0000u;
// The fake level's callbacks (as queue_animation_update stores them).
constexpr std::uint32_t kInitCode = 0x00238478u, kUpdateCode = 0x00238530u, kDrawCode = 0x00238C30u;

struct Sprite {
    int frame, x, y, w, h, alpha;
    std::uint32_t tint;
};
struct Text {
    int x, y;
    std::uint32_t colour;
    std::string text;
};

// Game memory as the port lays it out: the whole 32-bit address space reserved, and only the game's
// RAM and the guest stack accessible, so that an address anywhere else stops the test.
class GuestSpace {
public:
    GuestSpace() {
#if defined(_WIN32)
        m_base = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kSpace, MEM_RESERVE, PAGE_NOACCESS));
        const bool ok = m_base != nullptr &&
                        VirtualAlloc(m_base, kMemory, MEM_COMMIT, PAGE_READWRITE) != nullptr &&
                        VirtualAlloc(m_base + gc::kGuestStackBottom, kStackBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
        void* at = mmap(nullptr, kSpace, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        m_base = at == MAP_FAILED ? nullptr : static_cast<std::uint8_t*>(at);
        const bool ok = m_base != nullptr && mprotect(m_base, kMemory, PROT_READ | PROT_WRITE) == 0 &&
                        mprotect(m_base + gc::kGuestStackBottom, kStackBytes, PROT_READ | PROT_WRITE) == 0;
#endif
        if (!ok) {
            std::fprintf(stderr, "could not reserve the fake game's memory\n");
            std::abort();
        }
    }
    ~GuestSpace() {
#if defined(_WIN32)
        VirtualFree(m_base, 0, MEM_RELEASE);
#else
        munmap(m_base, kSpace);
#endif
    }
    GuestSpace(const GuestSpace&) = delete;
    GuestSpace& operator=(const GuestSpace&) = delete;
    std::uint8_t* data() const { return m_base; }

private:
    static constexpr std::size_t kSpace = std::size_t{1} << 32;
    static constexpr std::size_t kStackBytes = gc::kGuestStackTop - gc::kGuestStackBottom;
    std::uint8_t* m_base = nullptr;
};

// The fake game.
struct Fake {
    GuestSpace ram;
    gcw::Disc d{};
    gc::Memory m{};
    int handle_next = 100;
    int pause_group = 0, continue_group = 0, music_pauses = 0, music_unpauses = 0, flushes = 0, clicks = 0;
    int sound_updates = 0, play_ticks = 0, help_updates = 0, health_shown = 0, bolts_shown = 0;
    int removed = 0, freeze_inits = 0;
    std::uint32_t tint = UINT32_MAX;
    std::vector<Sprite> sprites;
    std::vector<Text> texts;
    std::vector<int> frames_drawn;
    int renders = 0;
    std::uint32_t next_text = kTexts;
    bool opener = false;       // Ratchet & Clank's own Triangle opener in the play tick
    bool rac1_timers = false;  // Ratchet & Clank's own double-tap timers in the play tick
    bool rac1_switch = false;  // Ratchet & Clank's hero_switch_item after them, the same tick
    bool match_code = true;    // whether the function table has the callbacks at their places
    bool block_selector = false;  // queue_animation_update refuses the quick select's record
    bool match_radial = true;     // whether the function table has Clank's radial at its places
    std::int32_t radial_choice = -1;
    bool radial_masks = false;  // the radial asked UpdatePad's mode 2 for the next poll  // radial_select_choice, as Ratchet & Clank's radial leaves it
    int level = 0;
    int swaps = 0;
    std::int32_t last_mode = 0;
    std::vector<std::string> logs;
    // The logs with the request trace's "(tap timer,window)" groups left out.
    static std::string plain(const std::string& l) {
        std::string out;
        int depth = 0;
        for (char c : l) {
            if (c == '(' && !out.empty() && (out.back() == 'H' || out.back() == '-')) {
                ++depth;
                continue;
            }
            if (depth > 0) {
                depth -= c == ')' ? 1 : 0;
                continue;
            }
            out += c;
        }
        return out;
    }
    bool traced(const char* what) const {
        for (const std::string& l : logs) {
            if (plain(l).find(what) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    int count_traced(const char* what) const {
        int n = 0;
        for (const std::string& l : logs) {
            n += plain(l).find(what) != std::string::npos ? 1 : 0;
        }
        return n;
    }
    bool logged(const char* what) const {
        for (const std::string& l : logs) {
            if (l.find(what) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    int count_logs(const char* what) const {
        int n = 0;
        for (const std::string& l : logs) {
            n += l.find(what) != std::string::npos ? 1 : 0;
        }
        return n;
    }

    template <class T> T rd(std::uint32_t a) const { return m.read<T>(a); }
    template <class T> void wr(std::uint32_t a, T v) const { m.write<T>(a, v); }

    std::uint32_t text(const char* s) {
        const std::uint32_t at = next_text;
        std::memcpy(ram.data() + at, s, std::strlen(s) + 1);
        next_text += static_cast<std::uint32_t>(std::strlen(s) + 1);
        return at;
    }

    // Ratchet & Clank's queue_animation_update on the one record of slot 3 (others: a handle).
    int queue(int key, int, std::uint32_t init, std::uint32_t update, std::uint32_t draw, std::uint32_t, int) {
        if (key != gc::kSelectorKey) {
            return handle_next++;
        }
        if (block_selector) {
            return 0;
        }
        if (rd<std::uint32_t>(kRecord + 0x30) == init && rd<std::uint32_t>(kRecord + 0x34) == update &&
            rd<std::uint32_t>(kRecord + 0x38) == draw) {
            return rd<std::int32_t>(kRecord + 0x64);
        }
        wr<std::uint32_t>(kRecord + 0x30, init);
        wr<std::uint32_t>(kRecord + 0x34, update);
        wr<std::uint32_t>(kRecord + 0x38, draw);
        wr<std::int32_t>(kRecord + 0x64, handle_next);
        wr<std::int32_t>(kRecord + 0x68, 1);
        wr<std::int32_t>(kRecord + 0x7C, 0);
        wr<std::int32_t>(kRecord + 0x70, 0);
        return handle_next++;
    }
    int remove(int handle) {
        if (rd<std::int32_t>(kRecord + 0x64) == handle) {
            wr<std::uint32_t>(kRecord + 0x30, 0xFFFF);
            wr<std::uint32_t>(kRecord + 0x34, 0);
            wr<std::uint32_t>(kRecord + 0x38, 0);
            ++removed;
            return 1;
        }
        return 0;
    }
    // OpenRAC's quick select pages for the weapons mods add (port/game/common/mod_weapon_wheel.inc):
    // the pages after the game's own, as item ids (none empty: no paging). R1 turns the page, and the
    // page shown is a copy on the guest stack around the hook's update and draw.
    bool paging = false;
    std::vector<std::array<std::int32_t, 8>> mod_pages;
    std::size_t mod_page = 0;
    void with_mod_page(const std::function<void()>& call) {
        const std::uint32_t old_table = rd<std::uint32_t>(d.slot_tables);
        const std::int32_t old_index = rd<std::int32_t>(d.page);
        const std::uint32_t frame = gc::kGuestStackTop - 0x1000, slots = frame + 64;
        std::memset(ram.data() + frame, 0, 64);
        std::memcpy(ram.data() + slots, ram.data() + rd<std::uint32_t>(old_table), gc::kPageBytes);
        for (std::uint32_t i = 0; mod_page != 0 && i < 8; ++i) {
            const std::int32_t id = mod_pages[mod_page - 1][i];
            wr<std::int32_t>(slots + i * 28, id != 0 ? 0xE900 + id : 0);
            wr<std::int32_t>(slots + i * 28 + 0x18, id);
        }
        wr<std::uint32_t>(frame, slots);
        wr<std::uint32_t>(d.slot_tables, frame);
        wr<std::int32_t>(d.page, 0);
        call();
        wr<std::uint32_t>(d.slot_tables, old_table);
        wr<std::int32_t>(d.page, old_index);
    }
    void selector_update() {
        if (!paging) {
            gc::shim().selector_update(kRecord);
            return;
        }
        const std::uint32_t pressed = rd<std::uint32_t>(d.pad + gcw::kPadPressed);
        if (!mod_pages.empty() && (rd<std::uint32_t>(d.pad + gcw::kPadHeld) & 0x10) != 0 && (pressed & 0x08) != 0) {
            mod_page = (mod_page + 1) % (mod_pages.size() + 1);
            std::int32_t focus = 0;
            while (mod_page != 0 && focus < 8 && mod_pages[mod_page - 1][static_cast<std::size_t>(focus)] == 0) ++focus;
            wr<std::int32_t>(kRecord + gcw::kRecordSelected, focus);
            wr<std::uint32_t>(d.pad + gcw::kPadPressed, pressed & ~0x08u);
        }
        with_mod_page([] { gc::shim().selector_update(kRecord); });
    }
    void selector_draw() {
        if (!paging) {
            gc::shim().selector_draw(kRecord);
            return;
        }
        std::int32_t saved[8];
        std::memcpy(saved, ram.data() + d.slot_items, sizeof saved);
        if (mod_page != 0) {
            std::memcpy(ram.data() + d.slot_items, mod_pages[mod_page - 1].data(), sizeof saved);
        }
        with_mod_page([] { gc::shim().selector_draw(kRecord); });
        std::memcpy(ram.data() + d.slot_items, saved, sizeof saved);
    }
    bool open() const { return rd<std::uint32_t>(kRecord + 0x34) != 0; }
    bool radial() const {
        const gcw::RadialCallbacks cb = gcw::radial_callbacks(d.ntsc, level);
        return cb.update != 0 && rd<std::uint32_t>(kRecord + 0x34) == cb.update;
    }
    // Ratchet & Clank's initialize_four_slot_hud_selector and its radial's update
    // (weapon_hud_and_counters.c:1460-1590), cut to what the pause sees: the stick's four sectors,
    // radial_select_choice while Triangle is up, the fade, the close.
    void radial_init() {
        wr<std::int32_t>(d.slot_count, 4);
        wr<std::int32_t>(kRecord + 0x74, -2);
        wr<std::int32_t>(kRecord + 0x78, 30);
    }
    void radial_update() {
        wr<std::int32_t>(kRecord + 0x6C, 0x18);
        // g_controller_state.mode = 2: the next poll keeps only Start and Select in the masked words.
        radial_masks = true;
        const float x = rd<float>(d.pad + gcw::kPadStickX), y = rd<float>(d.pad + gcw::kPadStickY);
        const float len = std::sqrt(x * x + y * y);
        if (len > 0.9f) {
            const float ang = std::atan2(y / len, x / len);
            wr<std::int32_t>(kRecord + 0x74,
                             static_cast<int>((ang + 2 * kPi + kPi / 2 + kPi / 4) * (4 / (2 * kPi))) % 4);
        }
        std::uint8_t f0 = rd<std::uint8_t>(kRecord + 0x70);
        if (!(rd<std::uint32_t>(d.pad + gcw::kPadHeldUnmasked) & 0x10)) {
            const std::int32_t sel = rd<std::int32_t>(kRecord + 0x74);
            radial_choice = sel < 0 ? 0 : 0x30 + sel;
            if (f0 != 0) --f0;
        } else if (f0 < 8) {
            ++f0;
        }
        wr<std::uint8_t>(kRecord + 0x70, f0);
        if (f0 == 0) {
            remove(rd<std::int32_t>(kRecord + 0x64));
            wr<std::int32_t>(kRecord + 0x6C, -6);
        }
    }
    // update_hud_elements(1): the record's pending init, then its update.
    int update_hud(int) {
        if (rd<std::int32_t>(kRecord + 0x68) != 0) {
            wr<std::int32_t>(kRecord + 0x68, 0);
            if (radial()) {
                radial_init();
            } else {
                mod_page = 0;
                gc::shim().selector_init(kRecord);
            }
        }
        if (radial()) {
            radial_update();
        } else if (open()) {
            selector_update();
        }
        return 0;
    }
    // mode_freeze_init as freeze.c:45 does it.
    void freeze_init(int kind, int, int) {
        ++freeze_inits;
        if (rd<std::int32_t>(d.game_mode) != 3) {
            ++pause_group;
            ++music_pauses;
        }
        wr<std::int32_t>(d.mode_freeze_info + 0x14, rd<std::int32_t>(d.game_mode));
        wr<std::int32_t>(d.game_mode, 4);
        wr<std::int32_t>(d.mode_freeze_info, kind);
    }
    // update_mode_freeze for a kind it has no case for: the sound, then the tail once the mode is left.
    void freeze_original() {
        ++sound_updates;
        const std::int32_t mode = rd<std::int32_t>(d.game_mode);
        if (mode != 3 && mode != 4) {
            ++continue_group;
            ++music_unpauses;
            ++flushes;
        }
    }
    // handle_pause_input: Ratchet & Clank's own Triangle opener (when asked), then the HUD's update.
    void play_original() {
        ++play_ticks;
        // The hero's update: Clank's antenna glow set at the antenna's tip.
        if (rd<std::uint8_t>(d.hero + gcw::kHeroVehicleMode) == 1) {
            wr<float>(d.hero + gcw::kHeroGlowPosition + 8, 5.0f);
        }
        if (rac1_timers) {
            hero_timers();
        }
        if (rac1_switch) {
            hero_switch();
        }
        if (opener && (rd<std::uint32_t>(d.pad + gcw::kPadPressed) & 0x10) != 0) {
            if (rd<std::uint8_t>(d.hero + gcw::kHeroVehicleMode) == 1) {
                const gcw::RadialCallbacks cb = gcw::radial_callbacks(d.ntsc, level);
                queue(3, 0, cb.init, cb.update, cb.draw, 0, 0);
            } else {
                const gcw::LevelCallbacks cb = gcw::level_callbacks(d.ntsc, level);
                queue(3, 0, cb.selector_init, cb.selector_update, cb.selector_draw, 0, 0);
            }
        }
        update_hud(1);
    }
    // Ratchet & Clank's hero_switch_item for slot 0 (hero_animation_slots.c): a pending item other than
    // the one taken becomes it; the quick swap item takes the last weapon, the last weapon the new
    // item (here the hand changes at once).
    void hero_switch() {
        const std::uint32_t h = d.hero;
        const std::int32_t u = rd<std::int32_t>(h + gcw::kHeroPendingItem);
        if (u == 0) {
            return;
        }
        if (u != rd<std::int32_t>(h + gcw::kHeroRequestedItem)) {
            if (u != 0x24 && rd<std::int32_t>(h + gcw::kHeroItem) != 8) {
                wr<std::int32_t>(d.quick_swap_item, rd<std::int32_t>(d.last_weapon));
            }
            wr<std::int32_t>(h + gcw::kHeroRequestedItem, u);
            wr<std::int32_t>(d.last_weapon, u);
            wr<std::int32_t>(h + gcw::kHeroItem, u);
        }
        wr<std::int32_t>(h + gcw::kHeroPendingItem, 0);
    }
    // Ratchet & Clank's own double tap (hero_update_transitions, hero_item_input_and_hud.c:142-170).
    void hero_timers() {
        const std::uint32_t h = d.hero;
        const int twenty = d.ntsc ? 20 : 17;
        for (std::uint32_t t : {h + gcw::kHeroTapTimer, h + gcw::kHeroTapWindow}) {
            const std::int16_t v = rd<std::int16_t>(t);
            if (v != 0) {
                wr<std::int16_t>(t, static_cast<std::int16_t>(v - 1));
            }
        }
        if (rd<std::uint32_t>(d.pad + gcw::kPadPressed) & 0x10) {
            wr<std::int16_t>(h + gcw::kHeroTapTimer, static_cast<std::int16_t>(twenty));
        }
        if ((rd<std::int16_t>(h + gcw::kHeroTapTimer) != 0 || rd<std::int16_t>(h + gcw::kHeroTapWindow) != 0) &&
            (rd<std::uint32_t>(d.pad + gcw::kPadRawReleased) & 0x10)) {
            if (rd<std::int16_t>(h + gcw::kHeroTapWindow) == 0) {
                wr<std::int16_t>(h + gcw::kHeroTapWindow, static_cast<std::int16_t>(twenty));
            } else {
                const std::int32_t swap = rd<std::int32_t>(d.quick_swap_item);
                const std::int32_t item = rd<std::int32_t>(h + gcw::kHeroItem);
                const std::int32_t next = item == 8 ? rd<std::int32_t>(d.last_weapon) : swap;
                if (next != 0 && item != swap) {
                    wr<std::int32_t>(h + gcw::kHeroPendingItem, next);
                    wr<std::int16_t>(h + gcw::kHeroTapTimer, 0);
                    wr<std::int16_t>(h + gcw::kHeroTapWindow, 0);
                    ++swaps;
                }
            }
        }
    }

    // The pad, as UpdatePad leaves it after a poll: held and the edges, and the history.
    std::uint32_t last_held = 0;
    void poll(std::uint32_t held, float x = 0.0f, float y = 0.0f) {
        // The level's main loop: the ticks since the game mode changed start over at a change.
        const std::int32_t mode = rd<std::int32_t>(d.game_mode);
        if (mode != last_mode) {
            wr<std::int32_t>(d.cinematic_frames, 0);
            last_mode = mode;
        }
        const std::uint32_t pressed = held & ~last_held;
        const std::uint32_t released = last_held & ~held;
        last_held = held;
        const std::uint32_t p = d.pad;
        // UpdatePad's masks (pad.c:247-264): mode 2 keeps only 0x900 in the masked words.
        // (Modelled for the radial only, which sets it each tick it runs.)
        const std::uint32_t keep = radial_masks ? 0x900u : 0xFFFFFFFFu;
        radial_masks = false;
        wr<std::uint32_t>(p + gcw::kPadHeld, held & keep);
        wr<std::uint32_t>(p + gcw::kPadPressed, pressed & keep);
        wr<std::uint32_t>(p + 0x1A8, released & keep);
        wr<std::uint32_t>(p + gcw::kPadRawReleased, released);
        wr<std::uint32_t>(p + gcw::kPadHeldUnmasked, held);
        wr<std::uint32_t>(p + gcw::kPadPressedUnmasked, pressed);
        wr<float>(p + gcw::kPadStickX, x);
        wr<float>(p + gcw::kPadStickY, y);
        wr<std::int32_t>(p + gcw::kPadStickMoved, (x != 0.0f || y != 0.0f) ? 1 : 0);
        std::int16_t head = rd<std::int16_t>(p + gcw::kPadHistIdx);
        wr<std::uint32_t>(p + gcw::kPadHistory + 4u * static_cast<std::uint32_t>(head), pressed);
        wr<std::int16_t>(p + gcw::kPadHistIdx, static_cast<std::int16_t>((head + 1) % 30));
        const std::int32_t count = rd<std::int32_t>(p + gcw::kPadHistCount);
        wr<std::int32_t>(p + gcw::kPadHistCount, count < 30 ? count + 1 : 30);
        wr<std::int32_t>(d.cinematic_frames, rd<std::int32_t>(d.cinematic_frames) + 1);
        wr<std::int32_t>(d.level_frame_counter, rd<std::int32_t>(d.level_frame_counter) + 1);
        wr<std::int32_t>(d.rendered_frame_count, rd<std::int32_t>(d.rendered_frame_count) + 1);
    }
};

Fake* g_fake = nullptr;

// The slot assignment: eight items, slot 3 empty; item 0x18 in slot 7.
constexpr std::int32_t kItems[8] = {0x10, 0x11, 0x12, 0, 0x13, 0x14, 0x15, 0x18};

// exe_shift: the program loaded keeps the executable's game mode word that much further on (its
// own word left at the executable's address holds a 5).
void set_up(Fake& f, bool ntsc, bool pause, std::uint32_t exe_shift = 0) {
    g_fake = &f;
    gc::shim() = gc::Shim{};
    f.d = gcw::disc_for(ntsc);
    const std::uint32_t exe_mode = f.d.game_mode;
    f.d.game_mode += exe_shift;
    // The fake has one HUD record, at PAL's place, for both discs.
    f.d.hud_chan_slots = kRecord - 3 * 0x90;
    f.m = gc::Memory{f.ram.data()};
    const gcw::Disc& d = f.d;
    f.wr<float>(d.frame_scale, ntsc ? 1.0f : 50.0f / 60.0f);
    for (int i = 0; i < 8; ++i) {
        f.wr<std::int32_t>(d.slot_items + 4u * static_cast<std::uint32_t>(i), kItems[i]);
    }
    for (std::uint32_t id = 1; id < 0x20; ++id) {
        f.wr<std::uint16_t>(d.item_defs + id * gcw::kItemDefStride + gcw::kItemDefIcon, static_cast<std::uint16_t>(0xE900 + id));
        f.wr<std::int16_t>(d.item_defs + id * gcw::kItemDefStride + gcw::kItemDefName, static_cast<std::int16_t>(0x100 + id));
        f.wr<std::int16_t>(d.item_defs + id * gcw::kItemDefStride + gcw::kItemDefGoldName, static_cast<std::int16_t>(0x200 + id));
        f.wr<std::uint16_t>(d.item_price + id * gcw::kPriceStride + gcw::kPriceUsesAmmo, id == 0x12 ? 0 : 1);
        f.wr<std::uint16_t>(d.item_price + id * gcw::kPriceStride + gcw::kPriceMaxAmmo, 40);
        f.wr<std::int32_t>(d.ammo + 4 * id, 12);
    }
    // Page 0's entries: ring neighbours (left -1, right +1), up and down across the ring.
    for (std::uint32_t i = 0; i < 8; ++i) {
        const std::uint32_t e = d.page0_entries + i * 28;
        f.wr<std::int32_t>(e + 0x08, static_cast<std::int32_t>((i + 7) % 8));
        f.wr<std::int32_t>(e + 0x0C, static_cast<std::int32_t>((i + 1) % 8));
        f.wr<std::int32_t>(e + 0x10, 0);
        f.wr<std::int32_t>(e + 0x14, 4);
    }
    // The page table quick_select_page + 12 holds page 0's entries.
    f.wr<std::uint32_t>(d.page + 12, d.page0_entries);
    // Defaults with nothing selected: left 6, right 2, up 0, down 4.
    f.wr<std::int32_t>(d.default_left, 6);
    f.wr<std::int32_t>(d.default_left + 4, 2);
    f.wr<std::int32_t>(d.default_left + 8, 0);
    f.wr<std::int32_t>(d.default_left + 12, 4);
    std::memcpy(f.ram.data() + d.ammo_format, "%d/%d", 6);
    f.wr<std::int32_t>(d.width, 200);
    f.wr<std::int32_t>(d.height, 180);
    f.wr<std::int32_t>(d.center_x, 100);
    f.wr<std::int32_t>(d.center_y, 90);
    f.wr<float>(d.ring_radius, 70.0f);
    f.wr<float>(d.ring_aspect, 1.0f);
    f.wr<float>(d.unselected_alpha, 0.5f);
    f.wr<std::int32_t>(d.cinematic_frames, 100);
    f.wr<std::int32_t>(d.quick_swap_item, 0x11);
    f.wr<std::int32_t>(d.last_weapon, 0x13);
    f.wr<std::int32_t>(d.hero + gcw::kHeroItem, 0x10);
    f.wr<std::int32_t>(d.level_index, 3);
    f.wr<std::int32_t>(d.event_frames, 6000);
    // The record's place and size on the screen (hud_screen_position's input).
    f.wr<std::int32_t>(kRecord + 0x50, 256);
    f.wr<std::int32_t>(kRecord + 0x54, 224);
    f.wr<std::int32_t>(kRecord + 0x60, 0);

    gc::Shim& s = gc::shim();
    gc::Game g;
    g.memory = f.m;
    g.disc = d;
    g.relocate = [](std::uint32_t a) { return a; };
    static std::uint32_t s_exe_mode, s_shift;
    s_exe_mode = exe_mode;
    s_shift = exe_shift;
    if (exe_shift != 0) {
        f.wr<std::int32_t>(exe_mode, 5);
    }
    g.relocate_exe = [](std::uint32_t a) { return a == s_exe_mode ? a + s_shift : a; };
    g.code_matches = [](std::uint32_t address, const char* name) {
        const gcw::LevelCallbacks cb = gcw::level_callbacks(g_fake->d.ntsc, g_fake->level);
        const char* const* names = g_fake->d.ntsc ? gcw::kCallbackNamesNtsc : gcw::kCallbackNamesPal;
        const std::uint32_t at[6] = {cb.selector_init, cb.selector_update, cb.selector_draw,
                                     cb.bolt_init, cb.bolt_update, cb.bolt_draw};
        bool known = false;
        for (int i = 0; i < 6; ++i) {
            known = known || (at[i] == address && std::strcmp(names[i], name) == 0);
        }
        const gcw::RadialCallbacks r = gcw::radial_callbacks(g_fake->d.ntsc, g_fake->level);
        const char* const* rnames = g_fake->d.ntsc ? gcw::kRadialNamesNtsc : gcw::kRadialNamesPal;
        const std::uint32_t rat[3] = {r.init, r.update, r.draw};
        for (int i = 0; i < 3; ++i) {
            if (rat[i] != 0 && rat[i] == address && std::strcmp(rnames[i], name) == 0) {
                return g_fake->match_radial;
            }
        }
        return g_fake->match_code && known;
    };
    g.mode_freeze_init = [](int k, int a, int b) { g_fake->freeze_init(k, a, b); };
    g.update_hud_elements = [](int w) { return g_fake->update_hud(w); };
    g.help_update = [] { ++g_fake->help_updates; };
    g.music_unpause = [] { ++g_fake->music_unpauses; };
    g.music_pause = [](int) { ++g_fake->music_pauses; };
    g.snd_pause_group = [](int group) {
        CHECK_EQ(group, 0x1D);
        ++g_fake->pause_group;
    };
    g.snd_continue_group = [](int group) {
        CHECK_EQ(group, 0x1D);
        ++g_fake->continue_group;
    };
    g.snd_flush = [] { ++g_fake->flushes; };
    g.draw_hud_sprite = [](int frame, int x, int y, int w, int h, int alpha) {
        g_fake->sprites.push_back({frame, x, y, w, h, alpha, g_fake->tint});
    };
    g.get_icon_frame = [](int icon, int variant) { return icon * 8 + variant; };
    g.hud_frame = [](std::uint32_t rec, int frame, int, int, std::uint32_t, int) {
        CHECK_EQ(rec, kRecord);
        g_fake->frames_drawn.push_back(frame);
    };
    g.font_print_center = [](int x, int y, std::uint32_t colour, const char* text, int length) {
        g_fake->texts.push_back({x, y, colour, length < 0 ? std::string(text) : std::string(text, static_cast<std::size_t>(length))});
    };
    g.msg_string = [](int id) -> std::uint32_t {
        char name[64];
        if (id == 0x110) {
            std::snprintf(name, sizeof name, "Bomb Glove");
        } else if (id == 0x111) {
            std::snprintf(name, sizeof name, "Pyro-citor");
        } else if (id == 0x112) {
            std::snprintf(name, sizeof name, "Suck");
        } else {
            std::snprintf(name, sizeof name, "Item%x", id);
        }
        return g_fake->text(name);
    };
    g.show_health_hud = [] {
        ++g_fake->health_shown;
        return 7;
    };
    g.hud_keep_visible = [](int, int) { return 0; };
    g.queue_animation_update = [](int key, int a, std::uint32_t i, std::uint32_t u, std::uint32_t dr, std::uint32_t data, int b) {
        if (key == 2) {
            ++g_fake->bolts_shown;
        }
        return g_fake->queue(key, a, i, u, dr, data, b);
    };
    g.remove_hud_item = [](int h) { return g_fake->remove(h); };
    g.append_gif_transfer_packet = [] {};
    g.draw_debug_profiler = [] {
        // The world's render: the HUD's draw callbacks.
        ++g_fake->renders;
        // draw_hero_glow_quads in Clank's mode: the antenna glow lowered, not put back.
        if (g_fake->rd<std::uint8_t>(g_fake->d.hero + gcw::kHeroVehicleMode) == 1) {
            const std::uint32_t z = g_fake->d.hero + gcw::kHeroGlowPosition + 8;
            g_fake->wr<float>(z, g_fake->rd<float>(z) - 0.02f);
        }
        // Clank's radial draws itself (draw_hud_radial_selector_panel).
        if (g_fake->open() && !g_fake->radial()) {
            g_fake->selector_draw();
        }
    };
    g.play_click = [] { ++g_fake->clicks; };
    g.hud_screen_position = [](std::uint32_t rec, int& x, int& y) {
        // Ratchet & Clank's (weapon_hud_and_counters.c): centred by the record's size with flags 0.
        x -= g_fake->rd<std::int32_t>(rec + 0x58) >> 1;
        y -= g_fake->rd<std::int32_t>(rec + 0x5C) >> 1;
    };
    g.log = [](const char* what) { g_fake->logs.push_back(std::string("WARN ") + what); };
    g.info = [](const char* what) { g_fake->logs.push_back(what); };
    s.game = g;
    s.set_options(pause, true);
    s.connect(-2);
    s.connect(f.level);
}

// A play tick: the pad polled, then the level's tick through the hook; the world's render after.
void play(Fake& f, std::uint32_t held, float x = 0.0f, float y = 0.0f) {
    f.poll(held, x, y);
    gc::shim().update_play([&] { f.play_original(); });
}

// Triangle pressed, then held, until the freeze is entered (at most 20 ticks): the ticks it took.
int hold_until_freeze(Fake& f) {
    int n = 0;
    while (f.rd<std::int32_t>(f.d.game_mode) == 0 && n < 20) {
        play(f, 0x10);
        ++n;
    }
    return n;
}

// Ratchet & Clank's letterbox words (letterbox_bar_height, letterbox_enabled): never written.
constexpr std::int32_t kLetterboxSentinel = 0x5A5A5A5A;
void mark_letterbox(Fake& f) {
    const std::uint32_t at = f.d.ntsc ? 0x0015F444u : 0x0015F544u;
    f.wr<std::int32_t>(at, kLetterboxSentinel);
    f.wr<std::int32_t>(at + 4, kLetterboxSentinel);
}
bool letterbox_untouched(const Fake& f) {
    const std::uint32_t at = f.d.ntsc ? 0x0015F444u : 0x0015F544u;
    return f.rd<std::int32_t>(at) == kLetterboxSentinel && f.rd<std::int32_t>(at + 4) == kLetterboxSentinel;
}

// A freeze tick: the pad polled, the freeze mode's update and picture through the hooks.
void freeze(Fake& f, std::uint32_t held, float x = 0.0f, float y = 0.0f) {
    f.poll(held, x, y);
    gc::shim().freeze_update([&] { f.freeze_original(); });
    gc::shim().freeze_draw([] {});
}

std::int32_t selected(const Fake& f) { return f.rd<std::int32_t>(kRecord + gcw::kRecordSelected); }
std::uint8_t fade(const Fake& f, int i) { return f.rd<std::uint8_t>(kRecord + gcw::kRecordFades + static_cast<std::uint32_t>(i)); }
std::int32_t modal(std::uint32_t offset) {
    std::int32_t v;
    std::memcpy(&v, gc_shim_modal_state + offset, sizeof v);
    return v;
}

// The stick at `angle` (the angle fast_arc_tan(x, y) gives: atan2(y, x) here), full tilt.
void stick_at(float angle, float& x, float& y) {
    x = std::cos(angle);
    y = std::sin(angle);
}

// --- Tests ---

void test_frames_and_ticks() {
    Fake f;
    set_up(f, false, true);
    gc::Shim& s = gc::shim();
    CHECK_EQ(s.frames(180), 150);
    CHECK_EQ(s.frames(30), 25);
    CHECK_EQ(s.frames(20), 17);
    CHECK_EQ(s.frames(10), 8);
    CHECK_EQ(s.frames(6), 5);
    CHECK_EQ(s.ticks(180), 150);
    CHECK_EQ(s.ticks(360), 300);
    Fake n;
    set_up(n, true, true);
    CHECK_EQ(s.frames(180), 180);
    CHECK_EQ(s.frames(20), 20);
    CHECK_EQ(s.ticks(360), 360);
    // frame_scale out of range (NTSC's address unchecked): the tick rate's factor.
    n.wr<float>(n.d.frame_scale, 0.0f);
    CHECK_EQ(s.ticks(360), 360);
}

void test_pad_history_and_press_window() {
    Fake f;
    set_up(f, true, true);
    f.poll(0x10);
    f.poll(0x10);
    f.poll(0);
    f.poll(0x40);
    std::int32_t age = -1;
    // Triangle was pressed 3 polls back (the newest first): within 4 polls, not within 3.
    CHECK_EQ(PadPressedWithin(0x10, 3, &age), 0);
    CHECK_EQ(PadPressedWithin(0x10, 4, &age), 0x10);
    CHECK_EQ(age, 3);
    CHECK_EQ(PadPressedWithin(0x40, 1, &age), 0x40);
    CHECK_EQ(age, 0);
    // The window: +1 a tick up to 10, 0 while input is blocked.
    gc_shim_press_window = 0;
    for (int i = 0; i < 15; ++i) {
        hero_update_hit_streak_effect();
    }
    CHECK_EQ(gc_shim_press_window, 10);
    gc_shim_input_block = 1;
    hero_update_hit_streak_effect();
    CHECK_EQ(gc_shim_press_window, 0);
    gc_shim_input_block = 0;
}

// The HUD quick select ("Pause while open" off): Ratchet & Clank's own Triangle opens it, Going
// Commando's code runs it, no freeze.
void open_hud(Fake& f) {
    f.opener = true;
    play(f, 0x10);
    CHECK(f.open());
    // Going Commando's quick select takes the stick once its HUD-open request is done: Triangle held
    // its few frames.
    for (int i = 0; i < 6; ++i) {
        play(f, 0x10);
    }
    CHECK_EQ(gc_shim_hud_flag_b, 3);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
}

void test_selection_math() {
    Fake f;
    set_up(f, true, false);
    open_hud(f);
    // menu_init_panel_layout: 210 x 200, nothing selected (-2), arming countdown, the slots filled.
    CHECK_EQ(f.rd<std::int32_t>(kRecord + 0x58), 210);
    CHECK_EQ(f.rd<std::int32_t>(kRecord + 0x5C), 200);
    CHECK_EQ(f.rd<std::int32_t>(f.d.slot_count), 8);
    CHECK_EQ(f.rd<std::uint32_t>(f.d.slot_tables), f.d.page + 12);
    CHECK_EQ(f.rd<std::int32_t>(f.d.page0_entries + 0x18), 0x10);
    CHECK_EQ(f.rd<std::int32_t>(f.d.page0_entries + 0), 0xE910);
    CHECK_EQ(f.rd<std::int32_t>(f.d.page0_entries + 3 * 28), 0);
    // The stick idle arms it: nothing selected.
    play(f, 0x10);
    CHECK_EQ(selected(f), -1);
    CHECK_EQ(f.rd<std::int32_t>(kRecord + 0x78), 0x10000FF);
    float x, y;
    // Up (y -1): slot 0; right: slot 2; down: slot 4; left: slot 6; up-right: slot 1.
    struct { float angle; int slot; } cases[] = {
        {-kPi / 2, 0}, {0.0f, 2}, {kPi / 2, 4}, {kPi, 6}, {-kPi / 4, 1}};
    for (const auto& c : cases) {
        play(f, 0x10);  // a frame with the stick back: the selection stays (hysteresis needs a move)
        stick_at(c.angle, x, y);
        // From -1 (re-arm by a release of the stick: magnitude under 0.5 resets to -1 when unarmed).
        f.wr<std::int32_t>(kRecord + gcw::kRecordSelected, -1);
        play(f, 0x10, x, y);
        CHECK_EQ(selected(f), c.slot);
    }
    // Hysteresis: from slot 2 (right), 0.5 rad on stays, 0.7 rad on goes to 1 or 3.
    stick_at(0.0f, x, y);
    f.wr<std::int32_t>(kRecord + gcw::kRecordSelected, -1);
    play(f, 0x10, x, y);
    CHECK_EQ(selected(f), 2);
    stick_at(0.5f, x, y);
    play(f, 0x10, x, y);
    CHECK_EQ(selected(f), 2);
    stick_at(-0.7f, x, y);
    play(f, 0x10, x, y);
    CHECK_EQ(selected(f), 1);
    // The even slots' snap: a stick just past slot 2's edge (fraction 0.1 of its sector) goes to 1.
    const float shift = 2 * kPi + kPi / 2 + kPi / 8;
    const float edge = 10.1f / 8.0f * 2 * kPi - shift;
    stick_at(edge, x, y);
    f.wr<std::int32_t>(kRecord + gcw::kRecordSelected, -1);
    play(f, 0x10, x, y);
    CHECK_EQ(selected(f), 1);
    // The nudge: slot 3 is empty; a stick in its sector past its middle goes on to 4, before it to 2.
    stick_at(11.7f / 8.0f * 2 * kPi - shift, x, y);
    f.wr<std::int32_t>(kRecord + gcw::kRecordSelected, -1);
    play(f, 0x10, x, y);
    CHECK_EQ(selected(f), 4);
    stick_at(11.3f / 8.0f * 2 * kPi - shift, x, y);
    f.wr<std::int32_t>(kRecord + gcw::kRecordSelected, -1);
    play(f, 0x10, x, y);
    CHECK_EQ(selected(f), 2);
    // A click on each change (the setting on).
    CHECK(f.clicks > 0);
}

void test_dpad_neighbours() {
    Fake f;
    set_up(f, true, false);
    open_hud(f);
    play(f, 0x10);
    CHECK_EQ(selected(f), -1);
    // Nothing selected: the default up (0), then the page's neighbours.
    play(f, 0x10 | 0x1000);
    CHECK_EQ(selected(f), 0);
    play(f, 0x10);
    play(f, 0x10 | 0x2000);  // right of 0: 1
    CHECK_EQ(selected(f), 1);
    play(f, 0x10);
    play(f, 0x10 | 0x4000);  // down of 1: 4
    CHECK_EQ(selected(f), 4);
    play(f, 0x10);
    play(f, 0x10 | 0x8000);  // left of 4: 3, empty: stays (no nudge with the d-pad)
    CHECK_EQ(selected(f), 3);
    // Nothing selected: the default left.
    f.wr<std::int32_t>(kRecord + gcw::kRecordSelected, -1);
    play(f, 0x10);
    play(f, 0x10 | 0x8000);
    CHECK_EQ(selected(f), 6);
}

void test_fades_and_commit() {
    Fake f;
    set_up(f, true, false);
    open_hud(f);
    play(f, 0x10);
    for (int i = 0; i < 10; ++i) {
        play(f, 0x10);
    }
    CHECK_EQ(fade(f, 0), 8);
    // A new selection: the selection fade starts over, then grows to 8.
    play(f, 0x10 | 0x2000);  // the default right: 2
    CHECK_EQ(selected(f), 2);
    CHECK_EQ(fade(f, 1), 0);
    for (int i = 0; i < 10; ++i) {
        play(f, 0x10);
    }
    CHECK_EQ(fade(f, 1), 8);
    f.wr<std::int32_t>(f.d.ammo + 4 * 0x12, 55);  // more than the 40 it can hold (and 0x12 uses none)
    f.wr<std::int32_t>(f.d.ammo + 4 * 0x10, 55);
    const std::uint32_t usage = f.d.usage_stats + gcw::kUsageStride * gcw::kUsageQuickSelect;
    // Let go: the open fade counts down, the commit at 0.
    for (int i = 0; i < 7; ++i) {
        play(f, 0);
        CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0);
    }
    play(f, 0);
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0x12);
    CHECK_EQ(f.rd<std::uint16_t>(usage), 1);
    CHECK_EQ(f.rd<std::uint16_t>(usage + 2), 6000 / 600);
    CHECK_EQ(f.rd<std::uint32_t>(usage + 4), (1u << 3) | 0x80000000u);
    CHECK_EQ(f.rd<std::int32_t>(f.d.ammo + 4 * 0x12), 55);  // no ammo: not clamped
    CHECK(!f.open());
    CHECK_EQ(f.rd<std::int32_t>(kRecord + gcw::kRecordSlide), -6);
    CHECK_EQ(f.rd<std::int32_t>(f.d.saved_selected), 2);
    CHECK_EQ(f.rd<std::int32_t>(f.d.close_frame), f.rd<std::int32_t>(f.d.rendered_frame_count));

    // Item 0x18 (slot 7): hero+0x1FF5, no pending item (Ratchet & Clank's rule).
    f.wr<std::int32_t>(f.d.hero + gcw::kHeroPendingItem, 0);
    open_hud(f);
    play(f, 0x10);
    play(f, 0x10 | 0x8000);  // the default left: 6
    play(f, 0x10);
    play(f, 0x10 | 0x2000);  // right of 6: 7
    CHECK_EQ(selected(f), 7);
    for (int i = 0; i < 10; ++i) {
        play(f, 0);
    }
    CHECK_EQ(f.rd<std::uint8_t>(f.d.hero + gcw::kHeroItem18), 1);
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0);

    // An ammo weapon is clamped to its most on the commit.
    open_hud(f);
    play(f, 0x10);
    play(f, 0x10 | 0x1000);  // the default up: 0, item 0x10
    for (int i = 0; i < 10; ++i) {
        play(f, 0);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0x10);
    CHECK_EQ(f.rd<std::int32_t>(f.d.ammo + 4 * 0x10), 40);
}

void test_mouse_wheel_pointer() {
    gcw::MouseWheelPointer p;
    std::uint8_t x = 0x80, y = 0x80;
    CHECK(!p.stick(30.f, x, y));
    p.sample(1, 15.f, 0.f, 30.f);
    p.sample(1, 15.f, 0.f, 30.f); // same input tick is not counted twice
    CHECK(!p.stick(30.f, x, y));
    p.sample(2, 20.f, 0.f, 30.f);
    CHECK(p.stick(30.f, x, y));
    CHECK_EQ(x, 251);
    CHECK_EQ(y, 128);
    p.reset();
    p.sample(3, 0.f, -100.f, 30.f);
    CHECK(p.stick(30.f, x, y));
    CHECK_EQ(x, 128);
    CHECK_EQ(y, 3);
    p.sample(4, 0.f, 120.f, 30.f); // reversal after bounded accumulation
    CHECK(p.stick(30.f, x, y));
    CHECK_EQ(y, 251);
    p.reset();
    p.sample(5, -40.f, -40.f, 30.f);
    CHECK(p.stick(30.f, x, y));
    CHECK_EQ(x, y);
    CHECK(x < 48);
    p.reset();
    p.sample(5, 0.f, 100.f, 60.f); // new opening and custom dead zone
    CHECK(p.stick(60.f, x, y));
    CHECK_EQ(y, 251);
    p.reset();
    CHECK(!p.stick(30.f, x, y));

    // Mouse -> idle -> keyboard -> fresh mouse, within one open wheel.
    p.sample(6, 100.f, 0.f, 30.f);
    CHECK(p.stick(30.f, x, y));
    CHECK_EQ(x, 251);
    p.sample(7, 0.f, 0.f, 30.f);
    CHECK(p.stick(30.f, x, y)); // keep the mouse direction while idle
    p.sample(8, 0.f, 0.f, 30.f, true);
    CHECK(!p.stick(30.f, x, y)); // WASD's mapped stick can take over
    p.sample(8, 100.f, 0.f, 30.f);
    CHECK(!p.stick(30.f, x, y)); // repeated poll cannot steal this tick
    p.sample(9, 0.f, 100.f, 30.f, true);
    CHECK(!p.stick(30.f, x, y)); // held direction key wins over motion
    p.sample(10, 0.f, 0.f, 30.f);
    CHECK(!p.stick(30.f, x, y)); // no stale mouse direction on key release
    p.sample(11, -100.f, 0.f, 30.f);
    CHECK(p.stick(30.f, x, y)); // fresh mouse direction resumes
    CHECK_EQ(x, 3);
    CHECK_EQ(y, 128);
}

int service_test_ready() { return 1; }
int service_test_page(uint32_t event, uint32_t held, eqs_wheel_page_v2* out) {
    if (event == EQS_WHEEL_END) return 1;
    if (!out || out->size < sizeof(*out)) return 0;
    out->page_index = (held & 8u) ? 1 : 0;
    out->page_count = 2;
    return 1;
}
void test_service_tables() {
    const eqs_wheel_owner_v1 owner{sizeof(owner), service_test_ready};
    const eqs_wheel_service_v1 provider{sizeof(provider), service_test_page};
    eqs_wheel_page_v2 page{};
    page.size = sizeof(page);
    CHECK_EQ(owner.ready(), 1);
    CHECK_EQ(provider.page(EQS_WHEEL_BEGIN, 16, &page), 1);
    CHECK_EQ(page.page_index, 0u);
    CHECK_EQ(provider.page(EQS_WHEEL_UPDATE, 24, &page), 1);
    CHECK_EQ(page.page_index, 1u);
    CHECK_EQ(provider.page(EQS_WHEEL_END, 0, nullptr), 1);
}

void test_eqs_controller_report() {
    CHECK_EQ(eqs_restore_keyboard_report(0xff, 1, 0, 0), 0xef);
    CHECK_EQ(eqs_restore_keyboard_report(0xff, 1, 1, 0), 0xeb);
    CHECK_EQ(eqs_restore_keyboard_report(0xff, 1, 0, 1), 0xe7);
    CHECK_EQ(eqs_restore_keyboard_report(0xff, 0, 1, 1), 0xff);
    CHECK_EQ(eqs_restore_keyboard_report(0xe7, 0, 0, 0), 0xe7);
    CHECK_EQ(eqs_restore_keyboard_report(0xe7, 1, 1, 0), 0xe3);
    CHECK_EQ(eqs_report_buttons(0x100u, 0xff), 0x100u);
    CHECK_EQ(eqs_report_buttons(0x100u, 0xef), 0x110u);
    CHECK_EQ(eqs_report_buttons(0x10u, 0xe7), 0x18u);
    CHECK_EQ(eqs_report_buttons(0x10u, 0xeb), 0x14u);
    CHECK_EQ(eqs_report_buttons(0x1cu, 0xff), 0u);
}

void test_eqs_paused_page_commit() {
    Fake f;
    set_up(f, true, true);
    unsigned begins = 0, ends = 0;
    bool second = false;
    gc::shim().game.eqs_page = [&](uint32_t event, uint32_t held, eqs_wheel_page_v2* out) -> int {
        if (event == EQS_WHEEL_END) { ++ends; return 1; }
        if (!out) return 0;
        if (event == EQS_WHEEL_BEGIN) { ++begins; second = false; }
        if (event == EQS_WHEEL_UPDATE && (held & 0x08)) second = true;
        out->page_count = 2;
        out->page_index = second ? 1 : 0;
        // Slot 2 has a different weapon than the native page.
        out->native_ids[2] = 0x11;
        return 1;
    };
    const auto canonical = f.rd<std::int32_t>(f.d.slot_items + 8);
    CHECK_EQ(canonical, 0x12);
    hold_until_freeze(f);
    for (int i = 0; i < 12; ++i) freeze(f, 0x10);
    CHECK_EQ(begins, 1u);
    freeze(f, 0x10 | 0x08);
    freeze(f, 0x10 | 0x2000);
    for (int i = 0; i < 12; ++i) freeze(f, 0x10);
    CHECK_EQ(selected(f), 2);
    CHECK_EQ(f.rd<std::int32_t>(f.d.slot_items + 8), canonical);
    CHECK_EQ(f.rd<std::int32_t>(f.d.page0_entries + 2*28 + 0x18), canonical);
    f.texts.clear();
    gc::shim().selector_draw(kRecord);
    CHECK(!f.texts.empty() && f.texts.back().text == "L1   PAGE 2 / 2   R1");
    int label_calls = 0, label_clears = 0;
    gc::shim().game.eqs_label = [&](int x, int y, unsigned fade, const char* label) {
        ++label_calls;
        CHECK_EQ(x, 256);
        CHECK_EQ(y, 224 + 70 + 27);
        CHECK_EQ(fade, 8u);
        CHECK(std::string(label) == "L1   PAGE 2 / 2   R1");
        return true;
    };
    gc::shim().game.eqs_label_clear = [&] { ++label_clears; };
    f.texts.clear();
    gc::shim().selector_draw(kRecord);
    CHECK_EQ(label_calls, 1);
    CHECK_EQ(label_clears, 0);
    CHECK(std::none_of(f.texts.begin(), f.texts.end(), [](const Text& t) {
        return t.text.find("PAGE") != std::string::npos;
    }));
    // A refused overlay must still use the native text and clear the previous snapshot.
    gc::shim().game.eqs_label = [](int, int, unsigned, const char*) { return false; };
    f.texts.clear();
    gc::shim().selector_draw(kRecord);
    CHECK_EQ(label_clears, 1);
    CHECK(!f.texts.empty() && f.texts.back().text == "L1   PAGE 2 / 2   R1");
    // Do not retain callbacks capturing this test's stack across subsequent frames.
    gc::shim().game.eqs_label = {};
    gc::shim().game.eqs_label_clear = {};
    for (int i = 0; i < 20 && gc::shim().in_wheel_freeze(); ++i) freeze(f, 0);
    for (int i = 0; i < 12; ++i) play(f, 0);
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0x11);
    CHECK_EQ(f.rd<std::int32_t>(f.d.slot_items + 8), canonical);
    CHECK_EQ(ends, 1u);
    gc::shim().game.eqs_page = {};
}

// The items drawn now, by their icons (get_icon_frame: icon * 8).
std::vector<int> drawn(Fake& f) {
    f.frames_drawn.clear();
    f.texts.clear();
    f.selector_draw();
    std::vector<int> ids;
    for (int frame : f.frames_drawn) ids.push_back(frame / 8 - 0xE900);
    return ids;
}

constexpr std::int32_t kAdded = 0x1F;
using Ids = std::vector<int>;
const Ids kOwnPage{0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x18};
constexpr std::uint32_t kL1Button = 0x04, kR1Button = 0x08;

// The quick select open, paused or over the running game, and a tick of it.
struct Wheel {
    Fake& f;
    bool paused;
    void tick(std::uint32_t buttons = 0, float x = 0.0f, float y = 0.0f) const {
        if (paused) freeze(f, 0x10 | buttons, x, y);
        else play(f, 0x10 | buttons, x, y);
    }
    void open() const {
        if (paused) {
            hold_until_freeze(f);
        } else {
            f.opener = true;
        }
        for (int i = 0; i < 12; ++i) tick();
        CHECK(f.open());
    }
    void press(std::uint32_t button) const {
        tick(button);
        for (int i = 0; i < 6; ++i) tick();
    }
    void close() const {
        if (paused) for (int i = 0; i < 20 && gc::shim().in_wheel_freeze(); ++i) freeze(f, 0);
        for (int i = 0; i < 12; ++i) play(f, 0);
        CHECK(!f.open());
    }
    std::int32_t pending() const { return f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem); }
};

// EQS's page service as EQS 2.1.2 has it: `pages` pages, the second and later ones with one item.
struct FakeEqs {
    std::uint32_t pages, page = 0, last = 0;
    int turn(std::uint32_t event, std::uint32_t held, eqs_wheel_page_v2* out) {
        if (event == EQS_WHEEL_END) return 1;
        const std::uint32_t edges = held & ~last & 0x0C;
        if (event == EQS_WHEEL_BEGIN) page = 0;
        else if (event == EQS_WHEEL_UPDATE && edges == 0x08) page = (page + 1) % pages;
        else if (event == EQS_WHEEL_UPDATE && edges == 0x04) page = (page + pages - 1) % pages;
        if (event != EQS_WHEEL_DRAW) last = held;
        out->page_count = pages;
        out->page_index = page;
        for (int& id : out->native_ids) id = 0;
        out->native_ids[2] = 0x10 + static_cast<int>(page);
        return 1;
    }
    void connect() {
        gc::shim().game.eqs_page = [this](std::uint32_t e, std::uint32_t h, eqs_wheel_page_v2* o) { return turn(e, h, o); };
    }
};

bool label(const Fake& f, const char* text) { return !f.texts.empty() && f.texts.back().text == text; }

// With a mod that adds a weapon, OpenRAC keeps the page shown on the guest stack.
void test_added_weapon_pages(bool ntsc, bool paused) {
    float x, y;
    stick_at(0.0f, x, y);
    // The stick's pick on the first page is the one made without the added weapon.
    std::int32_t picked[2];
    for (int added = 0; added < 2; ++added) {
        Fake f;
        set_up(f, ntsc, paused);
        f.paging = added != 0;
        f.mod_pages = {{kAdded}};
        const Wheel w{f, paused};
        w.open();
        CHECK(drawn(f) == kOwnPage);
        CHECK_EQ(selected(f), -1);
        for (int i = 0; i < 12; ++i) w.tick(0, x, y);
        CHECK(selected(f) >= 0);
        w.close();
        picked[added] = w.pending();
        CHECK(picked[added] != 0);
    }
    CHECK_EQ(picked[0], picked[1]);

    // R1 turns to the added weapon's page, draws it and equips it; again, and back to the first.
    Fake f;
    set_up(f, ntsc, paused);
    f.paging = true;
    f.mod_pages = {{kAdded}};
    const Wheel w{f, paused};
    w.open();
    w.press(kR1Button);
    CHECK(drawn(f) == Ids{kAdded});
    CHECK_EQ(f.mod_page, 1u);
    CHECK(label(f, "Item11f"));
    w.press(kR1Button);
    CHECK(drawn(f) == kOwnPage);
    CHECK_EQ(selected(f), -1);
    w.press(kR1Button);
    w.close();
    CHECK_EQ(w.pending(), kAdded);
}

// A page with nothing on it (Giant Clank not owned: it blanks the stock weapons OpenRAC adds) is passed.
void test_added_empty_pages(bool paused) {
    Fake f;
    set_up(f, true, paused);
    f.paging = true;
    f.mod_pages = {{}, {0, kAdded}, {}};
    const Wheel w{f, paused};
    w.open();
    w.press(kR1Button);
    CHECK(drawn(f) == Ids{kAdded});
    CHECK_EQ(selected(f), 1);
    w.press(kR1Button);
    CHECK(drawn(f) == kOwnPage);
    w.close();

    Fake g;
    set_up(g, true, paused);
    g.paging = true;
    g.mod_pages = {{}};
    const Wheel v{g, paused};
    v.open();
    for (int i = 0; i < 4; ++i) {
        v.tick(kR1Button);
        for (int t = 0; t < 4; ++t) {
            CHECK(drawn(g) == kOwnPage);
            v.tick();
        }
    }
    v.close();
    CHECK_EQ(v.pending(), 0);
}

// With Expanded Quick Select: its pages, then the added weapon's, both ways round.
void test_added_weapon_with_eqs(std::uint32_t count, bool paused, bool empty_first) {
    Fake f;
    set_up(f, true, paused);
    f.paging = true;
    f.mod_pages = {{kAdded}};
    if (empty_first) f.mod_pages.insert(f.mod_pages.begin(), std::array<std::int32_t, 8>{});
    FakeEqs eqs{count};
    eqs.connect();
    const Wheel w{f, paused};
    w.open();
    // Each page's place in the run: the game's own, EQS's others, the added weapon's.
    bool turned = false;
    const auto expect = [&](std::uint32_t place) {
        const Ids ids = drawn(f);
        CHECK(ids == (place == 0 ? kOwnPage : place == count ? Ids{kAdded} : Ids{0x10 + static_cast<int>(place)}));
        char text[40];
        std::snprintf(text, sizeof text, "L1   PAGE %u / %u   R1", place + 1, count + 1);
        // Over the running game the pages are learned at the first turn.
        if (paused || turned) CHECK(label(f, text));
    };
    std::uint32_t place = 0;
    expect(place);
    turned = true;
    for (std::uint32_t i = 0; i < 2 * count + 3; ++i) {
        w.press(kR1Button);
        expect(place = (place + 1) % (count + 1));
    }
    for (std::uint32_t i = 0; i < 3 * count + 4; ++i) {
        w.press(kL1Button);
        expect(place = (place + count) % (count + 1));
    }
    while (place != count) {
        w.press(kR1Button);
        place = (place + 1) % (count + 1);
    }
    w.close();
    CHECK_EQ(w.pending(), kAdded);
    gc::shim().game.eqs_page = {};
}

// R1 held as the quick select opens, and pressed again in the ticks the pages are being learned.
void test_early_turn() {
    Fake f;
    set_up(f, true, true);
    f.paging = true;
    f.mod_pages = {{}, {kAdded}};
    for (int i = 0; i < 20 && !f.open(); ++i) {
        if (gc::shim().in_wheel_freeze()) freeze(f, 0x10 | kR1Button);
        else play(f, 0x10 | kR1Button);
    }
    CHECK(f.open());
    const Wheel w{f, true};
    w.tick();
    w.tick(kR1Button);
    for (int i = 0; i < 10; ++i) w.tick();
    CHECK(drawn(f) == Ids{kAdded});
    w.close();
    CHECK_EQ(w.pending(), kAdded);
}

// A page the layer cannot read is an empty one: nothing to pick, and the quick select still closes.
void test_unreadable_page() {
    CHECK(!gc::page_readable(0));
    CHECK(gc::page_readable(0x00100000u));
    CHECK(!gc::page_readable(0x02000000u));
    CHECK(!gc::page_readable(0xDFFFFFFFu));
    CHECK(gc::page_readable(0xE0000000u));
    CHECK(gc::page_readable(0xE0100000u - gc::kPageBytes));
    CHECK(!gc::page_readable(0xE0100000u - gc::kPageBytes + 1));
    Fake f;
    set_up(f, true, true);
    f.wr<std::uint32_t>(f.d.page + 12, 0x40000000u);
    hold_until_freeze(f);
    for (int i = 0; i < 32; ++i) {
        float x, y;
        stick_at(static_cast<float>(i) * kPi / 16, x, y);
        freeze(f, 0x10, x, y);
    }
    Wheel{f, true}.close();
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0);
}

// Giant Clank on the ring: a picture of his own in the HUD's tables, the Blaster's name. In a menu,
// which the pause is, his mod takes the picture out again, and OpenRAC puts the item's own record
// (a Devastator's) back unless the game wrote to it. `block`: the port has memory for a copy.
constexpr std::uint32_t kHud = 0x001D0000, kClankColours = 0x001D1000, kClankPixels = 0x001D2000, kBlock = 0x001D4000;
void clank_record(const Fake& f, bool his) {
    const std::uint32_t def = f.d.item_defs + 36 * gcw::kItemDefStride, price = f.d.item_price + 36 * gcw::kPriceStride;
    f.wr<std::uint16_t>(def + gcw::kItemDefIcon, his ? 0xEA84 : 0xE90A);
    f.wr<std::int16_t>(def + gcw::kItemDefName, his ? 0x10F : 0x10A);
    f.wr<std::uint16_t>(price + gcw::kPriceUsesAmmo, 1);
    f.wr<std::uint16_t>(price + gcw::kPriceMaxAmmo, his ? 5 : 20);
}
void clank_picture(const Fake& f, bool there) { f.wr<std::uint16_t>(kHud + 8, there ? 0xEA84 : 0xFFFF); }
void clank_tables(const Fake& f) {
    f.wr<std::uint32_t>(f.d.hud_state + gcw::kHudIcons, kHud);
    f.wr<std::uint32_t>(f.d.hud_state + gcw::kHudFrames, kHud + 0x100);
    f.wr<std::uint32_t>(f.d.hud_state + gcw::kHudImages, kHud + 0x200);
    f.wr<std::uint32_t>(f.d.hud_state + gcw::kHudPalettes, kHud + 0x300);
    f.wr<std::uint16_t>(kHud, 0xE910);
    f.wr<std::uint16_t>(kHud + 10, 4);
    f.wr<std::uint16_t>(kHud + 12, 5);
    f.wr<std::uint16_t>(kHud + 16, 0xFFFF);
    f.wr<std::uint16_t>(kHud + 0x100 + 5 * 4, 2);
    f.wr<std::uint16_t>(kHud + 0x100 + 5 * 4 + 2, 3);
    f.wr<std::uint32_t>(kHud + 0x300 + 2 * 8, kClankColours);
    f.wr<std::uint32_t>(kHud + 0x200 + 3 * 8, kClankPixels);
    f.wr<std::uint8_t>(kHud + 0x200 + 3 * 8 + 6, 2);
    f.wr<std::uint8_t>(kHud + 0x200 + 3 * 8 + 7, 1);
    for (std::uint32_t i = 0; i < 256; ++i) f.wr<std::uint32_t>(kClankColours + 4 * i, 0x40000000u | i);
    for (std::uint32_t i = 0; i < 8; ++i) f.wr<std::uint8_t>(kClankPixels + i, static_cast<std::uint8_t>(30 + i));
}
// The frames drawn, a frame of the copy's tables as -1 (its picture checked as the game reads it).
void watch_clank(bool block) {
    gc::Game& g = gc::shim().game;
    g.get_icon_frame = [](int icon, int variant) {
        return icon == 0xEA84 && g_fake->rd<std::uint16_t>(kHud + 8) != 0xEA84 ? 0 : icon * 8 + variant;
    };
    g.hud_frame = [](std::uint32_t, int frame, int, int, std::uint32_t, int) {
        const Fake& f = *g_fake;
        const std::uint32_t frames = f.rd<std::uint32_t>(f.d.hud_state + gcw::kHudFrames);
        if (frames == kHud + 0x100) {
            g_fake->frames_drawn.push_back(frame);
            return;
        }
        CHECK_EQ(frame, 0);
        CHECK_EQ(f.rd<std::uint32_t>(frames), 0u);
        const std::uint32_t image = f.rd<std::uint32_t>(f.d.hud_state + gcw::kHudImages);
        const std::uint32_t palette = f.rd<std::uint32_t>(f.d.hud_state + gcw::kHudPalettes);
        CHECK(f.rd<std::uint16_t>(image + 4) == 0 && f.rd<std::uint16_t>(palette + 4) == 0);
        CHECK(f.rd<std::uint8_t>(image + 6) == 2 && f.rd<std::uint8_t>(image + 7) == 1);
        CHECK_EQ(f.rd<std::uint8_t>(f.rd<std::uint32_t>(image) + 7), 37);
        CHECK_EQ(f.rd<std::uint32_t>(f.rd<std::uint32_t>(palette) + 4 * 255), 0x400000FFu);
        // As GetFrameTex leaves them.
        f.wr<std::uint16_t>(image + 4, 0x3400);
        f.wr<std::uint16_t>(palette + 4, 0x3401);
        g_fake->frames_drawn.push_back(-1);
    };
    if (block) g.guest_block = [](std::uint32_t size) { CHECK(size <= 0x3000); return kBlock; };
}
bool clank_named(Fake& f) {
    f.wr<std::int32_t>(kRecord + gcw::kRecordSelected, 0);
    f.frames_drawn.clear();
    f.texts.clear();
    f.selector_draw();
    return f.texts.size() == 3 && f.texts[0].text == "4/5" && f.texts[1].text == "Giant" && f.texts[2].text == "Clank";
}
// The icon of slot 0, drawn first.
int clank_drawn(const Fake& f) { return f.frames_drawn.size() == 7 ? f.frames_drawn[0] : -2; }

void test_giant_clank(bool ntsc, bool paused, bool block) {
    for (bool record_back : {true, false}) {
        Fake f;
        set_up(f, ntsc, paused);
        clank_tables(f);
        clank_record(f, true);
        clank_picture(f, true);
        f.wr<std::int32_t>(f.d.slot_items, 36);
        f.wr<std::int32_t>(f.d.ammo + 4 * 36, 4);
        watch_clank(block);
        const Wheel w{f, paused};
        play(f, 0);
        for (int open = 0; open < 3; ++open) {
            // Whatever is gone by the time the wheel draws, or not back by the next one.
            if (paused) hold_until_freeze(f);
            clank_record(f, !record_back);
            clank_picture(f, false);
            w.open();
            CHECK(clank_named(f));
            CHECK_EQ(clank_drawn(f), block ? -1 : 0);
            CHECK_EQ(f.rd<std::uint32_t>(f.d.hud_state + gcw::kHudImages), kHud + 0x200);
            CHECK_EQ(f.rd<std::uint32_t>(f.d.hud_state + gcw::kHudPalettes), kHud + 0x300);
            // The picture back: the game draws it, whatever the record says.
            clank_picture(f, true);
            CHECK(clank_named(f));
            CHECK_EQ(clank_drawn(f), 0xEA84 * 8);
            clank_picture(f, false);
            f.wr<std::int32_t>(kRecord + gcw::kRecordSelected, -1);
            w.close();
        }
        CHECK(f.logged(block ? "drawn from the copy kept in play" : "no game memory for the copy"));
    }
}

// The Devastator's own record first, before he is bought: his replaces it. And his picture, late.
void test_giant_clank_late() {
    Fake f;
    set_up(f, true, true);
    clank_tables(f);
    clank_record(f, false);
    clank_picture(f, false);
    watch_clank(true);
    play(f, 0);
    clank_record(f, true);
    f.wr<std::int32_t>(f.d.slot_items, 36);
    f.wr<std::int32_t>(f.d.ammo + 4 * 36, 4);
    play(f, 0);
    clank_picture(f, true);
    play(f, 0);
    clank_picture(f, false);
    Wheel{f, true}.open();
    CHECK(clank_named(f));
    CHECK_EQ(clank_drawn(f), -1);
}

// Tables that lead nowhere keep nothing.
void test_unreadable_picture() {
    for (int broken = 0; broken < 6; ++broken) {
        Fake f;
        set_up(f, true, true);
        clank_tables(f);
        clank_record(f, true);
        clank_picture(f, true);
        f.wr<std::int32_t>(f.d.slot_items, 36);
        f.wr<std::int32_t>(f.d.ammo + 4 * 36, 4);
        watch_clank(true);
        if (broken == 0) f.wr<std::uint32_t>(f.d.hud_state + gcw::kHudIcons, 0);
        if (broken == 1) f.wr<std::uint16_t>(kHud + 10, 0);
        if (broken == 2) f.wr<std::uint32_t>(kHud + 0x200 + 3 * 8, 0x80001000u);
        if (broken == 3) f.wr<std::uint8_t>(kHud + 0x200 + 3 * 8 + 6, 200);
        if (broken == 4) f.wr<std::uint32_t>(kHud + 0x300 + 2 * 8, 0x01FFFFF0u);
        if (broken == 5) f.wr<std::uint32_t>(f.d.hud_state + gcw::kHudPalettes, 0xFFFFFFF0u);
        Wheel{f, true}.open();
        clank_picture(f, false);
        CHECK(clank_named(f));
        CHECK_EQ(clank_drawn(f), 0);
        CHECK(f.logged("no copy was made in play"));
    }
}

void test_draw() {
    Fake f;
    set_up(f, true, false);
    open_hud(f);
    play(f, 0x10);
    play(f, 0x10 | 0x2000);  // slot 2: item 0x12, no ammo, "Suck"
    for (int i = 0; i < 10; ++i) {
        play(f, 0x10);
    }
    f.sprites.clear();
    f.texts.clear();
    f.frames_drawn.clear();
    const int w = gc::shim().selector_draw(kRecord);
    CHECK_EQ(w, 210);
    // The ring: four panel quarters at the menu's alpha, centred on Going Commando's panel.
    CHECK(f.sprites.size() >= 5);
    CHECK_EQ(f.sprites[0].frame, gcw::kPanelSprite * 8);
    CHECK_EQ(f.sprites[0].alpha, 128);
    // At the record's place (256, 224) as Ratchet & Clank's hud_screen_position anchors Going
    // Commando's 210 x 200 panel; Ratchet & Clank's ring (200 x 180) centred on it.
    CHECK_EQ(f.sprites[0].x, 256 - 105 + (210 - 200) / 2);
    CHECK_EQ(f.sprites[0].y, 224 - 100 + (200 - 180) / 2);
    // The marker at the selection, pulsing as Ratchet & Clank's (its alpha times 0.75..1).
    bool marker = false;
    for (const Sprite& s : f.sprites) {
        if (s.frame == gcw::kMarkerSprite * 8) {
            marker = true;
            CHECK(s.alpha > 0 && s.alpha <= 128);
        }
    }
    CHECK(marker);
    // Seven icons (slot 3 is empty).
    CHECK_EQ(f.frames_drawn.size(), 7u);
    // No ammo: the name alone, one line, at y + 100, centred at x + 105.
    CHECK_EQ(f.texts.size(), 1u);
    CHECK(f.texts[0].text == "Suck");
    CHECK_EQ(f.texts[0].x, 256);
    CHECK_EQ(f.texts[0].y, 224 - 100 + 100);
    CHECK_EQ(f.texts[0].colour, 0x80f0f0f0u);

    // An ammo weapon: "12/40" at y + 112, the name at y + 75, split at '-' onto +16.
    play(f, 0x10 | 0x8000);  // left of 2: 1, item 0x11 "Pyro-citor"
    for (int i = 0; i < 10; ++i) {
        play(f, 0x10);
    }
    f.texts.clear();
    gc::shim().selector_draw(kRecord);
    CHECK_EQ(f.texts.size(), 3u);
    if (f.texts.size() == 3) {
        CHECK(f.texts[0].text == "12/40");
        CHECK_EQ(f.texts[0].y, 124 + 112);
        CHECK_EQ(f.texts[0].colour, 0x80f0f0f0u);
        CHECK(f.texts[1].text == "Pyro-");
        CHECK_EQ(f.texts[1].y, 124 + 75);
        CHECK(f.texts[2].text == "citor");
        CHECK_EQ(f.texts[2].y, 124 + 75 + 16);
    }
    // No ammo left: red.
    f.wr<std::int32_t>(f.d.ammo + 4 * 0x11, 0);
    f.texts.clear();
    gc::shim().selector_draw(kRecord);
    CHECK(!f.texts.empty() && f.texts[0].text == "0/40" && f.texts[0].colour == 0x804040ffu);
    // A gold weapon: Ratchet & Clank's gold name and icon frame.
    f.wr<std::uint8_t>(f.d.gold + 0x11, 1);
    f.texts.clear();
    f.frames_drawn.clear();
    gc::shim().selector_draw(kRecord);
    CHECK(!f.texts.empty() && f.texts.back().text == "Item211");
    CHECK_EQ(f.frames_drawn[1], (0xE900 + 0x11) * 8 + 4);
}

void test_paused_path() {
    Fake f;
    set_up(f, false, true);  // PAL: the frame counts scaled
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    CHECK_EQ(gc_shim_press_window, 10);
    mark_letterbox(f);
    // Triangle pressed and held: the HUD-open request counts its 4 frames (3 ticks) down, then the
    // gate opens game mode 4, mode 7; that play tick is skipped.
    const int ticks_before = f.play_ticks;
    const int held = hold_until_freeze(f);
    CHECK_EQ(held, 5);
    CHECK_EQ(f.play_ticks, ticks_before + held - 1);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
    CHECK(f.traced("done: the paused open after 4 ticks (state before/after, Triangle held, tap timer, window): 01H 12H 22H 22H 23H"));
    CHECK_EQ(f.rd<std::int32_t>(f.d.mode_freeze_info), gc::kFreezeKind);
    CHECK_EQ(f.rd<std::int32_t>(f.d.mode_freeze_info + 0x14), 0);
    CHECK_EQ(modal(gc::kModalMode), 7);
    CHECK_EQ(modal(gc::kModalWorldDrawn), 1);
    CHECK(gc::shim().in_wheel_freeze());
    // mode_freeze_init paused the music; mode 7 does not: unpaused after it.
    CHECK_EQ(f.music_pauses, 1);
    CHECK_EQ(f.music_unpauses, 1);
    CHECK_EQ(f.pause_group, 2);  // mode_freeze_init's, and menu_set_mode's cmd22(0x5D)
    // Phase 0, then 1: the wheel queued and updated in the freeze (update_hud_elements(1)), the
    // health meter and bolt counter shown.
    freeze(f, 0x10);
    CHECK_EQ(modal(gc::kModalPhase), 1);
    CHECK(!f.open());
    freeze(f, 0x10);
    CHECK(f.open());
    CHECK_EQ(modal(gc::kModalPhase), 1);
    CHECK(f.health_shown > 0 && f.bolts_shown > 0);
    CHECK(f.help_updates > 0);
    CHECK_EQ(f.sound_updates, 2);
    // Held: phase 1 holds (the layer keeps g_modal_timer armed), the world too.
    float x, y;
    stick_at(0.0f, x, y);
    for (int i = 0; i < 30; ++i) {
        freeze(f, 0x10, i < 2 ? 0.0f : x, i < 2 ? 0.0f : y);
    }
    CHECK_EQ(modal(gc::kModalPhase), 1);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
    CHECK_EQ(selected(f), 2);
    CHECK_EQ(f.play_ticks, ticks_before + held - 1);
    // Let go: phase 2 counts down, phase 3 ends: back to play, the sounds and the music on, the
    // pad's history cleared.
    const int unpauses = f.music_unpauses;
    int n = 0;
    while (f.rd<std::int32_t>(f.d.game_mode) == 4 && n < 20) {
        freeze(f, 0);
        ++n;
    }
    CHECK(n >= 2 && n < 20);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    CHECK_EQ(modal(gc::kModalMode), 0);
    CHECK(f.continue_group >= 1);
    CHECK(f.music_unpauses > unpauses);
    CHECK(f.flushes >= 1);
    CHECK_EQ(f.rd<std::int32_t>(f.d.pad + gcw::kPadHistCount), 0);
    // The wheel fades out in play and commits there.
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0x12);
    CHECK(!f.open());
    // Going Commando's bars are left out: Ratchet & Clank's letterbox is never written.
    CHECK(letterbox_untouched(f));
    // No second open from the same press: the history was cleared.
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
}

void test_gate_conditions() {
    Fake f;
    set_up(f, true, true);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    // A refused press stays in the pad's history for the window: cleared before the next case.
    auto forget = [&] { f.wr<std::int32_t>(f.d.pad + gcw::kPadHistCount, 0); };
    // In Clank's mode (1) in a level whose radial is not where the catalogue has it: no paused open.
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroVehicleMode, 1);
    f.match_radial = false;
    gc::shim().connect(-1);
    gc::shim().connect(f.level);
    play(f, 0x10);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    CHECK(f.logged("Clank's radial callbacks were not found"));
    forget();
    f.match_radial = true;
    gc::shim().connect(-1);
    gc::shim().connect(f.level);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroVehicleMode, 0);
    play(f, 0);
    // The slot locked, then fewer than 8 ticks since the level's mode changed: no open.
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroSwitchLock, 2);
    play(f, 0x10);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    forget();
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroSwitchLock, 0);
    play(f, 0);
    f.wr<std::int32_t>(f.d.cinematic_frames, 5);
    play(f, 0x10);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    CHECK_EQ(gc_shim_hud_flag_b, 0);
    // The press is still within the window when the frames reach 8: the request starts then, and
    // the freeze once it is done, Triangle held.
    for (int i = 0; i < 10 && f.rd<std::int32_t>(f.d.game_mode) == 0; ++i) {
        play(f, 0x10);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
}

// The executable's game mode word where the level's program keeps it (Mod::relocate): read and
// written there, not at the executable's address.
void test_relocated_game_mode() {
    Fake f;
    set_up(f, true, true, 0x40);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    hold_until_freeze(f);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
    CHECK_EQ(f.rd<std::int32_t>(gcw::disc_for(true).game_mode), 5);
    CHECK(gc::shim().in_wheel_freeze());
}

// Each level's own callbacks, from the catalogues' places, checked against the function table.
void test_level_callbacks() {
    Fake f;
    f.level = 17;
    set_up(f, true, true);
    CHECK_EQ(gc::shim().level().selector_init, 0x00232DD0u);
    CHECK_EQ(gc::shim().level().selector_update, 0x00232E88u);
    CHECK_EQ(gc::shim().level().selector_draw, 0x00233588u);
    CHECK_EQ(gc::shim().level().bolt_draw, 0x002350E0u);
    CHECK(gc::shim().paused_path_available());
    CHECK(f.logged("level 17: the HUD callbacks found"));
    Fake p;
    p.level = 18;
    set_up(p, false, true);
    CHECK_EQ(gc::shim().level().selector_init, 0x0023B9E8u);
    Fake n;
    n.level = 17;
    n.match_code = false;
    set_up(n, true, true);
    CHECK(!gc::shim().paused_path_available());
    CHECK(n.logged("WARN level 17: the HUD callbacks NOT all found"));
    CHECK(n.logged("NOT that function"));
}

// "Pause while open" on: the game's own Triangle opener is always refused; a tap does nothing and
// never freezes; a release before the request is done cancels it; a double tap within 20 ticks is
// the game's own quick swap, once.
void test_taps() {
    Fake f;
    f.opener = true;
    f.rac1_timers = true;
    set_up(f, true, true);
    for (int i = 0; i < 25; ++i) {
        play(f, 0);
    }
    // A tap: refused quick select, request cancelled as Triangle is let go, no freeze, no switch.
    play(f, 0x10);
    CHECK(!f.open());
    CHECK(f.logged("the game's own quick select refused"));
    CHECK_EQ(gc_shim_hud_flag_b, 1);
    play(f, 0);
    for (int i = 0; i < 25; ++i) {
        play(f, 0);
    }
    CHECK_EQ(f.freeze_inits, 0);
    CHECK_EQ(gc_shim_hud_flag_b, 0);
    CHECK(f.logged("cancelled: Triangle let go"));
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0);
    CHECK_EQ(f.swaps, 0);
    // Held a little, let go before the request is done: cancelled, no freeze.
    play(f, 0x10);
    play(f, 0x10);
    play(f, 0x10);
    play(f, 0);
    for (int i = 0; i < 25; ++i) {
        play(f, 0);
    }
    CHECK_EQ(f.freeze_inits, 0);
    CHECK_EQ(f.swaps, 0);
    // A double tap: the swap, once; the request cancelled; no freeze.
    play(f, 0x10);
    play(f, 0);
    play(f, 0x10);
    play(f, 0);
    for (int i = 0; i < 25; ++i) {
        play(f, 0);
    }
    CHECK_EQ(f.swaps, 1);
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0x11);
    CHECK_EQ(f.freeze_inits, 0);
    // (The gate asks again each tick the press is within its window, so the request ends for good
    // once the presses are out of it.)
    CHECK(f.count_logs("cancelled: Triangle let go") >= 3);
    CHECK(f.logged("double tap: swap from item 0x10 to 0x11 (the quick swap item"));
    // Held past the request's frames: the freeze, once.
    f.wr<std::int32_t>(f.d.hero + gcw::kHeroPendingItem, 0);
    const int held = hold_until_freeze(f);
    CHECK_EQ(held, 6);  // NTSC: 4 frames counted after the tick it is asked
    CHECK_EQ(f.freeze_inits, 1);
    // Let go at once, nothing selected: the freeze ends, nothing committed.
    int n = 0;
    while (f.rd<std::int32_t>(f.d.game_mode) == 4 && n < 20) {
        freeze(f, 0);
        ++n;
    }
    CHECK(n < 10);
    CHECK(!f.logged("watchdog"));
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroPendingItem), 0);
    CHECK_EQ(f.swaps, 1);
    CHECK_EQ(gc_shim_hud_flag_b, 0);
}

// The paused open not possible (the callbacks not found), the pause on: nothing opens; the double
// tap is still the game's.
void test_unavailable_paused_open() {
    Fake f;
    f.level = 17;
    f.match_code = false;
    f.opener = true;
    f.rac1_timers = true;
    set_up(f, true, true);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    for (int i = 0; i < 10; ++i) {
        play(f, 0x10);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    CHECK(!f.open());
    CHECK(f.logged("Triangle: the gate does not open: the quick select's callbacks were not found"));
    play(f, 0);
    for (int i = 0; i < 25; ++i) {
        play(f, 0);
    }
    play(f, 0x10);
    play(f, 0);
    play(f, 0x10);
    play(f, 0);
    CHECK_EQ(f.swaps, 1);
    CHECK_EQ(f.count_logs("Triangle: "), 3);
}

// The freeze's tick hook bypassed (a port that calls the game's update_mode_freeze directly): two
// pictures with no tick end the freeze, the paused open goes off. The picture of the mod's kind is
// Going Commando's, not the dialog.
void test_watchdog_update_bypassed() {
    Fake f;
    set_up(f, true, true);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    hold_until_freeze(f);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
    bool dialog = false;
    for (int i = 0; i < 2; ++i) {
        f.poll(0x10);
        gc::shim().freeze_draw([&] { dialog = true; });
    }
    CHECK(!dialog);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    CHECK(gc::shim().paused_disabled());
    CHECK(f.logged("WARN rac1.freeze.update did not run"));
    CHECK(f.logged("WARN the paused quick select ended by its watchdog: rac1.freeze.update did not run"));
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    for (int i = 0; i < 10; ++i) {
        play(f, 0x10);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    // Another freeze kind is the game's: its own picture.
    f.wr<std::int32_t>(f.d.mode_freeze_info, 2);
    dialog = false;
    gc::shim().freeze_draw([&] { dialog = true; });
    CHECK(dialog);
}

// The wheel's record never opens in the freeze: the watchdog ends it.
void test_watchdog_record_never_opens() {
    Fake f;
    f.block_selector = true;
    set_up(f, false, true);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    hold_until_freeze(f);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
    int n = 0;
    while (f.rd<std::int32_t>(f.d.game_mode) == 4 && n < 60) {
        freeze(f, 0x10);
        ++n;
    }
    // Going Commando's own phases end it: with no quick select to set its timer again
    // (menu_set_state_word_three), phase 1 ends after 3 frames and the counter after 6.
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    CHECK(n < 12);
    CHECK(!f.logged("watchdog"));
    CHECK(f.continue_group >= 1);
}

// A held press opens at the same tick every time (NTSC: the state machine's 4 frames after the
// tick it is asked, tick 5), and a request ends only on a real release.
void test_hold_timing() {
    Fake f;
    f.opener = true;
    f.rac1_timers = true;
    set_up(f, true, true);
    for (int k = 0; k < 3; ++k) {
        for (int i = 0; i < 30; ++i) {
            play(f, 0);
        }
        const int logs = f.count_traced("after 5 ticks (state before/after, Triangle held, tap timer, window): 01H 12H 22H 22H 22H 23H");
        CHECK_EQ(hold_until_freeze(f), 6);
        CHECK_EQ(f.count_traced("after 5 ticks (state before/after, Triangle held, tap timer, window): 01H 12H 22H 22H 22H 23H"), logs + 1);
        int n = 0;
        while (f.rd<std::int32_t>(f.d.game_mode) == 4 && n < 20) {
            freeze(f, 0);
            ++n;
        }
    }
    CHECK_EQ(f.count_logs("cancelled"), 0);
    CHECK_EQ(f.freeze_inits, 3);
    // Held 3 ticks, let go: cancelled on the release (the gate asks again while the press is in its
    // window, and the request ends once it is out), no freeze.
    for (int i = 0; i < 30; ++i) {
        play(f, 0);
    }
    play(f, 0x10);
    play(f, 0x10);
    play(f, 0x10);
    for (int i = 0; i < 15; ++i) {
        play(f, 0);
    }
    CHECK_EQ(f.freeze_inits, 3);
    CHECK_EQ(f.count_logs("cancelled: Triangle let go"), 1);
    CHECK(f.traced(" 01H 12H 22H 21-"));

    // A tap in the 8 ticks after a freeze: the gate does not open, the game's own double tap gets it.
    hold_until_freeze(f);
    while (f.rd<std::int32_t>(f.d.game_mode) == 4) {
        freeze(f, 0);
    }
    play(f, 0x10);
    CHECK(f.logged("fewer than 8 ticks since the game mode changed"));
    CHECK_EQ(f.rd<std::int16_t>(f.d.hero + gcw::kHeroTapTimer), 20);
}

// A completed request can leave state 3 behind after the wheel closes.
// The diagnostics must not report it again on each idle play tick.
void test_completed_request_trace_once() {
    Fake f;
    f.opener = true;
    f.rac1_timers = true;
    set_up(f, true, true);
    for (int i = 0; i < 30; ++i) play(f, 0);
    hold_until_freeze(f);
    CHECK_EQ(f.count_logs("done: the paused open"), 1);
    for (int i = 0; i < 20 && f.rd<std::int32_t>(f.d.game_mode) == 4; ++i)
        freeze(f, 0);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    gc_shim_hud_flag_b = 3; // reproduce the lingering terminal state
    for (int i = 0; i < 120; ++i) play(f, 0);
    CHECK_EQ(f.count_logs("done: the paused open"), 1);
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    gc_shim_hud_flag_b = 0;
    hold_until_freeze(f);
    CHECK_EQ(f.count_logs("done: the paused open"), 2);
}

// The double tap's logs: a swap (from, to, its timers), and a second release that does not swap
// and why.
void test_double_tap_logs() {
    Fake f;
    f.opener = true;
    f.rac1_timers = true;
    set_up(f, true, true);
    for (int i = 0; i < 30; ++i) {
        play(f, 0);
    }
    play(f, 0x10);
    play(f, 0);
    play(f, 0x10);
    play(f, 0);
    CHECK_EQ(f.swaps, 1);
    CHECK(f.logged("double tap: swap from item 0x10 to 0x11 (the quick swap item; tap timer 20, window 19 before)"));
    // The quick swap item already in hand: no swap, and why.
    f.wr<std::int32_t>(f.d.hero + gcw::kHeroItem, 0x11);
    for (int i = 0; i < 30; ++i) {
        play(f, 0);
    }
    play(f, 0x10);
    play(f, 0);
    play(f, 0x10);
    play(f, 0);
    CHECK_EQ(f.swaps, 1);
    CHECK(f.logged("no swap: the quick swap item is in hand (item 0x11, quick swap 0x11"));
}

// Weapons picked with the wheel go through Ratchet & Clank's own change of item (the pending item,
// hero_switch_item's bookkeeping), so the double tap swaps between the last two: A, then B, picked;
// a double tap goes back to A, another to B.
void test_wheel_picks_then_double_tap() {
    Fake f;
    f.opener = true;
    f.rac1_timers = true;
    f.rac1_switch = true;
    set_up(f, true, true);
    f.wr<std::int32_t>(f.d.hero + gcw::kHeroItem, 0x10);
    f.wr<std::int32_t>(f.d.hero + gcw::kHeroRequestedItem, 0x10);
    f.wr<std::int32_t>(f.d.last_weapon, 0x10);
    f.wr<std::int32_t>(f.d.quick_swap_item, 0);
    auto pick = [&](float angle) {
        for (int i = 0; i < 30; ++i) {
            play(f, 0);
        }
        hold_until_freeze(f);
        float x, y;
        stick_at(angle, x, y);
        for (int i = 0; i < 6; ++i) {
            freeze(f, 0x10, i < 2 ? 0.0f : x, i < 2 ? 0.0f : y);
        }
        int n = 0;
        while (f.rd<std::int32_t>(f.d.game_mode) == 4 && n < 20) {
            freeze(f, 0);
            ++n;
        }
        for (int i = 0; i < 30; ++i) {
            play(f, 0);
        }
    };
    auto double_tap = [&] {
        for (int i = 0; i < 30; ++i) {
            play(f, 0);
        }
        play(f, 0x10);
        play(f, 0);
        play(f, 0x10);
        play(f, 0);
        for (int i = 0; i < 30; ++i) {
            play(f, 0);
        }
    };
    pick(-kPi / 4);  // slot 1: item 0x11 (A)
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroItem), 0x11);
    pick(0.0f);  // slot 2: item 0x12 (B)
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroItem), 0x12);
    CHECK_EQ(f.rd<std::int32_t>(f.d.quick_swap_item), 0x11);
    CHECK_EQ(f.rd<std::int32_t>(f.d.last_weapon), 0x12);
    double_tap();
    CHECK_EQ(f.swaps, 1);
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroItem), 0x11);
    CHECK(f.logged("double tap: swap from item 0x12 to 0x11 (the quick swap item"));
    double_tap();
    CHECK_EQ(f.swaps, 2);
    CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroItem), 0x12);
    CHECK(f.logged("double tap: swap from item 0x11 to 0x12 (the quick swap item"));
    CHECK_EQ(f.freeze_inits, 2);
}

// A tick of whichever mode the game is in.
void tick(Fake& f, std::uint32_t held) {
    if (f.rd<std::int32_t>(f.d.game_mode) == 4) {
        freeze(f, held);
    } else {
        play(f, held);
    }
}

// A natural double tap with "Pause while open" on: two presses of `hold` ticks, `gap` ticks apart.
// Going Commando's mode 7 runs the double tap's timers too (its level programs' UpdateModalState
// calls hero_update_button_hold_timers where rac2-decomp's C calls stub_empty_20), so a second press
// long enough to open the paused quick select still swaps as it is let go.
void test_natural_double_tap() {
    for (int hold : {2, 3, 4, 5, 6}) {
        for (int gap : {3, 5, 7}) {
            Fake f;
            f.opener = true;
            f.rac1_timers = true;
            f.rac1_switch = true;
            set_up(f, true, true);
            f.wr<std::int32_t>(f.d.hero + gcw::kHeroItem, 0x12);
            f.wr<std::int32_t>(f.d.hero + gcw::kHeroRequestedItem, 0x12);
            f.wr<std::int32_t>(f.d.last_weapon, 0x12);
            f.wr<std::int32_t>(f.d.quick_swap_item, 0x11);
            for (int i = 0; i < 30; ++i) {
                play(f, 0);
            }
            for (int i = 0; i < hold; ++i) tick(f, 0x10);
            for (int i = 0; i < gap; ++i) tick(f, 0);
            for (int i = 0; i < hold; ++i) tick(f, 0x10);
            for (int i = 0; i < 40; ++i) tick(f, 0);
            if (f.rd<std::int32_t>(f.d.hero + gcw::kHeroItem) != 0x11) {
                std::fprintf(stderr, "natural double tap: hold %d, gap %d: item 0x%X, freezes %d\n", hold, gap,
                             f.rd<std::int32_t>(f.d.hero + gcw::kHeroItem), f.freeze_inits);
            }
            CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroItem), 0x11);
            CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
        }
    }
}

// "Hold before pausing": the countdown's start only. "A little longer" (the default, 8 frames):
// a 6-tick tap never pauses, a natural double tap swaps with no pause, a hold opens at tick 9;
// "Longer" (12) at tick 13; "Going Commando" (4) at tick 5; PAL scaled (8 -> 7: tick 8).
void test_open_delay_setting() {
    struct Case {
        bool ntsc;
        int frames;
        int opens_at;
    };
    for (const Case c : {Case{true, gc::kOpenDelayLittleLonger, 9}, Case{true, gc::kOpenDelayLonger, 13},
                         Case{true, gc::kGcOpenDelay, 5}, Case{false, gc::kOpenDelayLittleLonger, 8}}) {
        Fake f;
        f.opener = true;
        f.rac1_timers = true;
        f.rac1_switch = true;
        set_up(f, c.ntsc, true);
        gc::shim().set_options(true, true, c.frames);
        f.wr<std::int32_t>(f.d.hero + gcw::kHeroItem, 0x12);
        f.wr<std::int32_t>(f.d.hero + gcw::kHeroRequestedItem, 0x12);
        f.wr<std::int32_t>(f.d.last_weapon, 0x12);
        f.wr<std::int32_t>(f.d.quick_swap_item, 0x11);
        for (int i = 0; i < 30; ++i) {
            play(f, 0);
        }
        CHECK_EQ(hold_until_freeze(f) - 1, c.opens_at);
        while (f.rd<std::int32_t>(f.d.game_mode) == 4) {
            freeze(f, 0);
        }
        if (c.frames != gc::kOpenDelayLittleLonger || !c.ntsc) {
            continue;
        }
        // A 6-tick tap: no pause.
        for (int i = 0; i < 30; ++i) play(f, 0);
        const int freezes = f.freeze_inits;
        for (int i = 0; i < 6; ++i) tick(f, 0x10);
        for (int i = 0; i < 30; ++i) tick(f, 0);
        CHECK_EQ(f.freeze_inits, freezes);
        // A double tap of 6-tick presses, 5 apart: the swap, no pause.
        for (int i = 0; i < 6; ++i) tick(f, 0x10);
        for (int i = 0; i < 5; ++i) tick(f, 0);
        for (int i = 0; i < 6; ++i) tick(f, 0x10);
        for (int i = 0; i < 30; ++i) tick(f, 0);
        CHECK_EQ(f.freeze_inits, freezes);
        CHECK_EQ(f.rd<std::int32_t>(f.d.hero + gcw::kHeroItem), 0x11);
        CHECK_EQ(f.swaps, 1);
    }
}

void test_quick_swap() {
    Fake f;
    set_up(f, false, true);
    gc::Shim& s = gc::shim();
    auto timers = [&] {
        gc::CopyScope scope(s);
        hero_update_button_hold_timers();
    };
    const std::uint32_t h = f.d.hero;
    // First press: the tap timer (20 frames: 17 ticks on PAL).
    f.poll(0x10);
    timers();
    // (Both timers count down first, then the press sets the tap timer.)
    CHECK_EQ(f.rd<std::int16_t>(h + gcw::kHeroTapTimer), 17);
    // Released: the window opens.
    f.poll(0);
    timers();
    CHECK_EQ(f.rd<std::int16_t>(h + gcw::kHeroTapWindow), 17);
    // Pressed and released again in the window: the quick swap item pending, the timers cleared,
    // the swap counted.
    f.poll(0x10);
    timers();
    f.poll(0);
    timers();
    CHECK_EQ(f.rd<std::int32_t>(h + gcw::kHeroPendingItem), 0x11);
    CHECK_EQ(f.rd<std::int16_t>(h + gcw::kHeroTapTimer), 0);
    CHECK_EQ(f.rd<std::int16_t>(h + gcw::kHeroTapWindow), 0);
    CHECK_EQ(f.rd<std::uint16_t>(f.d.usage_stats + gcw::kUsageStride * gcw::kUsageQuickSwap), 1);
    // With the wrench in hand: the last weapon.
    f.wr<std::int32_t>(h + gcw::kHeroItem, 8);
    f.wr<std::int32_t>(h + gcw::kHeroPendingItem, 0);
    f.poll(0x10);
    timers();
    f.poll(0);
    timers();
    f.poll(0x10);
    timers();
    f.poll(0);
    timers();
    CHECK_EQ(f.rd<std::int32_t>(h + gcw::kHeroPendingItem), 0x13);
    // The window runs out: no swap.
    f.wr<std::int32_t>(h + gcw::kHeroPendingItem, 0);
    f.poll(0x10);
    timers();
    f.poll(0);
    timers();
    for (int i = 0; i < 40; ++i) {
        f.poll(0);
        timers();
    }
    f.poll(0x10);
    timers();
    f.poll(0);
    timers();
    CHECK_EQ(f.rd<std::int32_t>(h + gcw::kHeroPendingItem), 0);
}

}  // namespace

// Clank's Gadgebot radial (vehicle mode 1), as Going Commando's gate pauses its mode 1: a held
// Triangle holds the world while Ratchet & Clank's own four-slot radial is open; the command is
// chosen with the stick, and letting go ends the pause, the radial's choice left for the
// Gadgebots and its fade-out in play.
void test_clank_radial_paused(bool ntsc) {
    Fake f;
    f.opener = true;
    set_up(f, ntsc, true);
    CHECK(gc::shim().radial_path_available());
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroVehicleMode, 1);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    // The game's own Triangle opens the radial at once; the held press pauses it.
    play(f, 0x10);
    CHECK(f.radial());
    int n = 0;
    while (f.rd<std::int32_t>(f.d.game_mode) == 0 && n < 20) {
        play(f, 0x10);
        ++n;
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
    CHECK(gc::shim().radial_freeze());
    CHECK(f.logged("Clank's radial callbacks found"));
    const int ticks = f.play_ticks;
    const std::uint32_t glow_z = f.d.hero + gcw::kHeroGlowPosition + 8;
    // Pictures since the last tick had already lowered it when the pause began.
    f.wr<float>(glow_z, 4.5f);
    // Held, with the stick up and then right: the world holds, the radial stays and follows it.
    for (int i = 0; i < 60; ++i) {
        freeze(f, 0x10, 0.0f, -1.0f);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
    CHECK_EQ(f.play_ticks, ticks);
    CHECK(f.radial());
    // Clank's antenna glow stays where it was through the pause's pictures.
    CHECK(f.rd<float>(glow_z) == 5.0f - 0.02f);
    CHECK(f.logged("Clank's radial is open in the pause"));
    const std::int32_t up = selected(f);
    CHECK(up >= 0 && up < 4);
    const int clicks = f.clicks;
    for (int i = 0; i < 5; ++i) {
        freeze(f, 0x10, 1.0f, 0.0f);
    }
    const std::int32_t right = selected(f);
    CHECK(right >= 0 && right < 4 && right != up);
    CHECK_EQ(f.clicks, clicks + 1);
    CHECK_EQ(f.radial_choice, -1);
    // Let go: the command is chosen at once, and the pause ends within a few ticks.
    n = 0;
    while (f.rd<std::int32_t>(f.d.game_mode) == 4 && n < 30) {
        freeze(f, 0);
        ++n;
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    CHECK(n <= 4);
    CHECK_EQ(f.radial_choice, 0x30 + right);
    CHECK(!f.logged("watchdog"));
    CHECK(f.continue_group >= 1);
    CHECK(!gc::shim().radial_freeze());
    // The radial fades out in play and closes; no second open from the same press.
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    CHECK(!f.open());
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    CHECK_EQ(f.radial_choice, 0x30 + right);
}

// "Pause while open" off: Clank's radial is the game's, over the running game.
void test_clank_radial_unpaused() {
    Fake f;
    f.opener = true;
    set_up(f, false, false);
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroVehicleMode, 1);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    for (int i = 0; i < 30; ++i) {
        play(f, 0x10, 1.0f, 0.0f);
        CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    }
    CHECK(f.radial());
    play(f, 0);
    CHECK(f.radial_choice >= 0x30);
}

// "Pause Clank's Gadgebot wheel" off: Clank's radial stays unpaused; Ratchet's quick select still pauses.
void test_clank_radial_setting_off() {
    Fake f;
    f.opener = true;
    set_up(f, false, true);
    gc::shim().set_clank_pause(false);
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroVehicleMode, 1);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    for (int i = 0; i < 30; ++i) {
        play(f, 0x10, 1.0f, 0.0f);
        CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
    }
    CHECK(f.radial());
    CHECK(f.logged("Pause Clank's Gadgebot wheel"));
    play(f, 0);
    CHECK(f.radial_choice >= 0x30);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    f.wr<std::int32_t>(f.d.pad + gcw::kPadHistCount, 0);
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroVehicleMode, 0);
    for (int i = 0; i < 20 && f.rd<std::int32_t>(f.d.game_mode) == 0; ++i) {
        play(f, 0x10);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 4);
}

// A level without Clank's sections has no radial: in mode 1 the gate does not open.
void test_clank_radial_absent() {
    Fake f;
    f.level = 3;
    set_up(f, false, true);
    CHECK(!gc::shim().radial_path_available());
    CHECK(gc::shim().paused_path_available());
    f.wr<std::uint8_t>(f.d.hero + gcw::kHeroVehicleMode, 1);
    for (int i = 0; i < 12; ++i) {
        play(f, 0);
    }
    for (int i = 0; i < 20; ++i) {
        play(f, 0x10);
    }
    CHECK_EQ(f.rd<std::int32_t>(f.d.game_mode), 0);
}

int main() {
    test_frames_and_ticks();
    test_pad_history_and_press_window();
    test_selection_math();
    test_dpad_neighbours();
    test_fades_and_commit();
    test_draw();
    test_mouse_wheel_pointer();
    test_service_tables();
    test_eqs_controller_report();
    test_eqs_paused_page_commit();
    for (bool paused : {true, false}) {
        test_added_weapon_pages(false, paused);
        test_added_weapon_pages(true, paused);
        test_added_empty_pages(paused);
        for (bool ntsc : {false, true}) for (bool block : {true, false}) test_giant_clank(ntsc, paused, block);
        for (std::uint32_t count : {1u, 2u, 3u}) {
            test_added_weapon_with_eqs(count, paused, false);
            test_added_weapon_with_eqs(count, paused, true);
        }
    }
    test_early_turn();
    test_unreadable_page();
    test_giant_clank_late();
    test_unreadable_picture();
    test_paused_path();
    test_gate_conditions();
    test_relocated_game_mode();
    test_level_callbacks();
    test_taps();
    test_hold_timing();
    test_completed_request_trace_once();
    test_double_tap_logs();
    test_wheel_picks_then_double_tap();
    test_natural_double_tap();
    test_open_delay_setting();
    test_unavailable_paused_open();
    test_watchdog_update_bypassed();
    test_watchdog_record_never_opens();
    test_quick_swap();
    test_clank_radial_paused(false);
    test_clank_radial_paused(true);
    test_clank_radial_unpaused();
    test_clank_radial_setting_off();
    test_clank_radial_absent();
    std::printf("%d checks, %d failed\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
