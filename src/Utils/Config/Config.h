#pragma once

#include "Utils/SteamMetadata/MetadataSources.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Config {

    enum class LogLevel { Trace, Debug, Info, Warn, Error };

    struct ManifestTimeouts {
        uint32_t resolve = 5000;
        uint32_t connect = 5000;
        uint32_t send    = 10000;
        uint32_t recv    = 10000;
    };

    struct InjectionSettings {
        bool enabled = false;
        std::string libraryX86;
        std::string libraryX64;
    };

    struct CloudSettings {
        bool enabled = false;
        std::string library;
    };

    struct LoadResult {
        bool applied = false;
        bool luaPathsChanged = false;
    };

    // Experimental switch for playing Family-shared games concurrently. When on, the listed
    // AppIds are removed from the outgoing report so the server thinks these games are not being
    // played, does not create the conflicting sharing lease, and the occupancy notices and
    // stop-playing orders it pushes are ignored as well.
    // Only AppIds listed by hand are accepted, nothing is auto-selected; changes apply
    // immediately, no restart needed.
    struct FamilyShareSettings {
        bool enabled = false;
        std::vector<uint32_t> appIds;
    };

    LoadResult Load(const std::string& configPath);

    ManifestTimeouts GetManifestTimeouts();
    LogLevel GetLogLevel();
    std::string GetLogDir();
    // Directory that holds opensteamtool.toml and everything the tool writes.
    std::string GetDataDir();
    std::vector<std::string> GetLuaPaths();
    std::string GetRemoteUrlTemplate();
    // [remote] sources — ordered list for `channel` ("pattern"/"ipc"), with the
    // per-channel override applied; empty means the built-in chain.
    std::vector<MetadataSources::Source> GetRemoteSources(std::string_view channel);
    bool GetRemoteAutoDerive();
    std::string GetRemoteOrder();
    InjectionSettings GetInjectionSettings();
    CloudSettings GetCloudSettings();
    bool GetStatsEnableApi();
    std::string GetStatsApiUrl();

    // [presence] — friend broadcast mode: "spacewar" (default) or "none".
    // Anything other than "none" keeps the current broadcast behavior.
    bool GetPresenceBroadcastEnabled();
    FamilyShareSettings GetFamilyShareSettings();
    // Fetch the switch alone: the packet path asks this first, so nothing is copied while it is off.
    bool GetFamilyShareEnabled();

    // [manifest] — provider selection lives in ManifestClient (table-driven).
    inline uint32_t manifestTimeoutResolve = 5000;
    inline uint32_t manifestTimeoutConnect = 5000;
    inline uint32_t manifestTimeoutSend    = 10000;
    inline uint32_t manifestTimeoutRecv    = 10000;
    // Ordered-failover switch: when off, only the preferred source is queried.
    inline bool manifestFailover = true;

    // [log]
    inline LogLevel logLevel = LogLevel::Debug;

    // derived from configPath: <steam>/opensteamtool/
    inline std::string logDir;
    // Root that holds opensteamtool.toml and everything the tool writes (Steam or portable folder).
    inline std::string dataDir;

    // [lua]
    inline std::vector<std::string> luaPaths;

    // [remote]
    inline std::string remoteUrlTemplate;
    // Default: gh-proxy mirror first, GitHub direct connection as fallback; set "github-first" to swap the order;
    // the legacy value "jsdelivr-first" is still accepted and means gh-proxy-first
    inline std::string remoteOrder = "gh-proxy-first";
    // Ordered metadata sources, replacing the built-in chain. Each entry is a
    // repo spec ({ repo = "owner/name", via = ["gh-proxy", "gh-raw"] }) or a URL
    // template with {channel}/{component}/{sha256}; there are no repo shorthands.
    inline std::vector<MetadataSources::Source> remoteSources;
    // Per-channel overrides ([remote.pattern] / [remote.ipc]); empty inherits remoteSources.
    inline std::vector<MetadataSources::Source> remotePatternSources;
    inline std::vector<MetadataSources::Source> remoteIpcSources;
    // Derive patterns/IPC metadata locally when nothing is published for the installed build.
    inline bool remoteAutoDerive = true;

    // [stats]
    inline bool statsEnableApi = true;
    // Endpoint used for the stats SteamID lookup; must contain {appid}.
    inline std::string statsApiUrl = "https://stats.luastools.xyz/{appid}";

    // [presence] — "spacewar" shows the real game name to friends (default),
    // "none" skips the name broadcast patches.
    inline std::string presenceDisplay = "spacewar";

    // [family_share] — experimental switch, off by default. Only affects hand-listed AppIds.
    inline bool familyShareEnabled = false;
    inline std::vector<uint32_t> familyShareAppIds;

    // [inject] - optional library injection into game processes.
    inline bool injectEnabled = false;
    inline std::string injectLibraryX86;
    inline std::string injectLibraryX64;

    // [cloud] - optional Steam Cloud save redirection via CloudRedirect.
    inline bool cloudEnabled = false;
    inline std::string cloudLibrary;

}
