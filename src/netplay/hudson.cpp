// Netplay's side of the engine the three Mario Party games share: what a game gives netplay's core
// (core/netplay_core.h), and what makes the engine's logic turn the same inputs into the same state on every computer.
// The engine's code is the same in each game, at its own addresses, which the game's GameSpec gives (netplay.h); its
// us.toml puts the hooks below (mp_netplay_*) at its own functions. Mario Party's are named here as the examples, by
// that game's decomp (src/engine/*.c and its numbered files).
//
// How the engine reads its pads: at each VI the controller thread (Mario Party's func_80013974, src/engine/pad.c) reads
// the four pads (osContStartReadData, osContGetReadData) into a ring of 8 entries, 4 OSContPads (0x18 bytes) each, with
// a count waiting, the last one read and the next to write. Once a frame the game (func_80013E84) drains the ring
// through func_80013B00, one entry a call, into ContBtn, ContBtnTrg, ContStkX/Y. How many entries wait depends on how
// the frame lined up with the VIs, so the same play can give the game a frame of one entry, or of three, or of none:
// that is the timing two computers can't share.
//
// While netplay runs (a recording, a replay, a session), then:
// - The hook at the controller thread's read (mp_netplay_si_read) has netplay sample this computer's pads, and skips
//   the read: the game's ring is no longer written at the VI.
// - The hook at the frame's drain (mp_netplay_pad_frame) hands RDRAM to netplay, which hashes the game state and gives
//   back the frame's inputs, and writes exactly spec.samples entries of them into the game's ring, which the game's
//   own drain then reads. A frame here is one call of the drain.
//
// The game's logic also reads clocks that run in real time, which two computers never share, so while netplay runs
// they run by the frame instead:
// - The VI count, which the VI handler adds one to at each VI (mp_netplay_vi_tick): two a frame from the frame netplay
//   is on. The main loop and the swap chain, which wait on it for the VIs that really passed, read netplay's count of
//   those instead (mp_netplay_real_vi).
// - The count of frames drawn: the frame netplay is on, at each frame's start.
// - The CPU's count register, which copies of frandom seed themselves from (mp_netplay_count): a count from the frame.
// And it waits on the game's threads whose answers come as real time passes:
// - The SI manager's (siman.c): a process that asks it for something and doesn't want to block sleeps a frame at a
//   time until the answer comes. While netplay runs it waits for the answer there and then (mp_netplay_si_wait).
// - The sound driver's: it makes sound at each retrace and moves the music's and the sounds' state on as it does, and
//   the logic reads that state back (omMain waits for the music to stop before it changes scenes). While netplay runs
//   it gets as many retraces at each frame's start as the frame before took in real time where it was first played
//   (2 to 4, netplay::Frame's vis, from frame_vis), makes a fixed number of samples at each, and the frame waits for it
//   (step_audio).
// - A board's background loader's: the board waits for each piece it sends to be finished.
// - A player who left the session is made a computer player (take_over_left, from netplay::Frame's left).
// The game state the hash covers is RDRAM less what spec.excluded, the live processes' stacks and the frames' display
// lists name, with the heaps' free blocks zeroed first (state_ranges).
//
// The environment: core/netplay_core.cpp lists the core's variables. MP_NETPLAY_PRC_SURVEY is this file's.

#include "netplay.h"
#include "recompui/recompui.h"
#include "core/netplay_core.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "SDL.h"
#include "recomp.h"
#include "ultramodern/ultra64.h"
#include "librecomp/mods.hpp"
#include "librecomp/files.hpp"
#include "ultramodern/ultramodern.hpp"
#include "../board_options.h"
#include "../process_threads.h"

using netplay::Range;

// The game's (each game's src/game/recomp_api.cpp): the overlays loaded, as (ram, rom, size) triples, and loading them
// again where a snapshot is taken up.
std::vector<uint32_t> mp_overlays_loaded();
void mp_overlays_reload(const std::vector<uint32_t>& triples);
// The runtime's EEPROM.
void save_read(uint8_t* rdram, PTR(void) rdram_address, uint32_t offset, uint32_t count);
void save_write_ptr(const void* in, uint32_t offset, uint32_t count);

namespace {
    mp_netplay::GameSpec spec;
    bool have_spec = false;

    constexpr int PAD_SIZE = 6;
    // The CPU's count register runs at 46.875 MHz: 1562500 counts a frame at 30 frames a second.
    constexpr uint64_t COUNTS_PER_FRAME = 1562500;
    constexpr uint32_t RDRAM_SIZE = 8 * 1024 * 1024;
    constexpr uint32_t HEAP_NODE = 0x10;
    constexpr uint32_t OSTHREAD_SIZE = 0x1B0;

    std::string build_version;
    std::string build_commit;

    // The VIs that really passed, and the VI count the game reads while netplay runs.
    std::atomic<uint32_t> real_vis{ 0 };
    std::atomic<uint32_t> game_vis{ 0 };
    // The retraces the sound driver steps for the frame to come: the frame before's vis (netplay::Frame's), the VIs it
    // took in real time where it was played first, so the sound keeps pace with real time when frames run slow.
    int audio_vis = 2;
    // frame_vis: real_vis when it was last asked, and the VIs owed beyond the 4 a frame carries, up to 4 more.
    uint32_t vis_asked = 0;
    int vis_owed = 0;
    // For session.log, every 600 frames: the VIs they took, and how often the sound ran dry meanwhile.
    int vis_window_frames = 0;
    int vis_window_total = 0;
    std::atomic<int> sound_gaps{ 0 };
    double window_audio_ms = 0, window_advance_ms = 0; // the time the frames spent stepping the sound, and in netplay

    bool in_rdram(uint32_t addr, uint32_t size) {
        return addr >= 0x80000000u && addr - 0x80000000u <= RDRAM_SIZE && size <= RDRAM_SIZE - (addr - 0x80000000u);
    }

    uint32_t read_word(const uint8_t* rdram, uint32_t addr) {
        uint32_t w;
        memcpy(&w, rdram + (addr - 0x80000000u), sizeof(w));
        return w;
    }

    // Zeroes every free block of a heap. A block the game frees keeps whatever was last written to it, and some of that
    // was written as real time passed: the dead part of a process's stack, below where it sleeps, holds what the sound
    // library left there as it read the audio thread's state. A block it allocates again starts with all of it. With
    // the free blocks zeroed at each frame's start, nothing a run leaves behind reaches the next allocation, and the
    // hash covers only what the game keeps.
    void zero_free_blocks(uint8_t* rdram, uint32_t heap_var) {
        uint32_t start = read_word(rdram, heap_var);
        uint32_t node = start;
        for (int n = 0; n < 1 << 16; n++) {
            if (!in_rdram(node, HEAP_NODE)) {
                return;
            }
            uint32_t size = read_word(rdram, node);
            uint32_t flags = read_word(rdram, node + 4);
            if ((flags >> 24) != 0xA5 || size < HEAP_NODE || !in_rdram(node, size)) {
                return;
            }
            if (((flags >> 16) & 0xFF) == 0) {
                memset(rdram + (node + HEAP_NODE - 0x80000000u), 0, size - HEAP_NODE);
            }
            node = read_word(rdram, node + 12);
            if (node == start) {
                return;
            }
        }
    }

    // The stacks of the processes that are alive, which the hash leaves out: as above, what lies below where each
    // sleeps is what was left there, and where that is the scheduler on threads doesn't record (it keeps a process's
    // registers on its thread, not in its jmp_buf). A process's own heap (process.c) is its Process, then its stack up
    // to base_sp, 8 bytes past which it ends. What a process keeps in its stack frames shows soon enough in what it does.
    std::vector<std::pair<uint32_t, uint32_t>> process_stacks(const uint8_t* rdram) {
        std::vector<std::pair<uint32_t, uint32_t>> out;
        if (spec.process_top == 0) {
            return out;
        }
        uint32_t p = read_word(rdram, spec.process_top);
        for (int n = 0; n < 1024 && p != 0 && in_rdram(p, 0x90); n++) {
            uint32_t heap = read_word(rdram, p + spec.process_heap);
            uint32_t base_sp = read_word(rdram, p + spec.process_base_sp);
            if (in_rdram(heap, HEAP_NODE)) {
                uint32_t lo = heap + read_word(rdram, heap) + HEAP_NODE;
                uint32_t hi = base_sp + 8;
                if (lo < hi && hi - lo <= 0x100000 && in_rdram(lo, hi - lo)) {
                    out.emplace_back(lo & ~3u, hi);
                }
            }
            p = read_word(rdram, p);
        }
        return out;
    }

    // Writes the frame's samples into the game's ring as the next spec.samples entries after the last one read.
    void fill_ring(uint8_t* rdram, const netplay::Frame& fr) {
        gpr ring = (int32_t)spec.ring;
        gpr ring_read = (int32_t)spec.ring_read;
        int read = MEM_H(0, ring_read);
        for (int i = 0; i < spec.samples; i++) {
            gpr entry = ring + ((read + 1 + i) % spec.ring_entries) * spec.entry_size;
            for (int port = 0; port < netplay::PORTS; port++) {
                const netplay::Pad& p = fr.samples[i][port];
                MEM_HU(port * PAD_SIZE + 0, entry) = p.button;
                MEM_B(port * PAD_SIZE + 2, entry) = p.stick_x;
                MEM_B(port * PAD_SIZE + 3, entry) = p.stick_y;
                MEM_BU(port * PAD_SIZE + 4, entry) = p.err_no;
            }
        }
        MEM_H(0, (int32_t)spec.ring_count) = spec.samples;
        MEM_H(spec.ring_write_offset, ring_read) = (read + 1 + spec.samples) % spec.ring_entries;
    }

    // The display lists the logic writes each frame, which the game only draws and never reads back. A wipe draws the
    // frame before from the frame buffer the swap chain last chose, which it chose on its own thread as real time
    // passed, and puts its address in the display list.
    std::vector<std::pair<uint32_t, uint32_t>> display_lists(uint8_t* rdram) {
        std::vector<std::pair<uint32_t, uint32_t>> out;
        if (spec.dl_list == 0) {
            return out;
        }
        uint32_t count = (uint8_t)MEM_BU(0, (int32_t)spec.dl_count);
        uint32_t size = 8 * (uint32_t)(uint16_t)MEM_HU(0, (int32_t)spec.dl_size);
        for (uint32_t i = 0; i < count && i < 8; i++) {
            uint32_t dl = (uint32_t)MEM_W(0, (int32_t)(spec.dl_list + 4 * i));
            if (dl >= 0x80000000u && dl + size <= 0x80000000u + RDRAM_SIZE && size != 0) {
                out.push_back({ dl, dl + size });
            }
        }
        return out;
    }

    // The game state, for the hash: RDRAM less what spec.excluded and spec.unhashed name and the stacks of the
    // processes alive, with the heaps' free blocks zeroed first.
    void state_ranges(uint8_t* rdram, std::vector<Range>& out) {
        for (uint32_t heap : spec.heaps) {
            zero_free_blocks(rdram, heap);
        }
        std::vector<Range> left_out;
        for (const auto& r : spec.excluded) left_out.push_back({ r.start, r.end });
        for (const auto& r : spec.unhashed) left_out.push_back({ r.start, r.end });
        for (auto [lo, hi] : process_stacks(rdram)) {
            left_out.push_back({ lo, hi });
        }
        for (auto [lo, hi] : display_lists(rdram)) {
            left_out.push_back({ lo, hi });
        }
        std::sort(left_out.begin(), left_out.end(), [](const Range& a, const Range& b) { return a.start < b.start; });
        uint32_t at = 0x80000000u;
        for (const Range& r : left_out) {
            if (r.start > at) {
                out.push_back({ at, r.start });
            }
            at = std::max(at, r.end);
        }
        if (at < 0x80000000u + RDRAM_SIZE) {
            out.push_back({ at, 0x80000000u + RDRAM_SIZE });
        }
    }

    // What two copies must share to play alike: the ROM, the build, the mods enabled, and the options that change play
    // (the board's Board Movement and Map Scrolling, board_options.cpp).
    std::string identity() {
        char rom[32];
        snprintf(rom, sizeof(rom), "%016llX", (unsigned long long)spec.rom_hash);
        std::string out = std::string("rom: ") + rom + "\n";
        out += "build: " + build_version + " (" + (build_commit.empty() ? std::string("unknown") : build_commit) + ")\n";
        std::vector<std::string> mods;
        for (const auto& mod : recomp::mods::get_all_mod_details(spec.game_id)) {
            if (recomp::mods::is_mod_enabled(mod.mod_id)) {
                mods.push_back(mod.mod_id + " " + mod.version.to_string());
            }
        }
        std::sort(mods.begin(), mods.end());
        out += "mods:";
        for (const std::string& m : mods) {
            out += " " + m;
        }
        out += "\n";
        out += std::string("Board Movement: ") + (mp_board_movement_fast() ? "Fast" : "Original") + "\n";
        out += std::string("Map Scrolling: ") + (mp_map_scrolling_fast() ? "Fast" : "Original") + "\n";
        return out;
    }
}

// The game's save file: the runtime's, or before the game has started (a lobby's handshake, from the launcher) where
// the runtime will keep it, saves/<save_file_name> in the config folder.
static std::filesystem::path save_file_path() {
    std::filesystem::path path = ultramodern::get_save_file_path();
    if (path.empty()) {
        path = recomp::get_config_path() / "saves" / spec.save_file_name;
    }
    return path;
}

// The save a session plays from: this copy's EEPROM as the runtime read it at the start (its save file, or none).
static std::vector<uint8_t> host_save() {
    std::vector<uint8_t> save(spec.save_size, 0);
    std::ifstream file = recomp::open_input_file_with_backup(save_file_path(), std::ios_base::binary);
    if (file.good()) {
        file.read(reinterpret_cast<char*>(save.data()), std::streamsize(save.size()));
    }
    return save;
}

// A guest plays from the host's save, kept in saves/netplay so that its own save stays as it was: what the session
// saves goes there too.
static void use_host_save(const std::vector<uint8_t>& save) {
    std::filesystem::path path = ultramodern::get_save_file_path();
    std::filesystem::path folder = path.parent_path() / "netplay";
    std::filesystem::create_directories(folder);
    std::vector<uint8_t> whole = save;
    whole.resize(spec.save_size, 0);
    {
        std::ofstream file(folder / path.filename(), std::ios_base::binary | std::ios_base::trunc);
        file.write(reinterpret_cast<const char*>(whole.data()), std::streamsize(whole.size()));
    }
    std::filesystem::remove(folder / (path.filename().u8string() + u8".bak"));
    ultramodern::change_save_file(u8"netplay", path.stem().u8string());
    fprintf(stderr, "[netplay] playing from the host's save\n");
}

void mp_netplay::start() {
    netplay::start();
    // Closing the window during a session says goodbye at once (netplay::leave), so the others needn't wait for this
    // copy to go quiet. The watch runs on the thread that takes the window's events, before the frontend quits.
    static bool watching = false;
    if (!watching && netplay::active()) {
        watching = true;
        SDL_AddEventWatch([](void*, SDL_Event* event) {
            if (event->type == SDL_QUIT ||
                (event->type == SDL_WINDOWEVENT && event->window.event == SDL_WINDOWEVENT_CLOSE)) {
                netplay::leave();
            }
            return 0;
        }, nullptr);
    }
}

void mp_netplay::leave() {
    netplay::leave();
}

void mp_netplay::note_sound_gap() {
    sound_gaps++;
}

bool mp_netplay::active() {
    return netplay::mode() == netplay::Mode::Session;
}

bool mp_netplay::fixed_aspect() {
    return netplay::active();
}

static bool can_snapshot(const uint8_t* rdram);
static void settle(uint8_t* rdram);
static void before_take_up(uint8_t* rdram);
static void after_take_up(uint8_t* rdram);
static void give_back(uint8_t* rdram, uint8_t ports);
static void hold_screen(bool waiting);
static std::vector<uint8_t> extra_state();
static void set_extra_state(const std::vector<uint8_t>& in);

void mp_netplay::init(const GameSpec& game_spec, const ultramodern::input::callbacks_t& callbacks,
                      const std::string& version, const std::string& commit) {
    spec = game_spec;
    have_spec = true;
    build_version = version;
    build_commit = commit;
    netplay::Game game;
    game.samples_per_frame = spec.samples;
    game.state_ranges = state_ranges;
    game.identity = identity;
    game.data_folder = []() {
        // Beside the saves folder, in the config folder (the program's own folder in portable mode): netplay/. Not
        // from the save's path, which a guest's session moves into saves/netplay.
        static std::string folder = (recomp::get_config_path() / "netplay").string();
        return folder;
    };
    game.can_snapshot = can_snapshot;
    game.before_take_up = before_take_up;
    game.after_take_up = after_take_up;
    game.settle = settle;
    game.give_back = give_back;
    game.hold_screen = hold_screen;
    game.live_ranges = [](const uint8_t*, std::vector<netplay::Range>& out) {
        // What the hash leaves out (excluded): the system threads' and the runtime's, as real time passes. But not the
        // sound's: its driver's data, its heap and its thread's stack and queues go with the save, all but the thread's
        // OSThread. The sound steps a frame at a time with the game (step_audio) and its thread waits at the top of its
        // loop between frames, so at a frame's start they are whole; and a scene waits for its sound to stop before it
        // changes (omMain), which only the save's own sound does. Kept as they were, the board's music played on after
        // a resync back to a minigame's results, and the game waited for it to stop for good: a black screen. Without
        // the thread's own stack and queues with them, the sound's next task was garbage.
        out.clear();
        for (const SpecRange& r : spec.excluded) {
            if (spec.sound_thread_area != 0 && r.start == spec.sound_thread_area) {
                if (spec.sound_thread != 0) {
                    out.push_back({ spec.sound_thread, spec.sound_thread + OSTHREAD_SIZE });
                }
            } else if ((spec.sound_driver == 0 || r.start != spec.sound_driver) &&
                       (spec.audio_heap == 0 || r.start != spec.audio_heap)) {
                out.push_back({ r.start, r.end });
            }
        }
    };
    game.show_resync = [](bool shown) {
        // Over the game, which waits meanwhile: the save on its way, and the game going back to it.
        if (shown) {
            recompui::open_notification("Resyncing", "Getting everyone's game back in step...");
        } else {
            recompui::close_prompt();
        }
    };
    game.frame_vis = []() {
        // The VIs since the last frame, 2 to 4; a longer stall is carried into the next frames, a little at a time.
        uint32_t now = real_vis.load();
        int passed = int(now - vis_asked);
        vis_asked = now;
        int total = std::min(passed + vis_owed, 8);
        int vis = std::clamp(total, 2, 4);
        vis_owed = std::max(0, total - vis);
        vis_window_total += passed;
        if (++vis_window_frames == 600) {
            char line[200];
            snprintf(line, sizeof(line), "[netplay] frame %" PRIu64 ": the last 600 frames ran at %.1f a second; the "
                    "sound ran dry %d times; a frame spent %.1f ms stepping the sound, %.1f ms in netplay\n",
                    netplay::frame(), 600.0 * 60.0 / std::max(vis_window_total, 1), sound_gaps.exchange(0),
                    window_audio_ms / 600, window_advance_ms / 600);
            window_audio_ms = window_advance_ms = 0;
            netplay::log_line(line);
            vis_window_frames = 0;
            vis_window_total = 0;
        }
        return vis;
    };
    game.extra_state = extra_state;
    game.set_extra_state = set_extra_state;
    game.save = host_save;
    game.use_save = use_host_save;
    // A window that waits for the player, but for the tests, where no one would close it (MP_NETPLAY_NO_MESSAGES).
    if (getenv("MP_NETPLAY_NO_MESSAGES") == nullptr) {
        game.show_message = [](const char* title, const char* text) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, title, text, nullptr);
        };
        // A party that ends goes back to Online Play, the lobby again when the host took everyone there, by starting
        // the program again (restart.cpp); the tests keep ending the program instead.
        game.back_to_menu = [](int, const char* text, const char* lobby) {
            mp_netplay::restart_to_menu(text != nullptr ? text : "", lobby);
        };
        // The host's question when a guest leaves, over the game, which waits meanwhile. asking tells a close of the
        // question (the guest came back) from the host's answer.
        game.ask_left = [](int player, const char* name) {
            static std::atomic<bool> asking{false};
            if (player < 0) {
                if (asking.exchange(false)) {
                    recompui::close_prompt();
                }
                return;
            }
            asking = true;
            std::string header = std::string(name) + " left the party";
            recompui::open_choice_prompt(header,
                "Everyone is waiting. If they join again (Join a Party, with your address), play goes on from the start "
                "of this scene. Or let the computer play for them (they can still join again later), or take "
                "everyone back to the lobby.",
                "Back to lobby", "Computer plays",
                []() { if (asking.exchange(false)) netplay::answer_left(netplay::LeftChoice::Lobby); },
                []() { if (asking.exchange(false)) netplay::answer_left(netplay::LeftChoice::Computer); },
                recompui::ButtonStyle::Primary, recompui::ButtonStyle::Secondary, false);
        };
        game.show_notice = [](const char* text) {
            if (text == nullptr || *text == '\0') {
                recompui::close_prompt();
            } else {
                recompui::open_notification("Waiting for the host", text);
            }
        };
    } else if (const char* choice = getenv("MP_NETPLAY_TEST_LEFT_CHOICE")) {
        // For the tests: the host's answer when a guest leaves (computer or lobby, given at once; wait, none), and the
        // program ends where it would go back to the menu, saying so.
        static bool lobby = strcmp(choice, "lobby") == 0;
        static bool wait = strcmp(choice, "wait") == 0; // no answer: the game waits for the player to join again
        game.ask_left = [](int player, const char*) {
            if (player >= 0 && !wait) {
                netplay::answer_left(lobby ? netplay::LeftChoice::Lobby : netplay::LeftChoice::Computer);
            }
        };
        game.back_to_menu = [](int code, const char* text, const char* to) {
            fprintf(stderr, "[netplay] back to the menu (%d, %s, %s)\n", code, text, to != nullptr ? to : "menu");
            fflush(stderr);
            std::_Exit(0);
        };
    }
    netplay::init(game, callbacks);
}

// The hook at the controller thread's read of the pads, at each VI: while netplay runs, samples this computer's pads
// for the next frame and returns 1, which skips the game's read into its ring.
extern "C" int mp_netplay_si_read(uint8_t* rdram) {
    return netplay::sample_pads() ? 1 : 0;
}

// The sound driver's thread makes the next stretch of sound at each retrace the VI handler sends it, and as it does it
// moves the music's and the sounds' state on: what is playing, fading or done. The game's logic reads that state back
// (omMain's wait for the music and the sounds to stop before it changes scenes; objmain's reading of the music's state
// into its own flags), so the frame it sees a change on is the frame the thread got to it in real time. During a
// session the thread gets its retraces from netplay instead, two at the start of each frame, and the frame starts once
// it has made both: the sound is made as fast as the game runs, and what the logic reads of it is the same frame for
// frame on every computer.
//
// One thing the logic reads would come too early so: the music player, which the thread starts a tune on by giving it
// its bank and its sequence and marking it playing, and which takes the bank a retrace later, as the library takes
// events. On a console the next retrace comes as the frame's logic runs, before a minigame that reads the tune's
// channels (Mario Party's Mario Bandstand) gets to them; with both of the frame's retraces before the logic, it reads a
// player marked playing with no bank (a null pointer) or the last tune's. So a frame whose retraces start a tune has
// more, up to four, until the player has its bank (one, as the library goes), before its logic, and the frames after
// it have that many fewer: two a frame still, over a few frames.
namespace {
    int audio_borrowed = 0;    // retraces frames have taken early from the frames after them
    uint32_t tune_bank = 0;    // the bank of a tune the thread started in this frame's retraces
    uint32_t tune_player = 0;  // and the ALSeqPlayer it gave it to

    // While the frame waits for the thread, the queue the thread answers on: in the main thread's stack, below where
    // the frame's pad read starts (its hook runs before the function's own frame is made), which nothing uses then.
    // The wait is the runtime's osRecvMesg, so the runtime runs the sound driver's thread meanwhile, as it runs only
    // one of the game's threads at a time.
    std::atomic<uint32_t> audio_reply{ 0 };
    bool audio_answer = false; // the sound driver's thread took a retrace netplay sent, to answer when it is done

    bool audio_registered(const uint8_t* rdram) {
        if (spec.client_list == 0 || spec.audio_queue == 0) {
            return false;
        }
        uint32_t node = read_word(rdram, spec.client_list);
        for (int n = 0; n < 64 && node != 0 && in_rdram(node, 12); n++) {
            if (read_word(rdram, node + 4) == spec.audio_queue) {
                return true;
            }
            node = read_word(rdram, node);
        }
        return false;
    }

    void step_audio(uint8_t* rdram, recomp_context* ctx) {
        if (!audio_registered(rdram)) {
            return;
        }
        uint32_t queue = (uint32_t(ctx->r29) - 0x40) & ~7u;
        osCreateMesgQueue(rdram, (int32_t)queue, (int32_t)(queue + 0x18), 1);
        audio_reply = queue;
        auto retrace = [&]() {
            osSendMesg(rdram, (int32_t)spec.audio_queue, 1, OS_MESG_NOBLOCK);
            osRecvMesg(rdram, (int32_t)queue, NULLPTR, OS_MESG_BLOCK);
        };
        int owed = std::min(audio_borrowed, audio_vis);
        audio_borrowed -= owed;
        for (int i = owed; i < audio_vis; i++) {
            retrace();
        }
        for (int extra = 0; extra < 4 && tune_bank != 0; extra++) {
            uint32_t player = tune_player;
            if (!in_rdram(player, 0x24) || read_word(rdram, player + 0x20) == tune_bank) {
                break;
            }
            retrace();
            audio_borrowed++;
        }
        tune_bank = 0;
        tune_player = 0;
        audio_reply = 0;
    }
}

// The hook in the sound driver's start of a tune, as it gives a music player (an ALSeqPlayer, its bank at +0x20 once it
// has taken it) its bank (alSeqpSetBank's arguments).
extern "C" void mp_netplay_tune_bank(gpr player, gpr bank) {
    if (netplay::active()) {
        tune_player = uint32_t(player);
        tune_bank = uint32_t(bank);
    }
}

// The hook before the scheduler's sound thread waits for a VI: during a session, it waits for a sound task instead
// (the scheduler's queue of them, spec.task_queue), so the task runs as soon as the driver sends it, not at the next VI:
// netplay steps the driver several times at a frame's start and each step waits for its task, which would otherwise
// cost a VI each. Returns whether it took one, with the task in the thread's stack at spec.task_slot and v0 0, as the
// thread's own NOBLOCK take leaves them.
extern "C" int mp_netplay_audio_direct(uint8_t* rdram, recomp_context* ctx) {
    if (!netplay::active() || spec.task_queue == 0) {
        return 0;
    }
    osRecvMesg(rdram, (int32_t)spec.task_queue, (int32_t)(uint32_t(ctx->r29) + spec.task_slot), OS_MESG_BLOCK);
    ctx->r2 = 0;
    return 1;
}

// The hooks in the sound driver's thread: once it has a message, and as it comes back to wait for the next. During a
// session, a retrace it took is one netplay sent, and it answers once it has made its sound.
extern "C" void mp_netplay_audio_got(uint8_t* rdram, gpr message) {
    audio_answer = netplay::active() && uint32_t(message) == 1;
}

extern "C" void mp_netplay_audio_wait(uint8_t* rdram) {
    if (audio_answer) {
        audio_answer = false;
        uint32_t queue = audio_reply;
        if (queue != 0) {
            osSendMesg(rdram, (int32_t)queue, 0, OS_MESG_NOBLOCK);
        }
    }
}

// The hook after the sound driver's thread asks how much sound is still queued to play, from which it works out how
// many samples to make next. A computer's queue empties as its sound card plays it, in real time; during a session the
// answer is one of spec.ai_lengths (or the game's spec.ai_length_for) by the sound driver's count of retraces, which
// makes the samples a retrace averages at 32 kHz and 60 retraces a second.
extern "C" gpr mp_netplay_ai_length(uint8_t* rdram, gpr length) {
    if (!netplay::active() || spec.audio_retraces == 0) {
        return length;
    }
    uint32_t retraces = read_word(rdram, spec.audio_retraces);
    if (spec.ai_length_for != nullptr) {
        return (int32_t)spec.ai_length_for(retraces);
    }
    return (int32_t)spec.ai_lengths[retraces % 3];
}

// A board's background is loaded a piece at a time by two threads of its own: the board sends a piece to the first,
// which reads it from the ROM, the second decompresses it into its place, and the board takes the finished ones each
// frame without waiting. How many are finished by a frame, and how far into RDRAM the one being decompressed has got,
// is how long those threads ran meanwhile. During a session the send waits for each piece it sends to be finished: it
// takes the finished pieces already waiting off the queue, waits for its own, and puts them all back in order, so the
// board finds them as it would have.
namespace {
    uint32_t loader_sending = 0;
}

// The hooks in the board's send of a piece to its loader: as it sends it, and once it has, with the queue the loader
// puts finished pieces on.
extern "C" void mp_netplay_loader_send(gpr piece) {
    loader_sending = netplay::active() ? uint32_t(piece) : 0;
}

extern "C" void mp_netplay_loader_sent(uint8_t* rdram, recomp_context* ctx, gpr done_queue) {
    uint32_t piece = loader_sending;
    loader_sending = 0;
    if (piece == 0 || ctx->r2 != 0) {
        return;
    }
    uint32_t slot = (uint32_t(ctx->r29) - 0x10) & ~3u;
    int32_t waiting = MEM_W(8, done_queue);
    std::vector<int32_t> before;
    for (int32_t i = 0; i < waiting; i++) {
        osRecvMesg(rdram, done_queue, (int32_t)slot, OS_MESG_NOBLOCK);
        before.push_back(MEM_W(0, (int32_t)slot));
    }
    osRecvMesg(rdram, done_queue, (int32_t)slot, OS_MESG_BLOCK);
    int32_t done = MEM_W(0, (int32_t)slot);
    for (int32_t m : before) {
        osSendMesg(rdram, done_queue, m, OS_MESG_NOBLOCK);
    }
    osSendMesg(rdram, done_queue, done, OS_MESG_NOBLOCK);
    if (uint32_t(done) != piece) {
        fprintf(stderr, "[netplay] the background loader finished %08X while %08X was awaited\n", uint32_t(done), piece);
    }
}

// The hook in the VI handler's send to each of its clients: during a session, 1 to leave out the retrace to the sound
// driver's thread, which netplay sends instead.
extern "C" int mp_netplay_vi_client(uint8_t* rdram, gpr queue, gpr message) {
    return netplay::active() && spec.audio_queue != 0 && uint32_t(queue) == spec.audio_queue && uint32_t(message) == 1;
}

static int prc_survey_left = 0;

// A snapshot of the game (core/netplay_core.h's Game): safe at a frame where no process has run but those the game
// keeps for good (spec.kept_processes, each a loop that sleeps a frame at a time, the same on every copy), as for a few
// frames as each scene starts: every other process's state is all in RDRAM then. And only once every one of those has
// started: one the game starts after boot (Mario Party 2's message windows') is in a save, waiting in its loop, which a
// copy that takes the save up early (one joining, or resuming a party) would start afresh, a frame behind the others. What the game keeps outside RDRAM that
// its play reads: the overlays loaded (which code the runtime runs at an address), the EEPROM, and the sound's retraces
// owed.
static bool is_kept_process(uint32_t func) {
    return std::find(spec.kept_processes.begin(), spec.kept_processes.end(), func) != spec.kept_processes.end();
}

static bool can_snapshot(const uint8_t* rdram) {
    if (spec.process_top == 0) {
        return false;
    }
    std::vector<uint32_t> started = mp_prc_started();
    size_t kept_running = 0;
    int alive = 0;
    for (uint32_t p = read_word(rdram, spec.process_top); p != 0 && alive < 256; p = read_word(rdram, p)) {
        alive++;
        bool ran = std::find(started.begin(), started.end(), p) != started.end();
        if (!is_kept_process(read_word(rdram, p + spec.process_func))) {
            if (ran) {
                return false;
            }
        } else if (ran) {
            kept_running++;
        }
    }
    return kept_running >= spec.kept_processes.size() && loader_sending == 0;
}

// Before a resync takes up a party save in the middle of play: ends the thread of every process that has started but
// the ones the game keeps (whose loops stand where the save's do), so that the save's processes, none of which had
// started, start afresh from RDRAM at their next resume (process_threads.cpp's mp_prc_end).
// The game's own threads that live through a scene (spec.threads: a board's background loader's two), each idle in an
// osRecvMesg on its queue, which lists it as waiting (blocked_on_recv). A save has them or not as its scene did, and a
// copy taking it up has them or not as its own scene does: a resync from a minigame's results back to the save made as
// they began, with the board's loader running again since, lost the threads from their queues (the save's list no one
// waiting) and the board never came back: a black screen for good. So a take-up ends this copy's threads first
// (before_take_up, in the middle of play) and starts them afresh where the save has them waiting (after_take_up, every
// take-up), on the same function and stack as the game, where they wait at once on the save's queues.
namespace {
    // Whether the thread is there: its overlay loaded, if it is in one.
    bool thread_present(const mp_netplay::SpecThread& t) {
        if (t.overlay_rom == 0) {
            return true;
        }
        std::vector<uint32_t> loaded = mp_overlays_loaded();
        for (size_t i = 0; i + 2 < loaded.size(); i += 3) {
            if (loaded[i + 1] == t.overlay_rom) {
                return true;
            }
        }
        return false;
    }

    bool has_context(const uint8_t* rdram, uint32_t thread) {
        uint64_t context;
        memcpy(&context, rdram + (thread - 0x80000000u) + 0x20, sizeof(context));
        return context != 0;
    }
}

// Before any take-up: the frames the game has handed the swap chain's thread are drawn first. Each is a message
// pointing into the graphics' ring of messages, which the snapshot replaces (spec.unhashed), and the thread, its queue
// and the frame count it keeps are this copy's (spec.excluded): taken up with frames in flight, the thread went on to
// draw the display list the snapshot had in that place of the ring, half another frame's, and RT64 never finished it
// (Mario Party 3, one copy in three after a player joined again). The main thread waits on a timer of the runtime's
// meanwhile, so the runtime runs the swap chain's thread, as it runs one of the game's threads at a time; the queue and
// the timer are in the main thread's stack, below the sound's (step_audio), which nothing uses then. The system threads
// move on as it waits, so a resync settles before it copies the RDRAM that stays this copy's (netplay_core.cpp's
// tick): copied first, their OSThreads and queues went back to before the wait while the threads themselves had moved
// on, and the graphics' scheduler never woke again.
namespace {
    uint32_t frame_sp = 0; // the main thread's stack at the frame's pad read
}

static void settle(uint8_t* rdram) {
    if (spec.gfx_in_flight == 0 || frame_sp == 0) {
        return;
    }
    uint32_t queue = (frame_sp - 0x80) & ~7u;
    uint32_t timer = queue + 0x20;
    osCreateMesgQueue(rdram, (int32_t)queue, (int32_t)(queue + 0x18), 1);
    constexpr OSTime TWO_MS = 46875000 / 500; // the count's 46.875 MHz
    int idle_waits = 0;
    for (int i = 0; i < 500; i++) {
        if (MEM_H(0, (int32_t)spec.gfx_in_flight) <= 0) {
            if (++idle_waits > 1) {
                return; // a wait more after the last frame is drawn: the thread has done with its message
            }
        }
        osSetTimer(rdram, (int32_t)timer, TWO_MS, 0, (int32_t)queue, 0);
        osRecvMesg(rdram, (int32_t)queue, NULLPTR, OS_MESG_BLOCK);
    }
    fprintf(stderr, "[netplay] the frames being drawn didn't finish before a take-up\n");
}

static void before_take_up(uint8_t* rdram) {
    for (uint32_t key : mp_prc_started()) {
        if (!is_kept_process(read_word(rdram, key + spec.process_func))) {
            mp_prc_end(key);
        }
    }
    for (const mp_netplay::SpecThread& t : spec.threads) {
        if (thread_present(t) && has_context(rdram, t.thread)) {
            osDestroyThread(rdram, (int32_t)t.thread);
        }
    }
}

static void after_take_up(uint8_t* rdram) {
    for (const mp_netplay::SpecThread& t : spec.threads) {
        if (!thread_present(t)) {
            continue;
        }
        uint8_t* context = rdram + (t.thread - 0x80000000u) + 0x20;
        if (read_word(rdram, t.queue) != t.thread) {
            // Not waiting in the save: none of this copy's own, nor the save's (another computer's pointer).
            if (has_context(rdram, t.thread)) {
                fprintf(stderr, "[netplay] the save's thread %X wasn't waiting for its queue\n", t.id);
            }
            memset(context, 0, 8);
            continue;
        }
        memset(context, 0, 8);
        memset(rdram + (t.queue - 0x80000000u), 0, 4); // blocked_on_recv: the thread puts itself back
        osCreateThread(rdram, (int32_t)t.thread, (OSId)t.id, (int32_t)t.entry, 0, (int32_t)t.stack, (OSPri)t.priority);
        osStartThread(rdram, (int32_t)t.thread);
        if (t.priority_var != 0) {
            osSetThreadPri(rdram, (int32_t)t.thread, (OSPri)read_word(rdram, t.priority_var));
        }
        fprintf(stderr, "[netplay] the game's thread %X started again, as the save has it\n", t.id);
    }
}

static std::vector<uint8_t> extra_state() {
    std::vector<uint8_t> out;
    auto put = [&](uint32_t v) {
        for (int i = 0; i < 4; i++) out.push_back(uint8_t(v >> (8 * i)));
    };
    std::vector<uint32_t> overlays = mp_overlays_loaded();
    put(uint32_t(overlays.size()));
    for (uint32_t v : overlays) put(v);
    std::vector<uint8_t> eeprom(spec.save_size);
    std::vector<uint8_t> swapped(spec.save_size);
    save_read(swapped.data(), (PTR(void))0x80000000, 0, uint32_t(spec.save_size)); // MEM_B's byte order: i ^ 3
    for (size_t i = 0; i < spec.save_size; i++) eeprom[i] = swapped[i ^ 3];
    put(uint32_t(eeprom.size()));
    out.insert(out.end(), eeprom.begin(), eeprom.end());
    put(uint32_t(audio_borrowed));
    put(uint32_t(audio_vis));
    if (spec.put_state != nullptr) {
        spec.put_state(out);
    }
    return out;
}

static void set_extra_state(const std::vector<uint8_t>& in) {
    size_t at = 0;
    auto take = [&]() {
        uint32_t v = 0;
        for (int i = 0; i < 4 && at < in.size(); i++) v |= uint32_t(in[at++]) << (8 * i);
        return v;
    };
    std::vector<uint32_t> overlays(take());
    for (uint32_t& v : overlays) v = take();
    mp_overlays_reload(overlays);
    uint32_t eeprom_size = take();
    if (eeprom_size == spec.save_size && at + eeprom_size <= in.size()) {
        save_write_ptr(in.data() + at, 0, eeprom_size);
        at += eeprom_size;
    }
    audio_borrowed = int(take());
    audio_vis = std::clamp(int(take()), 2, 4);
    if (spec.take_state != nullptr) {
        spec.take_state(in, at);
    }
}

// MP_NETPLAY_PRC_SURVEY: for the first frames of each scene, the processes alive, and which of them have started
// (their state is on a native stack, not only in RDRAM), past the ones the game keeps for good.
static void prc_survey(uint8_t* rdram) {
    static const bool on = getenv("MP_NETPLAY_PRC_SURVEY") != nullptr;
    if (!on || prc_survey_left <= 0 || spec.process_top == 0) {
        return;
    }
    prc_survey_left--;
    std::vector<uint32_t> started = mp_prc_started();
    std::string line;
    int alive = 0, ran = 0;
    for (uint32_t p = read_word(rdram, spec.process_top); p != 0 && alive < 64; p = read_word(rdram, p)) {
        uint32_t func = read_word(rdram, p + spec.process_func);
        alive++;
        bool has = std::find(started.begin(), started.end(), p) != started.end();
        if (has && !is_kept_process(func)) {
            ran++;
            char item[24];
            snprintf(item, sizeof(item), " %08X", func);
            line += item;
        }
    }
    fprintf(stderr, "[netplay] frame %" PRIu64 ": %d processes, %d started past the %zu kept:%s\n", netplay::frame(),
            alive, ran, spec.kept_processes.size(), line.c_str());
}

// Sets or clears the computer flag of the players whose controller's port is in ports.
static void set_computer(uint8_t* rdram, uint8_t ports, bool computer) {
    if (spec.players == 0 || ports == 0) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        gpr player = (int32_t)(spec.players + spec.player_size * i);
        uint8_t port = MEM_BU(spec.player_port, player);
        if (port < 4 && (ports & (1u << port)) != 0) {
            uint16_t bit = uint16_t(1u << spec.player_cpu_bit);
            if (spec.player_flags_bytes == 1) {
                uint8_t flags = MEM_BU(spec.player_flags, player);
                MEM_BU(spec.player_flags, player) = uint8_t(computer ? (flags | bit) : (flags & ~bit));
            } else {
                uint16_t flags = MEM_HU(spec.player_flags, player);
                MEM_HU(spec.player_flags, player) = uint16_t(computer ? (flags | bit) : (flags & ~bit));
            }
        }
    }
}

// A player who rejoined (netplay::Game's give_back), once the copies have taken up the save they rejoin at: human again.
static void give_back(uint8_t* rdram, uint8_t ports) {
    set_computer(rdram, ports, false);
}

// While a frame waits for the others (netplay::Game's hold_screen): RT64 presents only when the screen changes, so with
// the game waiting it would show nothing new, and the menus drawn at each present (a question for the host, a notice)
// would neither show nor take input. The VI's divot bit, which RT64 doesn't draw by and the games never set
// (osViSetSpecialFeatures), changes at each call instead, so each VI presents the last picture again; it is set back
// on, as the game's VI mode has it, once the frame comes. Nothing of the game's own state changes.
extern "C" void osViSetSpecialFeatures(uint32_t func);
static void hold_screen(bool waiting) {
    constexpr uint32_t DIVOT_ON = 0x0010, DIVOT_OFF = 0x0020;
    static bool off = false;
    if (waiting) {
        static auto last = std::chrono::steady_clock::time_point{};
        auto now = std::chrono::steady_clock::now();
        if (now - last < std::chrono::milliseconds(15)) {
            return;
        }
        last = now;
        off = !off;
        osViSetSpecialFeatures(off ? DIVOT_OFF : DIVOT_ON);
    } else if (off) {
        off = false;
        osViSetSpecialFeatures(DIVOT_ON);
    }
}

// The players whose controller's player has left the session: each is made a computer player (the flag the boards and
// minigames read as it is), every frame so that a new party's setup doesn't make them human again. The frame's left
// mask is the same on every copy, so is this.
static void take_over_left(uint8_t* rdram, uint8_t left) {
    set_computer(rdram, left, true);
}

// The hook at the frame's drain of the pad ring, once a frame on the main thread: while netplay runs, steps the sound
// driver, hands RDRAM to netplay and fills the game's ring with the frame's inputs, which the game's own drain then
// reads.
extern "C" void mp_netplay_pad_frame(uint8_t* rdram, recomp_context* ctx) {
    if (!have_spec || !netplay::active()) {
        return;
    }

    frame_sp = uint32_t(ctx->r29);
    using Ms = std::chrono::duration<double, std::milli>;
    auto audio_start = std::chrono::steady_clock::now();
    step_audio(rdram, ctx);
    window_audio_ms += Ms(std::chrono::steady_clock::now() - audio_start).count();
    prc_survey(rdram);

    // Each scene the session plays, as the overlay manager last went to it (a board, a minigame, a menu, by the
    // decomp's overlay numbers), so a log shows what a recording covered.
    if (spec.overlay_now != 0) {
        static int32_t overlay = -1;
        if (MEM_W(0, (int32_t)spec.overlay_now) != overlay) {
            overlay = MEM_W(0, (int32_t)spec.overlay_now);
            fprintf(stderr, "[netplay] frame %" PRIu64 ": overlay 0x%02X\n", netplay::frame(), uint32_t(overlay));
            prc_survey_left = 20;
        }
    }

    if (spec.before_frame != nullptr) {
        spec.before_frame(rdram);
    }

    auto advance_start = std::chrono::steady_clock::now();
    netplay::Frame fr = netplay::advance(rdram);
    window_advance_ms += Ms(std::chrono::steady_clock::now() - advance_start).count();
    fill_ring(rdram, fr);
    audio_vis = std::clamp(int(fr.vis), 2, 4);
    take_over_left(rdram, fr.left);

    // The clocks the frame's logic reads, by the frame.
    game_vis = uint32_t(2 * netplay::frame());
    if (spec.vi_count != 0) {
        MEM_W(0, (int32_t)spec.vi_count) = int32_t(game_vis.load());
    }
    if (spec.frames_drawn != 0) {
        MEM_W(0, (int32_t)spec.frames_drawn) = int32_t(netplay::frame());
    }
}

// The hook in the VI handler between its load of the VI count and its store of it plus one: counts the VI, and during
// a session hands back the game's count less one, so that the count the game reads stays the frame's.
extern "C" gpr mp_netplay_vi_tick(uint8_t* rdram, gpr loaded) {
    real_vis++;
    if (!netplay::active()) {
        return loaded;
    }
    return (int32_t)(game_vis.load() - 1);
}

// The hooks after the main loop's and the swap chain's loads of the VI count, which wait on it for two VIs: during a
// session, the VIs that really passed.
extern "C" gpr mp_netplay_real_vi(uint8_t* rdram, gpr loaded) {
    if (!netplay::active()) {
        return loaded;
    }
    return (int32_t)real_vis.load();
}

// The hook in RequestSIFunction's wait for the SI manager (siman.c), when its first look found no answer: during a
// session, 1, to have it wait for the answer there and then. The game sleeps the process a frame at a time until the
// answer comes, as many frames as the SI manager's thread took in real time, which no two computers share.
extern "C" int mp_netplay_si_wait(void) {
    return netplay::active();
}

// The hooks after the osGetCount call in each copy of frandom: during a session, a count from the frame.
extern "C" gpr mp_netplay_count(uint8_t* rdram, gpr loaded) {
    if (!netplay::active()) {
        return loaded;
    }
    return (int32_t)uint32_t(netplay::frame() * COUNTS_PER_FRAME);
}
