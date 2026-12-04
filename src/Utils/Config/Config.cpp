#include "Config.h"
#include "Utils/Logging/Log.h"
#include "Utils/SteamMetadata/ManifestClient.h"
#include "Utils/SteamMetadata/MetadataSources.h"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <mutex>

namespace Config {
namespace {

    struct Snapshot {
        std::string manifestProvider = "20770407";
        bool manifestFailover = true;
        ManifestTimeouts manifestTimeouts;
        LogLevel logLevel = LogLevel::Debug;
        std::string logDir;
        std::string dataDir;
        std::vector<std::string> luaPaths;
        std::string remoteUrlTemplate;
        std::string remoteOrder = "gh-proxy-first";
        std::vector<MetadataSources::Source> remoteSources;
        std::vector<MetadataSources::Source> remotePatternSources;
        std::vector<MetadataSources::Source> remoteIpcSources;
        bool remoteAutoDerive = true;
        bool statsEnableApi = true;
        std::string statsApiUrl = "https://stats.luastools.xyz/{appid}";
        std::string presenceDisplay = "spacewar";
        FamilyShareSettings familyShare;
        InjectionSettings injection;
        CloudSettings cloud;
    };

    std::mutex g_mutex;
    bool g_loadedOnce = false;

    // [remote] sources entries are strings (built-in name or URL template) or
    // tables ({ repo = "owner/name", via = [...] }). Both forms land in the same
    // ordered list; validation happens when the chain is resolved.
    static void AppendRemoteSources(const toml::array& entries,
                                    std::vector<MetadataSources::Source>& out) {
        for (auto&& node : entries) {
            if (auto text = node.value<std::string>()) {
                if (text->empty()) continue;
                if (MetadataSources::HasPlaceholders(*text)) {
                    out.push_back(MetadataSources::MakeTemplate(*text));
                } else {
                    MetadataSources::Source source;
                    source.kind = MetadataSources::Source::Kind::Name;
                    source.value = *text;
                    out.push_back(std::move(source));
                }
                continue;
            }

            auto table = node.as_table();
            if (!table) {
                LOG_WARN("remote.sources entries must be a string or a table");
                continue;
            }

            if (auto tpl = (*table)["template"].value<std::string>()) {
                out.push_back(MetadataSources::MakeTemplate(*tpl));
                continue;
            }
            auto repo = (*table)["repo"].value<std::string>();
            if (!repo) {
                LOG_WARN("remote.sources table needs 'repo' or 'template'");
                continue;
            }

            MetadataSources::Source source = MetadataSources::MakeRepo(*repo);
            if (auto branch = (*table)["branch"].value<std::string>()) source.branch = *branch;
            if (auto path = (*table)["path"].value<std::string>()) source.path = *path;
            if (auto via = (*table)["via"].as_array()) {
                source.via.clear();
                for (auto&& entry : *via) {
                    if (auto name = entry.value<std::string>()) {
                        if (!name->empty()) source.via.push_back(*name);
                    } else {
                        LOG_WARN("remote.sources 'via' entries must be strings");
                    }
                }
            }
            out.push_back(std::move(source));
        }
    }

    // Normalize order to lowercase before comparing, so a case typo cannot silently change the failover order
    static std::string NormalizeRemoteOrder(std::string s) {
        for (auto& c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    const char* ToString(LogLevel level) {
        switch (level) {
        case LogLevel::Trace: return "trace";
        case LogLevel::Debug: return "debug";
        case LogLevel::Info:  return "info";
        case LogLevel::Warn:  return "warn";
        case LogLevel::Error: return "error";
        }
        return "???";
    }

    Snapshot MakeDefaultSnapshot(const std::string& configPath) {
        Snapshot snapshot;
        std::filesystem::path p(configPath);
        snapshot.dataDir = p.parent_path().string();
        snapshot.logDir = (p.parent_path() / "opensteamtool").string();
        return snapshot;
    }

    void ApplySnapshot(const Snapshot& snapshot) {
        manifestTimeoutResolve = snapshot.manifestTimeouts.resolve;
        manifestTimeoutConnect = snapshot.manifestTimeouts.connect;
        manifestTimeoutSend    = snapshot.manifestTimeouts.send;
        manifestTimeoutRecv    = snapshot.manifestTimeouts.recv;
        manifestFailover       = snapshot.manifestFailover;
        logLevel               = snapshot.logLevel;
        logDir                 = snapshot.logDir;
        dataDir                = snapshot.dataDir;
        luaPaths               = snapshot.luaPaths;
        remoteUrlTemplate      = snapshot.remoteUrlTemplate;
        remoteOrder            = snapshot.remoteOrder;
        remoteSources          = snapshot.remoteSources;
        remotePatternSources   = snapshot.remotePatternSources;
        remoteIpcSources       = snapshot.remoteIpcSources;
        remoteAutoDerive       = snapshot.remoteAutoDerive;
        statsEnableApi         = snapshot.statsEnableApi;
        statsApiUrl            = snapshot.statsApiUrl;
        presenceDisplay        = snapshot.presenceDisplay;
        familyShareEnabled     = snapshot.familyShare.enabled;
        familyShareAppIds      = snapshot.familyShare.appIds;
        injectEnabled          = snapshot.injection.enabled;
        injectLibraryX86       = snapshot.injection.libraryX86;
        injectLibraryX64       = snapshot.injection.libraryX64;
        cloudEnabled           = snapshot.cloud.enabled;
        cloudLibrary           = snapshot.cloud.library;
    }

    void ApplyManifestProvider(const std::string& provider) {
        if (!ManifestClient::SetProvider(provider)) {
            LOG_WARN("Unknown manifest.url \"{}\", keeping default", provider);
            ManifestClient::SetProvider("20770407");
        }
    }

    // WinHTTP reads a zero timeout as an infinite wait, and negative values wrap
    // around to huge ones. Either value lets a single attempt blow through the fetch
    // budget, so clamp at the entry point and warn.
    void ReadTimeoutMs(const toml::table& manifest, const char* key, uint32_t& out) {
        const auto val = manifest[key].value<int64_t>();
        if (!val) return;

        constexpr int64_t kMin = 1;
        constexpr int64_t kMax = ManifestClient::kFetchBudgetMs;
        if (*val < kMin || *val > kMax) {
            LOG_WARN("manifest.{} = {} is outside [{}, {}], clamping", key, *val, kMin, kMax);
        }
        out = static_cast<uint32_t>(std::clamp<int64_t>(*val, kMin, kMax));
    }

    LoadResult ApplySnapshotLocked(const Snapshot& snapshot) {
        std::lock_guard lock(g_mutex);
        LoadResult result;
        result.luaPathsChanged = luaPaths != snapshot.luaPaths;
        ApplySnapshot(snapshot);
        g_loadedOnce = true;
        result.applied = true;
        return result;
    }

} // namespace

    LoadResult Load(const std::string& configPath) {
        Snapshot snapshot = MakeDefaultSnapshot(configPath);
        if (!std::filesystem::exists(configPath)) {
            LOG_INFO("Config file not found, using defaults");
            ApplyManifestProvider(snapshot.manifestProvider);
            ManifestClient::SetFailoverEnabled(snapshot.manifestFailover);
            LoadResult result = ApplySnapshotLocked(snapshot);
            LOG_INFO("Config loaded: manifest.url={} manifest.failover={} log.level={} lua.paths={} stats.enable_api={} remote.url_template={} remote.order={}",
                     ManifestClient::ActiveProviderName(),
                     ManifestClient::IsFailoverEnabled(),
                     ToString(GetLogLevel()),
                     (uint32_t)GetLuaPaths().size(),
                     GetStatsEnableApi(),
                     GetRemoteUrlTemplate().empty() ? "<default>" : GetRemoteUrlTemplate(),
                     GetRemoteOrder());
            return result;
        }

        try {
            auto tbl = toml::parse_file(configPath);

            // [manifest]
            if (auto manifest = tbl["manifest"].as_table()) {
                if (auto val = (*manifest)["url"].value<std::string>()) {
                    snapshot.manifestProvider = *val;
                }
                if (auto val = (*manifest)["failover"].value<bool>()) {
                    snapshot.manifestFailover = *val;
                }
                ReadTimeoutMs(*manifest, "timeout_resolve_ms", snapshot.manifestTimeouts.resolve);
                ReadTimeoutMs(*manifest, "timeout_connect_ms", snapshot.manifestTimeouts.connect);
                ReadTimeoutMs(*manifest, "timeout_send_ms", snapshot.manifestTimeouts.send);
                ReadTimeoutMs(*manifest, "timeout_recv_ms", snapshot.manifestTimeouts.recv);
            }

            // [log]
            if (auto log = tbl["log"].as_table()) {
                if (auto val = (*log)["level"].value<std::string>()) {
                    if (*val == "trace")           snapshot.logLevel = LogLevel::Trace;
                    else if (*val == "debug")       snapshot.logLevel = LogLevel::Debug;
                    else if (*val == "info")        snapshot.logLevel = LogLevel::Info;
                    else if (*val == "warn")        snapshot.logLevel = LogLevel::Warn;
                    else if (*val == "error")       snapshot.logLevel = LogLevel::Error;
                }
            }

            // [lua]
            if (auto lua = tbl["lua"].as_table()) {
                if (auto arr = (*lua)["paths"].as_array()) {
                    for (auto& elem : *arr) {
                        if (auto str = elem.value<std::string>()) {
                            snapshot.luaPaths.push_back(*str);
                        }
                    }
                }
            }

            // [remote]
            if (auto remote = tbl["remote"].as_table()) {
                if (auto val = (*remote)["url_template"].value<std::string>()) {
                    snapshot.remoteUrlTemplate = *val;
                }
                if (auto arr = (*remote)["sources"].as_array()) {
                    snapshot.remoteSources.clear();
                    AppendRemoteSources(*arr, snapshot.remoteSources);
                }
                // Per-channel overrides: [remote.pattern] / [remote.ipc].
                if (auto channel = (*remote)["pattern"].as_table()) {
                    if (auto arr = (*channel)["sources"].as_array()) {
                        snapshot.remotePatternSources.clear();
                        AppendRemoteSources(*arr, snapshot.remotePatternSources);
                    }
                }
                if (auto channel = (*remote)["ipc"].as_table()) {
                    if (auto arr = (*channel)["sources"].as_array()) {
                        snapshot.remoteIpcSources.clear();
                        AppendRemoteSources(*arr, snapshot.remoteIpcSources);
                    }
                }
                if (auto val = (*remote)["auto_derive"].value<bool>()) {
                    snapshot.remoteAutoDerive = *val;
                }
                if (auto val = (*remote)["order"].value<std::string>()) {
                    const std::string order = NormalizeRemoteOrder(*val);
                    // "jsdelivr-first" is the legacy name, still accepted and equivalent to gh-proxy-first.
                    if (order == "github-first" || order == "gh-proxy-first" ||
                        order == "jsdelivr-first") {
                        snapshot.remoteOrder = order;
                    } else {
                        LOG_WARN("Unknown remote.order \"{}\", keeping default \"{}\"", *val, snapshot.remoteOrder);
                    }
                }
            }

            // [stats]
            if (auto stats = tbl["stats"].as_table()) {
                if (auto val = (*stats)["enable_api"].value<bool>()) {
                    snapshot.statsEnableApi = *val;
                }
                if (auto val = (*stats)["api_url"].value<std::string>()) {
                    if (val->find("{appid}") != std::string::npos)
                        snapshot.statsApiUrl = *val;
                    else
                        LOG_WARN("Config: stats.api_url must contain {{appid}}; keeping default");
                }
            }

            // [presence]
            if (auto presence = tbl["presence"].as_table()) {
                if (auto val = (*presence)["display"].value<std::string>()) {
                    snapshot.presenceDisplay = *val;
                }
            }

            // [family_share]
            if (auto family = tbl["family_share"].as_table()) {
                if (auto val = (*family)["enabled"].value<bool>()) {
                    snapshot.familyShare.enabled = *val;
                }
                snapshot.familyShare.appIds.clear();
                if (auto arr = (*family)["appids"].as_array()) {
                    for (auto&& node : *arr) {
                        const auto id = node.value<int64_t>();
                        if (!id || *id <= 0 || *id > 0xFFFFFF || *id == 480) {
                            LOG_WARN("Ignoring family_share appid outside the plain AppID range");
                            continue;
                        }
                        snapshot.familyShare.appIds.push_back(static_cast<uint32_t>(*id));
                    }
                }
            }

            // [inject]
            if (auto inject = tbl["inject"].as_table()) {
                if (auto val = (*inject)["enabled"].value<bool>())
                    snapshot.injection.enabled = *val;
                if (auto val = (*inject)["library_x86"].value<std::string>())
                    snapshot.injection.libraryX86 = *val;
                if (auto val = (*inject)["library_x64"].value<std::string>())
                    snapshot.injection.libraryX64 = *val;
            }

            // [cloud]
            if (auto cloud = tbl["cloud"].as_table()) {
                if (auto val = (*cloud)["enabled"].value<bool>())
                    snapshot.cloud.enabled = *val;
                if (auto val = (*cloud)["library"].value<std::string>())
                    snapshot.cloud.library = *val;
            }

            ApplyManifestProvider(snapshot.manifestProvider);
            ManifestClient::SetFailoverEnabled(snapshot.manifestFailover);
            LoadResult result = ApplySnapshotLocked(snapshot);
            LOG_INFO("Config loaded: manifest.url={} manifest.failover={} log.level={} lua.paths={} stats.enable_api={} remote.url_template={} remote.order={}",
                     ManifestClient::ActiveProviderName(),
                     ManifestClient::IsFailoverEnabled(),
                     ToString(snapshot.logLevel),
                     (uint32_t)snapshot.luaPaths.size(),
                     snapshot.statsEnableApi,
                     snapshot.remoteUrlTemplate.empty() ? "<default>" : snapshot.remoteUrlTemplate,
                     snapshot.remoteOrder);
            return result;

        } catch (const toml::parse_error& e) {
            LOG_WARN("Config parse error: {}", e.what());
        } catch (...) {
            LOG_WARN("Config load failed");
        }
        bool shouldApplyDefault = false;
        {
            std::lock_guard lock(g_mutex);
            shouldApplyDefault = !g_loadedOnce;
        }
        if (shouldApplyDefault) {
            ApplyManifestProvider(snapshot.manifestProvider);
            ManifestClient::SetFailoverEnabled(snapshot.manifestFailover);
            std::lock_guard lock(g_mutex);
            const bool luaChanged = luaPaths != snapshot.luaPaths;
            ApplySnapshot(snapshot);
            g_loadedOnce = true;
            return {true, luaChanged};
        }
        return {};
    }

    ManifestTimeouts GetManifestTimeouts() {
        std::lock_guard lock(g_mutex);
        return {
            manifestTimeoutResolve,
            manifestTimeoutConnect,
            manifestTimeoutSend,
            manifestTimeoutRecv,
        };
    }

    LogLevel GetLogLevel() {
        std::lock_guard lock(g_mutex);
        return logLevel;
    }

    std::string GetLogDir() {
        std::lock_guard lock(g_mutex);
        return logDir;
    }

    std::string GetDataDir() {
        std::lock_guard lock(g_mutex);
        return dataDir;
    }

    std::vector<std::string> GetLuaPaths() {
        std::lock_guard lock(g_mutex);
        return luaPaths;
    }

    std::string GetRemoteUrlTemplate() {
        std::lock_guard lock(g_mutex);
        return remoteUrlTemplate;
    }

    std::vector<MetadataSources::Source> GetRemoteSources(std::string_view channel) {
        std::lock_guard lock(g_mutex);
        if (channel == "pattern" && !remotePatternSources.empty()) return remotePatternSources;
        if (channel == "ipc" && !remoteIpcSources.empty()) return remoteIpcSources;
        return remoteSources;
    }

    bool GetRemoteAutoDerive() {
        std::lock_guard lock(g_mutex);
        return remoteAutoDerive;
    }

    std::string GetRemoteOrder() {
        std::lock_guard lock(g_mutex);
        return remoteOrder;
    }

    InjectionSettings GetInjectionSettings() {
        std::lock_guard lock(g_mutex);
        return {
            injectEnabled,
            injectLibraryX86,
            injectLibraryX64,
        };
    }

    bool GetStatsEnableApi() {
        std::lock_guard lock(g_mutex);
        return statsEnableApi;
    }

    std::string GetStatsApiUrl() {
        std::lock_guard lock(g_mutex);
        return statsApiUrl;
    }

    bool GetFamilyShareEnabled() {
        std::lock_guard lock(g_mutex);
        return familyShareEnabled;
    }

    FamilyShareSettings GetFamilyShareSettings() {
        std::lock_guard lock(g_mutex);
        FamilyShareSettings settings;
        settings.enabled = familyShareEnabled;
        settings.appIds = familyShareAppIds;
        return settings;
    }

    bool GetPresenceBroadcastEnabled() {
        std::lock_guard lock(g_mutex);
        return presenceDisplay != "none";
    }

    CloudSettings GetCloudSettings() {
        std::lock_guard lock(g_mutex);
        return {
            cloudEnabled,
            cloudLibrary,
        };
    }

}
