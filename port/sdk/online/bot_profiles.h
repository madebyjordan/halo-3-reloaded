// port/sdk/online/bot_profiles.h: the bots' own statistics (EXP, highest skill, games played, playlist skill), kept
// by the Live server under each bot profile's own xuid just as a player's are (server/server.js, "Halo 3 Online's
// bots"). The host asks for the numbers of the bots in its lobby in the background (bot_profiles.c) and puts them on
// each bot (mp_bots_profiles.inl), so a bot shows its own rank instead of the host's.
#ifndef PORT_ONLINE_BOT_PROFILES_H
#define PORT_ONLINE_BOT_PROFILES_H

#include "../runtime/port_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Shared by the Linux host runtime (System V: long is 8 bytes) and the game-side bots (MS ABI: long is 4), so every
// field is an int: one layout on both sides.
typedef struct port_bot_stats {
    int global_valid; // the server has this bot's numbers (0: a bot that has not played yet, or not heard back yet)
    int experience_base, experience_penalty, highest_skill;
    int ranked_played, ranked_completed, ranked_won;
    int unranked_played, unranked_completed, unranked_won;
    int custom_completed, custom_won;
    int first_played, last_played; // Unix seconds, 0 if not known
    int playlist_valid; // the server has this bot's numbers in the playlist asked about
    int playlist_skill, playlist_played, playlist_completed, playlist_won;
} port_bot_stats;
typedef char port_bot_stats_size[sizeof(port_bot_stats) == 19 * 4 ? 1 : -1];

// Asks the server (on the Live worker, never waiting) for these bots' numbers, those in the playlist whose skill is
// kept in the Live view playlist_view (0: none, a Custom Games lobby), and their TrueSkill rating in that playlist, kept
// in rating_view (0xFFFF00xx ranked, 0xFFFE00xx social; 0: none). Bots asked about lately are not asked again.
// Nothing happens when this machine is not signed in to Live.
PORT_MS_ABI void port_bot_profiles_request(const unsigned long long *xuids, unsigned int count, unsigned int playlist_view,
    unsigned int rating_view);

// What is known of one bot: 1 and *out filled in (each part's *_valid says whether it is the server's), or 0 when the
// bot has never been asked about.
PORT_MS_ABI int port_bot_profiles_get(unsigned long long xuid, unsigned int playlist_view, port_bot_stats *out);

// One bot's TrueSkill rating in the playlist rated in rating_view, as the server worked it out from the bot's matches:
// 1 with *mu and *sigma, or 0 when the server has none for it there (a new player's then, mu 3 and sigma 1).
PORT_MS_ABI int port_bot_profiles_get_rating(unsigned long long xuid, unsigned int rating_view, double *mu, double *sigma);

#ifdef __cplusplus
}
#endif

#endif // PORT_ONLINE_BOT_PROFILES_H
