#include "Pipe/Features/DenuvoAuth/DenuvoAuth.h"

#include "Hook/Hooks_Decryption.h"
#include "Pipe/Features/DenuvoAuth/ProtectionScan.h"
#include "Utils/Logging/Log.h"
#include "Utils/Tickets/AppTicket.h"
#include "Utils/Config/LuaConfig.h"
#include "OSTPlatform/include/SteamCredentialStore.h"

#include <cstring>
#include <cwctype>
#include <optional>
#include <vector>
#include <string_view>
#include <unordered_map>

namespace PipeManager::DenuvoAuth {
namespace {

    constexpr uint32 kEndDenuvoVerificationHandshake = 2;

    enum class Stage {
        None,
        Authorizing,
        EndAuthorization,
    };

    const char* ToString(Stage stage) {
        switch (stage) {
        case Stage::None:             return "None";
        case Stage::Authorizing:      return "Authorizing";
        case Stage::EndAuthorization: return "EndAuthorization";
        }
        return "?";
    }

    bool EqualsUniverseName(std::wstring_view lhs, std::wstring_view rhs) {
        if (lhs.size() != rhs.size()) return false;

        for (size_t i = 0; i < lhs.size(); ++i) {
            if (std::towlower(lhs[i]) != std::towlower(rhs[i])) return false;
        }

        return true;
    }

    EUniverse ParseUniverse(std::wstring_view universe) {
        if (EqualsUniverseName(universe, L"Public")) return k_EUniversePublic;
        if (EqualsUniverseName(universe, L"Beta")) return k_EUniverseBeta;
        if (EqualsUniverseName(universe, L"Internal")) return k_EUniverseInternal;
        if (EqualsUniverseName(universe, L"Dev")) return k_EUniverseDev;
        return k_EUniverseInvalid;
    }

    std::optional<uint64> GetCurrentSteamIdForDenuvoAuth() {
        uint32 accountId = 0;
        std::wstring universeName;
        const auto status = OSTPlatform::SteamCredentialStore::GetActiveUser(accountId, universeName);
        if (status != OSTPlatform::SteamCredentialStore::Status::Ok) {
            LOG_PIPE_WARN("DenuvoAuth: active Steam user unavailable ({})",
                           OSTPlatform::SteamCredentialStore::ToString(status));
            return std::nullopt;
        }

        const EUniverse universe = ParseUniverse(universeName);
        if (universe == k_EUniverseInvalid) {
            LOG_PIPE_WARN("DenuvoAuth: active Steam user has unsupported universe");
            return std::nullopt;
        }

        CSteamID steamId;
        steamId.Set(accountId, universe, k_EAccountTypeIndividual);
        return steamId.ConvertToUint64();
    }

    struct ProcessAuth {
        bool scanned = false;
        bool denuvo = false;
        Stage stage = Stage::None;
        uint32 pid = 0;
        uint32 handshakeCount = 0;

        std::optional<PipeKey> authorizationPipe;
        AppId_t authorizedAppId = k_uAppIdInvalid;

        std::string DebugString() const {
            return std::format("denuvo={} stage={} handshakeCount={} auth_appid={} pid={}",
                               denuvo, ToString(stage), handshakeCount, authorizedAppId, pid);
        }

        void OnHandshake(const PipeContext& ctx, const PipeKey& pipeKey) {
            ++handshakeCount;

            if (!denuvo) {
                stage = Stage::None;
                return;
            }

            if (!authorizationPipe.has_value()) {
                authorizationPipe = pipeKey;
                authorizedAppId = ctx.appId;
                pid = ctx.process.pid;
                stage = Stage::Authorizing;
                LOG_PIPE_INFO("DenuvoAuth: authorization pipe selected {}", this->DebugString());
            }

            if (stage == Stage::Authorizing &&
                handshakeCount >= kEndDenuvoVerificationHandshake) {
                stage = Stage::EndAuthorization;
                LOG_PIPE_INFO("DenuvoAuth: authorization window ended {}", this->DebugString());
                // When the app is in the config, persist the whole ticket set used for this verification.
                // Storing the identity alone is not enough: after an account switch there is no ticket
                // for this game locally, so Denuvo has nothing to verify with; and tickets and
                // identities stored separately may come from different accounts, which fails the cross-check.
                if (LuaConfig::HasDepot(authorizedAppId)) {
                    PersistAuthorization(authorizedAppId);
                }
            }
        }

        bool CanUseAuthorizedIdentity(const PipeKey& key) const {
            return denuvo && stage == Stage::Authorizing && authorizationPipe == key;
        }

        // Persist the whole ticket set used for this verification into the credential store, so an
        // account switch can use it directly. Tickets are taken live from Steam, which keeps all
        // three items from the same source: ownership ticket, encrypted ticket and identity.
        void PersistAuthorization(AppId_t appId) const {
            if (appId == k_uAppIdInvalid) {
                LOG_PIPE_WARN("DenuvoAuth: persist skipped without auth app");
                return;
            }

            // Take both tickets from what Steam actually used this time rather than the old values in
            // the credential store: those may be leftovers from another account, and storing them
            // again would only freeze stale data. The encrypted ticket is copied into the credential
            // store by the native GetEncryptedAppTicket path, so what is read back here is the one
            // just signed for this session.
            const std::vector<uint8_t> appTicket = Hooks_Decryption::GetCacheAppOwnershipTicket(appId);
            const std::vector<uint8_t> eTicket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);

            // The ownership ticket must be long enough to read the identity, otherwise the stored
            // ticket and identity disagree and the next account switch would be skewed; in that case
            // nothing is written.
            if (appTicket.size() < AppTicket::kAppTicketSteamIdOffset + sizeof(uint64_t)) {
                LOG_PIPE_WARN("DenuvoAuth: persist skipped, appticket too short appid={} size={}",
                              appId, appTicket.size());
                return;
            }

            uint64_t steamId = 0;
            memcpy(&steamId, appTicket.data() + AppTicket::kAppTicketSteamIdOffset, sizeof(steamId));
            if (steamId == 0) {
                LOG_PIPE_WARN("DenuvoAuth: persist skipped, appticket has no owner appid={}", appId);
                return;
            }

            // The three items are written independently; a failure only affects whether the next
            // account switch can use them and never damages existing data.
            // Only when all three succeed is the set complete, otherwise a warning is left to locate it.
            const bool appOk = AppTicket::WriteAppOwnershipTicket(appId, appTicket);
            const bool idOk = AppTicket::WriteSteamID(appId, steamId);
            const bool eOk = !eTicket.empty() && AppTicket::WriteEncryptedTicket(appId, eTicket);

            LOG_PIPE_INFO("DenuvoAuth: persisted authorization appid={} steamid={} appticket={}({}) "
                          "eticket={}({})",
                          appId, steamId, appTicket.size(), appOk, eTicket.size(), eOk);
            if (!appOk || !idOk || !eOk) {
                LOG_PIPE_WARN("DenuvoAuth: persist incomplete appid={} app={} e={} id={}",
                              appId, appOk, eOk, idOk);
            }
        }

    };

    // All access runs on the single Steam IPC thread, so these need no lock.
    std::unordered_map<ProcessKey, ProcessAuth, ProcessKeyHash> g_processAuth;
    std::unordered_map<PipeKey, ProcessKey, PipeKeyHash> g_pipeProcess;
    // Whether the process behind this pipe is a real game installed in this Steam library.
    // External tools also set the SteamAppId environment variable, so the environment alone cannot
    // tell them apart; the path is what separates them.
    std::unordered_map<PipeKey, bool, PipeKeyHash> g_gamePipes;

    ProcessAuth* FindAuthForPipe(const PipeKey& pipeKey) {
        const auto pipeIt = g_pipeProcess.find(pipeKey);
        if (pipeIt == g_pipeProcess.end()) return nullptr;

        const auto authIt = g_processAuth.find(pipeIt->second);
        return authIt == g_processAuth.end() ? nullptr : &authIt->second;
    }

    void EnsureScanned(ProcessAuth& auth, const ProcessKey& process, AppId_t appId) {
        // The manual override is checked every time: the lua config is hot-reloaded, so a
        // configuration added after the game is running must still take effect. A cached first
        // scan result must not suppress it forever. Upgrade only, never downgrade, so the
        // detection result does not flip back and forth.
        if (LuaConfig::IsForcedDenuvo(appId)) {
            if (!auth.denuvo) {
                auth.denuvo = true;
                LOG_PIPE_INFO("DenuvoAuth: appid={} forced denuvo by lua, protection scan skipped", appId);
            }
            return;
        }

        if (auth.scanned) {
            LOG_PIPE_TRACE("DenuvoAuth: reusing cached protection result {} denuvo={}",
                           process.DebugString(), auth.denuvo);
            return;
        }

        auth.scanned = true;
        auth.denuvo = ScanProtection(process.pid).denuvoDetected;
        if (!auth.denuvo) auth.stage = Stage::None;
    }

} // namespace

void Apply(const PipeContext& ctx) {
    if (!ctx.gameProcess || !ctx.trackedApp) return;

    const PipeKey pipeKey = MakePipeKey(ctx.pipe);
    if (!pipeKey.IsValid()) return;

    ProcessAuth& auth = g_processAuth[ctx.process];
    g_pipeProcess[pipeKey] = ctx.process;
    g_gamePipes[pipeKey] = ctx.inSteamLibrary;

    EnsureScanned(auth, ctx.process, ctx.appId);
    auth.OnHandshake(ctx, pipeKey);
}

bool IsGamePipe(const CPipeClient* pipe) {
    if (!pipe) return false;

    const PipeKey pipeKey = MakePipeKey(pipe);
    if (!pipeKey.IsValid()) return false;

    const auto it = g_gamePipes.find(pipeKey);
    return it != g_gamePipes.end() && it->second;
}

bool IsAuthorizedPipe(const CPipeClient* pipe) {
    if (!pipe) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not in authorization window: null pipe");
        return false;
    }

    const PipeKey pipeKey = MakePipeKey(pipe);
    const ProcessAuth* auth = FindAuthForPipe(pipeKey);
    if (!auth) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not tracked by DenuvoAuth {}", pipeKey.DebugString());
        return false;
    }

    if (!auth->CanUseAuthorizedIdentity(pipeKey)) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not in authorization window {} {}", pipeKey.DebugString(), auth->DebugString());
        return false;
    }
    LOG_PIPE_INFO("DenuvoAuth: pipe in authorization window {} {}", pipeKey.DebugString(), auth->DebugString());
    return true;
}

} // namespace PipeManager::DenuvoAuth
