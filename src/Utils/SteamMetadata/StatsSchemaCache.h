#ifndef STATSSCHEMACACHE_H
#define STATSSCHEMACACHE_H

#include "Steam/Types.h"

#include <cstdint>
#include <string>
#include <unordered_map>

namespace StatsSchemaCache
{
    // Total achievement count of a stats app (the achievement bits count in the schema).
    // Data source: <Steam>/appcache/stats/UserGameStatsSchema_<appid>.bin, the achievement schema
    // the Steam client itself caches; it exists once the game has been loaded.
    //
    // true means a definite achievement total was obtained (including 0: the game has no
    // achievements); false means there is no local schema or parsing failed, and the caller should
    // skip injection.
    //
    // Only successful parses are cached; a missing file is not cached, because the schema may only
    // land on disk after the game runs for the first time and the next query must retry the file.
    bool GetAchievementTotal(AppId_t appId, uint32_t& total);

    // ── Real achievement unlock state ────────────────────────────────────────
    //
    // Data sources (both keyed by the schema internal_name):
    //   1. UserGameStatsSchema_<appid>.bin     achievement definitions: a stat node name is the
    //      stat index in the local store; a bits child node name is the bit index; the bits child's
    //      name field is the achievement internal_name.
    //   2. UserGameStats_<steamid3>_<appid>.bin the real in-game unlock record:
    //      cache → <stat index> → { data/pendingbits (unlock bitmap, bit N = the N-th achievement),
    //      AchievementTimes{ <bit index> = unlock timestamp } }.
    //
    // Both files are cached by mtime, so a new unlock shows up immediately.
    struct RealUnlock
    {
        bool     unlocked = false;
        uint32_t unlock_time = 0;   // unix seconds; 0 when locked
    };

    // steamId3 = the low 32 bits of the 64-bit steamid; pass 0 to scan every
    // UserGameStats_*_<appid>.bin for that appid and take the newest mtime (the active account's
    // save is always refreshed on unlock).
    //
    // true means a definite unlock-state map was obtained (possibly empty = nothing unlocked);
    // false means there is no local schema/save or parsing failed, and the caller should fall back
    // to the previous behaviour.
    bool GetRealUnlockState(AppId_t appId, uint32_t steamId3,
                            std::unordered_map<std::string, RealUnlock>& out);
}

#endif // STATSSCHEMACACHE_H
