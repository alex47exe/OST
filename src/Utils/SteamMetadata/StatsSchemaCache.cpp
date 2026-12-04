#include "StatsSchemaCache.h"

#include "dllmain.h"
#include "Utils/Logging/Log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// ════════════════════════════════════════════════════════════════
//  StatsSchemaCache
//
//  Parses the achievement schema (binary KeyValues) that the Steam client caches, for one
//  purpose only: counting the total number of achievements (the number of achievement bits
//  entries) to supply the total field injected into the Player.GetAchievementsProgress response.
//
//  Binary KV dialect (verified against all 141 schema bins on the dev machine, every one parsing
//  exactly to EOF):
//    loop { u8 type; if type==8(End) close the current container; name = NUL-terminated UTF-8;
//           value }
//    Only three types actually occur: 0=None (container, recursive), 1=String (NUL-terminated),
//    2=Int32 (fixed 4 bytes). The dialect also accepts, conservatively: 3/6/7 = 4 bytes,
//    4/5 = 8 bytes.
//
//  Schema layout:
//    <appid> { stats { <stat> { type, type_int, bits { <one entry per achievement> } } } }
//    An achievement stat is identified by a type string of ACHIEVEMENTS / GROUPACHIEVEMENTS,
//    or by type_int 4/5 (UserStatType's Achievements/GroupAchievements).
// ════════════════════════════════════════════════════════════════

namespace
{
    constexpr size_t kMaxSchemaFileBytes = 8 * 1024 * 1024;   // schemas are all small; anything over the limit is treated as corrupt
    constexpr int    kMaxDepth          = 24;
    constexpr size_t kMaxNameBytes      = 4096;

    enum class KVType : uint8_t
    {
        None       = 0,
        String     = 1,
        Int32      = 2,   // in this dialect 2 is a fixed 4-byte integer (verified on 141 files)
        WideString = 3,   // never seen in this dialect; fall back to 4 bytes
        Int64      = 4,   // never seen; fall back to 8 bytes
        Float32    = 5,   // never seen; fall back to 8 bytes
        Color      = 6,
        Pointer    = 7,
        End        = 8,
    };

    struct KVNode
    {
        std::string          name;
        KVType               type = KVType::None;
        std::string          stringValue;   // type == String
        int32_t              int32Value = 0; // type == Int32 family; for String this is the atoi result
        std::vector<KVNode>  children;       // valid when type == None

        const KVNode* Find(std::string_view key) const
        {
            for (const auto& child : children) {
                if (child.name.size() == key.size() &&
                    _strnicmp(child.name.c_str(), key.data(), key.size()) == 0)
                    return &child;
            }
            return nullptr;
        }
    };

    class KVReader
    {
    public:
        explicit KVReader(const std::vector<uint8_t>& data) : m_data(data) {}

        // Read field by field; any out-of-bounds or malformed input returns false and never throws.
        // Fixed in v1.6.7: container contents are read straight into out (the node's own children).
        // The old ReadNode(node.children.emplace_back()) added an extra anonymous wrapper node,
        // which made every Find("stats")/Find("bits") come up empty.
        bool ReadNodes(std::vector<KVNode>& out, int depth)
        {
            if (depth > kMaxDepth) return false;

            while (true) {
                const uint8_t raw = ReadU8();
                if (!m_ok) return false;
                if (raw == static_cast<uint8_t>(KVType::End)) return true;
                if (raw > static_cast<uint8_t>(KVType::End)) return false;

                KVNode node;
                node.type = static_cast<KVType>(raw);
                if (!ReadString(node.name)) return false;

                switch (node.type) {
                case KVType::None:
                    if (!ReadNodes(node.children, depth + 1))
                        return false;
                    break;
                case KVType::String:
                    if (!ReadString(node.stringValue)) return false;
                    node.int32Value = atoi(node.stringValue.c_str());
                    break;
                case KVType::Int32:
                case KVType::WideString:
                case KVType::Color:
                case KVType::Pointer: {
                    const uint32_t v = ReadU32();
                    if (!m_ok) return false;
                    node.int32Value = static_cast<int32_t>(v);
                    break;
                }
                case KVType::Int64:
                case KVType::Float32:
                    if (!Skip(8)) return false;
                    break;
                default:
                    return false;
                }

                out.push_back(std::move(node));
            }
        }

    private:
        uint8_t ReadU8()
        {
            if (m_pos >= m_data.size()) { m_ok = false; return 0; }
            return m_data[m_pos++];
        }

        uint32_t ReadU32()
        {
            if (m_pos + 4 > m_data.size()) { m_ok = false; return 0; }
            uint32_t v;
            memcpy(&v, m_data.data() + m_pos, 4);
            m_pos += 4;
            return v;
        }

        bool ReadString(std::string& out)
        {
            out.clear();
            while (true) {
                if (m_pos >= m_data.size()) { m_ok = false; return false; }
                const char c = static_cast<char>(m_data[m_pos++]);
                if (c == '\0') return true;
                out.push_back(c);
                if (out.size() > kMaxNameBytes) { m_ok = false; return false; }
            }
        }

        bool Skip(size_t n)
        {
            if (m_pos + n > m_data.size()) { m_ok = false; return false; }
            m_pos += n;
            return true;
        }

        const std::vector<uint8_t>& m_data;
        size_t m_pos = 0;
        bool   m_ok  = true;
    };

    bool IsAchievementStat(const KVNode& stat)
    {
        // type strings: ACHIEVEMENTS / GROUPACHIEVEMENTS
        const KVNode* typeStr = stat.Find("type");
        if (typeStr && !typeStr->stringValue.empty()) {
            if (_stricmp(typeStr->stringValue.c_str(), "ACHIEVEMENTS") == 0 ||
                _stricmp(typeStr->stringValue.c_str(), "GROUPACHIEVEMENTS") == 0)
                return true;
        }
        // type_int：4 = Achievements、5 = GroupAchievements
        const KVNode* typeInt = stat.Find("type_int");
        if (typeInt && (typeInt->int32Value == 4 || typeInt->int32Value == 5))
            return true;
        return false;
    }

    // Count the achievements under one stat node (the number of entries in the bits child)
    uint32_t CountStatAchievements(const KVNode& stat)
    {
        if (!IsAchievementStat(stat)) return 0;
        const KVNode* bits = stat.Find("bits");
        if (!bits) return 0;
        return static_cast<uint32_t>(bits->children.size());
    }

    // ── cached schema/save loader ────────────────────────────
    // The whole KV root node is cached by mtime: an unchanged file reuses the last parse result.
    // An in-game unlock rewrites the UserGameStats save (mtime changes), so the unlock state is
    // always reflected on the next query.
    struct CachedFile
    {
        std::filesystem::file_time_type mtime;
        KVNode root;
        bool   valid = false;
    };

    std::mutex g_cacheMutex;
    std::unordered_map<uint32_t, uint32_t> g_cache;            // appid -> achievement total
    std::unordered_map<std::string, CachedFile> g_fileCache;   // path -> parse result

    bool LoadKVFile(const std::string& path, KVNode& root)
    {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec)) return false;
        if (std::filesystem::file_size(path, ec) > kMaxSchemaFileBytes || ec) return false;
        const auto mtime = std::filesystem::last_write_time(path, ec);
        if (ec) return false;

        {
            std::lock_guard<std::mutex> lock(g_cacheMutex);
            const auto it = g_fileCache.find(path);
            if (it != g_fileCache.end() && it->second.valid && it->second.mtime == mtime) {
                root = it->second.root;
                return true;
            }
        }

        std::ifstream file(path, std::ios::binary);
        if (!file) return false;
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),
                                   std::istreambuf_iterator<char>());
        if (data.empty()) return false;

        KVReader reader(data);
        KVNode parsed;
        if (!reader.ReadNodes(parsed.children, 0)) return false;

        LOG_ACHIEVEMENT_DEBUG("LoadKVFile: parsed OK path='{}' bytes={} rootChildren={}",
                              path, data.size(), parsed.children.size());

        {
            std::lock_guard<std::mutex> lock(g_cacheMutex);
            auto& entry = g_fileCache[path];
            entry.mtime = mtime;
            entry.root  = parsed;
            entry.valid = true;
        }
        root = std::move(parsed);
        return true;
    }

    // Achievement definitions: each achievement stat in the schema → { stat node name, bits[{bit index, internal_name}] }
    struct SchemaAchBit
    {
        std::string statName;      // stat node name, matching the same-named node in the save
        uint32_t    bitIndex = 0;  // bits child node name
        std::string internalName;  // name field of the bits child node
    };

    void CollectSchemaAchievements(const KVNode& root, uint32_t appId,
                                   std::vector<SchemaAchBit>& out, uint32_t& total)
    {
        char appidName[16];
        snprintf(appidName, sizeof(appidName), "%u", static_cast<unsigned>(appId));

        LOG_ACHIEVEMENT_DEBUG("CollectSchemaAchievements: appId={} appidName='{}' rootChildren={}",
                              appId, appidName, root.children.size());
        for (size_t i = 0; i < root.children.size() && i < 8; ++i)
            LOG_ACHIEVEMENT_DEBUG("CollectSchemaAchievements:   root[{}] name='{}' type={}",
                                  i, root.children[i].name, static_cast<int>(root.children[i].type));

        const KVNode* appNode = root.Find(appidName);
        if (!appNode) {
            LOG_ACHIEVEMENT_WARN("CollectSchemaAchievements: appId={} app node '{}' NOT FOUND",
                                 appId, appidName);
            return;
        }
        const KVNode* stats = appNode->Find("stats");
        if (!stats) {
            LOG_ACHIEVEMENT_WARN("CollectSchemaAchievements: appId={} 'stats' NOT FOUND under '{}'",
                                 appId, appidName);
            return;
        }
        LOG_ACHIEVEMENT_DEBUG("CollectSchemaAchievements: appId={} stats children={}",
                              appId, stats->children.size());

        for (const auto& stat : stats->children) {
            const KVNode* typeStr = stat.Find("type");
            const KVNode* bits = stat.Find("bits");
            LOG_ACHIEVEMENT_DEBUG("CollectSchemaAchievements: appId={} stat='{}' type={} "
                                  "typeStr='{}' bits={} isAch={}",
                                  appId, stat.name, static_cast<int>(stat.type),
                                  typeStr ? typeStr->stringValue : std::string("(none)"),
                                  bits ? bits->children.size() : 0u,
                                  IsAchievementStat(stat) ? "yes" : "no");
            if (!IsAchievementStat(stat)) continue;
            if (!bits) continue;
            for (const auto& bit : bits->children) {
                SchemaAchBit item;
                item.statName = stat.name;
                item.bitIndex = static_cast<uint32_t>(atoi(bit.name.c_str()));
                if (const KVNode* nm = bit.Find("name"))
                    item.internalName = nm->stringValue;
                out.push_back(std::move(item));
            }
            total += static_cast<uint32_t>(bits->children.size());
        }
    }

} // namespace

namespace StatsSchemaCache
{

bool GetAchievementTotal(AppId_t appId, uint32_t& total)
{
    if (appId == 0) return false;

    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        const auto it = g_cache.find(appId);
        if (it != g_cache.end()) {
            total = it->second;
            return true;
        }
    }

    if (SteamInstallPath[0] == '\0') return false;

    char path[512];
    snprintf(path, sizeof(path), "%s\\appcache\\stats\\UserGameStatsSchema_%u.bin",
             SteamInstallPath, static_cast<unsigned>(appId));

    KVNode root;
    if (!LoadKVFile(path, root)) return false;

    std::vector<SchemaAchBit> bits;
    uint32_t count = 0;
    CollectSchemaAchievements(root, appId, bits, count);

    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        g_cache[appId] = count;
    }
    LOG_ACHIEVEMENT_DEBUG("StatsSchemaCache: appId={} achievement total = {}", appId, count);

    total = count;
    return true;
}

bool GetRealUnlockState(AppId_t appId, uint32_t steamId3,
                        std::unordered_map<std::string, RealUnlock>& out)
{
    out.clear();
    if (appId == 0 || SteamInstallPath[0] == '\0') return false;

    // ── 1. schema: achievement definitions (stat name + bit index + internal_name) ─────
    char schemaPath[512];
    snprintf(schemaPath, sizeof(schemaPath),
             "%s\\appcache\\stats\\UserGameStatsSchema_%u.bin",
             SteamInstallPath, static_cast<unsigned>(appId));
    KVNode schemaRoot;
    if (!LoadKVFile(schemaPath, schemaRoot)) {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: schema load failed: {}", schemaPath);
        return false;
    }
    LOG_ACHIEVEMENT_DEBUG("GetRealUnlockState: schemaPath='{}' rootChildren={}",
                          schemaPath, schemaRoot.children.size());

    std::vector<SchemaAchBit> bits;
    uint32_t total = 0;
    CollectSchemaAchievements(schemaRoot, appId, bits, total);
    if (bits.empty()) {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: no schema achievements appId={}", appId);
        return false;
    }

    // ── 2. local unlock save: the given account first, otherwise the newest mtime ──────────
    char statsDir[512];
    snprintf(statsDir, sizeof(statsDir), "%s\\appcache\\stats", SteamInstallPath);

    std::string bestPath;
    if (steamId3 != 0) {
        char p[560];
        snprintf(p, sizeof(p), "%s\\UserGameStats_%u_%u.bin", statsDir,
                 static_cast<unsigned>(steamId3), static_cast<unsigned>(appId));
        std::error_code ec;
        if (std::filesystem::is_regular_file(p, ec)) bestPath = p;
    }
    if (bestPath.empty()) {
        // Scan UserGameStats_*_<appid>.bin and take the newest mtime (the active account's save
        // is always refreshed on unlock, so the newest one is this account's)
        std::error_code ec;
        std::filesystem::file_time_type bestTime{};
        for (const auto& entry : std::filesystem::directory_iterator(statsDir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            const std::string name = entry.path().filename().string();
            // prefix UserGameStats_, suffix _<appid>.bin
            const std::string prefix = "UserGameStats_";
            const std::string suffix  = "_" + std::to_string(static_cast<unsigned>(appId)) + ".bin";
            if (name.size() <= prefix.size() + suffix.size()) continue;
            if (name.compare(0, prefix.size(), prefix) != 0) continue;
            if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
            if (name.compare(prefix.size(), name.size() - prefix.size() - suffix.size(),
                             "Schema") == 0)
                continue;                                     // skip the schema file itself
            const auto t = entry.last_write_time(ec);
            if (ec) continue;
            if (bestPath.empty() || t > bestTime) {
                bestPath = entry.path().string();
                bestTime = t;
            }
        }
    }
    if (bestPath.empty())
    {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: archive not found appId={} steamId3={}",
                             appId, steamId3);
        return false;                                         // no save at all -> cannot determine
    }

    KVNode statsRoot;
    if (!LoadKVFile(bestPath, statsRoot)) {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: archive load failed: {}", bestPath);
        return false;
    }

    // Save layout: cache → <stat index> → { data/pendingbits, AchievementTimes{...} }
    // DFS to find the unlock bitmap and time table for each stat index
    std::unordered_map<std::string, const KVNode*> statNodes;
    std::function<void(const KVNode&)> walk = [&](const KVNode& node) {
        for (const auto& child : node.children) {
            if (child.type != KVType::None) continue;
            if (child.Find("data") || child.Find("pendingbits") || child.Find("AchievementTimes"))
                statNodes[child.name] = &child;
            walk(child);
        }
    };
    walk(statsRoot);
    if (statNodes.empty())
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: no stat nodes found in archive: {}", bestPath);

    // ── 3. combine internal_name → unlock state ────────────────────────────
    for (const auto& bit : bits) {
        RealUnlock u;
        const auto statIt = statNodes.find(bit.statName);
        if (statIt != statNodes.end()) {
            const KVNode* statNode = statIt->second;
            uint32_t mask = 0;
            bool hasMask = false;
            if (const KVNode* pb = statNode->Find("pendingbits")) {
                mask = static_cast<uint32_t>(pb->int32Value);
                hasMask = true;
            }
            if (const KVNode* d = statNode->Find("data")) {
                mask = static_cast<uint32_t>(d->int32Value);   // data is the committed state
                hasMask = true;
            }
            if (hasMask)
                u.unlocked = ((mask >> (bit.bitIndex & 31)) & 1u) != 0;

            if (const KVNode* times = statNode->Find("AchievementTimes")) {
                char idxName[16];
                snprintf(idxName, sizeof(idxName), "%u", bit.bitIndex);
                if (const KVNode* t = times->Find(idxName))
                    u.unlock_time = static_cast<uint32_t>(t->int32Value);
            }
        }
        if (!bit.internalName.empty())
            out[bit.internalName] = u;
    }

    LOG_ACHIEVEMENT_DEBUG("StatsSchemaCache: appId={} real unlock state: entries={} archive={}",
                          appId, out.size(), bestPath);
    return true;
}

} // namespace StatsSchemaCache
