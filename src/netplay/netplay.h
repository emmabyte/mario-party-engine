// Netplay for the Mario Party games: lockstep play online between copies of one game. Its core (core/), which knows no
// game, runs the sessions; hudson.cpp is what the three games share on top of it, the engine's side (its pad ring, its
// clocks, its sound thread, its heaps and processes), told where each game keeps those by the game's GameSpec. A game
// fills in a GameSpec (its src/netplay/), adds hudson.cpp's hooks to its us.toml at its own functions, and calls the
// functions below from its main. Built without netplay (netplay.cmake's MP_NETPLAY off), off.cpp stands in for all of
// it, and the hooks answer as they do when no session runs.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ultramodern/input.hpp"

namespace recomp::config {
    class Config;
}

namespace mp_netplay {
    // A stretch of RDRAM by its KSEG0 addresses, end excluded (core/netplay_core.h's netplay::Range).
    struct SpecRange {
        uint32_t start, end;
    };

    // A thread of the game's own that lives through a scene, idle in an osRecvMesg on its queue between pieces of work
    // (a board's background loader): a take-up in the middle of play ends this copy's and starts it again where the
    // snapshot has it waiting (hudson.cpp's before_take_up, after_take_up).
    struct SpecThread {
        uint32_t thread, id, entry, stack, queue, priority;
        uint32_t priority_var = 0; // a word the game keeps its priority in, which wins over priority; 0: none
        // The ROM address of the overlay the thread, its function and its queue are in, which has to be loaded for
        // them to be there (Mario Party 3 has a board's loader in two overlays); 0: the game's main code and data.
        uint32_t overlay_rom = 0;
    };

    // Where a game keeps what netplay reads and writes, by its symbols' addresses (its syms/). A field left 0 (or
    // empty) is something the game hasn't, and what needs it is skipped.
    struct GameSpec {
        // The game, as the runtime and the mods know it.
        const char* game_id = nullptr;          // the mods' game id, e.g. "marioparty"
        const char* save_file_name = nullptr;   // the runtime's save file, saves/<this>
        uint64_t rom_hash = 0;                  // the ROM's XXH3, as main.cpp's supported_games checks it
        size_t save_size = 0x200;               // the EEPROM's bytes

        // The pad ring the controller thread fills at each VI and a frame drains (each entry 4 OSContPads of 6
        // bytes): its entries, the count waiting (a half), the last entry read (a half), and the next to write
        // (a half, ring_write_offset bytes after the last read).
        uint32_t ring = 0;
        int ring_entries = 8;
        int entry_size = 0x18;
        uint32_t ring_count = 0;
        uint32_t ring_read = 0;
        int ring_write_offset = 2;
        // The samples a frame drains: two at 30 frames a second, the pads being read at each of 60 VIs.
        int samples = 2;

        // The clocks the logic reads: the VIs since boot, which the VI handler counts, and the frames drawn.
        uint32_t vi_count = 0;
        uint32_t frames_drawn = 0;

        // What the hash leaves out, the runtime's and the system threads' (excluded), which a take-up in the middle of
        // play keeps as this copy has it but for the sound's (below); and what it leaves out but a take-up doesn't
        // keep (unhashed).
        std::vector<SpecRange> excluded;
        std::vector<SpecRange> unhashed;
        // The sound's, of excluded, which a take-up takes from the snapshot all the same: the sound driver's data,
        // the audio heap, and the sound thread's stack and queues (sound_thread_area, an excluded range's start)
        // less its OSThread (sound_thread), which stays this copy's.
        uint32_t sound_driver = 0;
        uint32_t audio_heap = 0;
        uint32_t sound_thread_area = 0;
        uint32_t sound_thread = 0;

        // The heaps whose free blocks are zeroed before each hash (a ring of HeapNodes, 0x10 bytes: size, 0xA5 and
        // used, prev, next): each the address of the word that points at its first node.
        std::vector<uint32_t> heaps;

        // The process scheduler's list (processtop) and a Process's fields: the next process at 0, its heap, its
        // stack's base and its function.
        uint32_t process_top = 0;
        int process_heap = 0x18;
        int process_base_sp = 0x28;
        int process_func = 0x30;
        // The processes the game keeps for good, idle a frame at a time, by their functions: a snapshot can be taken
        // with these started, and only once each has, and a take-up leaves their threads as they are.
        std::vector<uint32_t> kept_processes;

        // The display lists the logic writes each frame, which it only draws: their count (a byte), the commands in
        // each (a half, of 8 bytes), and the list of their addresses.
        uint32_t dl_count = 0;
        uint32_t dl_size = 0;
        uint32_t dl_list = 0;

        // The frames handed to the swap chain's thread and not yet drawn (gSwapChainMesgTotal, a half), which a take-up
        // waits to come to 0: each is a message pointing into the graphics' ring of messages, which the snapshot
        // replaces, so the thread would draw a display list the snapshot has there in place of its own. 0: no wait.
        uint32_t gfx_in_flight = 0;

        // The scene, as the overlay manager last went to it, for the log.
        uint32_t overlay_now = 0;

        // The players: each's controller port (the byte at player_port) and flags (player_flags_bytes, a half or a
        // byte, at player_flags, bit player_cpu_bit making it a computer player), player_size bytes apart from players.
        uint32_t players = 0;
        int player_size = 0x30;
        int player_port = 3;
        int player_flags = 6;
        int player_flags_bytes = 2;
        int player_cpu_bit = 0;

        // The sound driver's thread, which netplay hands its retraces: its queue (as the VI handler's clients list
        // names it, at client_list), the scheduler's queue of sound tasks, and the driver's count of retraces, by which
        // it sizes its samples.
        uint32_t audio_queue = 0;
        uint32_t client_list = 0;
        uint32_t task_queue = 0;
        int task_slot = 0x3C;      // where in the scheduler's sound thread's stack it takes a task
        uint32_t audio_retraces = 0;
        // The samples the driver makes each retrace, for its question of how much sound is queued (ai_length): the
        // lengths it is answered with in turn, by its count of retraces modulo three, in bytes.
        uint32_t ai_lengths[3] = { 0x400, 0x440, 0x440 };
        // Or the game's own answer by the count of retraces, where three lengths in turn can't make its average
        // (Mario Party 3's driver picks between two sizes by how much is queued). Optional; wins over ai_lengths.
        uint32_t (*ai_length_for)(uint32_t retraces) = nullptr;

        // A board's background loader's threads (its queue of finished pieces is the hooks', mp_netplay_loader_sent).
        std::vector<SpecThread> threads;

        // The game's own, beside what hudson.cpp does once a frame before netplay's (a test's), and what it keeps in a
        // snapshot (appended to the snapshot's extra state, and given back what it wrote). Optional.
        void (*before_frame)(uint8_t* rdram) = nullptr;
        void (*put_state)(std::vector<uint8_t>& out) = nullptr;
        void (*take_state)(const std::vector<uint8_t>& in, size_t& at) = nullptr;
    };

    // Reads the session from the environment (core/netplay_core.cpp lists the variables) and keeps the input callbacks
    // the runtime is given. version is the build's, for the handshake; commit the build's commit, or empty.
    void init(const GameSpec& spec, const ultramodern::input::callbacks_t& callbacks, const std::string& version,
              const std::string& commit);

    // At the game's entry, before it reads its save: a session's handshake, and the host's save for a guest.
    void start();

    // online_tab.cpp: the Online tab in the settings (before recompui::config::finalize), which keeps the name, port
    // and address the Online Play screens use.
    void add_settings_tab();
    // Whether netplay is built in (MP_NETPLAY): the launcher shows Online Play only then.
    bool available();
    // online_screens.cpp: the launcher's Online Play screens (hosting or joining a party, and its lobby). can_start
    // says whether the game can start (a ROM is loaded; it tells the player if not), and start_game starts it, as the
    // launcher's Start Game does, once the lobby is ready. close_online goes back to the launcher.
    void set_online_config(recomp::config::Config* config);
    void open_online(std::function<bool()> can_start, std::function<void()> start_game);
    void close_online();
    // As the launcher opens after a party ended (the program starts again in its menu: back_to_menu): opens Online
    // Play saying why, and the lobby again when lobby is "host" or "join". returning() reads, once, what the
    // party left for it (empty reason and lobby: nothing).
    void online_returned(const std::string& reason, const std::string& lobby);
    bool returning(std::string& reason, std::string& lobby);
    // restart.cpp: starts the program again, in its launcher, which opens Online Play with reason (and the lobby
    // again when lobby is "host" or "join"). Doesn't return.
    [[noreturn]] void restart_to_menu(const std::string& reason, const char* lobby);

    // Whether an online session is running: the sound keeps a cushion then (a game's main.cpp).
    bool active();
    // Whether the game plays at a fixed picture shape (16:9): during a session, where each copy's window may differ
    // and what the patches work out from its shape (a board's camera, a stage's width) is game state that has to match.
    bool fixed_aspect();
    // The sound ran dry online (a game's main.cpp), for session.log's count of gaps.
    void note_sound_gap();
    // As the program closes: tells the other players' copies this one is leaving the session.
    void leave();
}

namespace netplay {
    // Whether a port has a controller during a replay or a session (core/netplay_core.h).
    bool connected_override(int port, bool* connected);
    void note_connected(int port, bool connected);
}
