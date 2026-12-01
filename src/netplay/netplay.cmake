# Netplay for a Mario Party game (netplay.h): include()d by the game's CMakeLists.txt after its target, then
#   mp_netplay_add(<target> <the game's GameSpec source>)
# builds the core, the engine's side and the Online Play screens into the target with the game's own source, which
# fills in its GameSpec and gets MP_BUILD_COMMIT, the build's commit, for the handshake. With MP_NETPLAY off, the
# game's source and off.cpp: the game's us.toml hooks answer as they do when no session runs, and nothing of netplay
# is built.

option(MP_NETPLAY "Build netplay (record, replay, lockstep sessions)" ON)
set(MP_NETPLAY_DIR ${CMAKE_CURRENT_LIST_DIR})

function(mp_netplay_add target game_source)
    # The game's own source is built either way: it hands its GameSpec to mp_netplay::init, which off.cpp ignores.
    target_sources(${target} PRIVATE ${game_source})
    if (NOT MP_NETPLAY)
        target_sources(${target} PRIVATE ${MP_NETPLAY_DIR}/off.cpp)
        return()
    endif()
    target_sources(${target} PRIVATE
        ${MP_NETPLAY_DIR}/core/netplay_core.cpp
        ${MP_NETPLAY_DIR}/core/session.cpp
        ${MP_NETPLAY_DIR}/core/udp.cpp
        ${MP_NETPLAY_DIR}/hudson.cpp
        ${MP_NETPLAY_DIR}/online_tab.cpp
        ${MP_NETPLAY_DIR}/online_screens.cpp
        ${MP_NETPLAY_DIR}/restart.cpp
    )
    # zstd, which RT64 builds, compresses the party save a resync sends a copy that hasn't it (core/session.cpp).
    target_link_libraries(${target} PRIVATE libzstd_static)
    set_source_files_properties(${MP_NETPLAY_DIR}/core/session.cpp PROPERTIES
        INCLUDE_DIRECTORIES ${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/zstd/lib)
    # The build's commit, for the session's handshake: two copies of different commits may play differently.
    execute_process(COMMAND git rev-parse --short=12 HEAD WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE MP_BUILD_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if (MP_BUILD_COMMIT)
        set_source_files_properties(${game_source} PROPERTIES
            COMPILE_DEFINITIONS "MP_BUILD_COMMIT=\"${MP_BUILD_COMMIT}\"")
    endif()
    # The sessions' sockets (core/udp.cpp).
    if (WIN32)
        target_link_libraries(${target} PRIVATE ws2_32)
    endif()
endfunction()
