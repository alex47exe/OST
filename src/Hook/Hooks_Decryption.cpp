#include "Hooks_Decryption.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "Utils/Tickets/AppTicket.h"
#include "Utils/Config/LuaConfig.h"
#include <string>

namespace {

    void* g_pConfigStoreLocal = nullptr;

    HOOK_FUNC(ConfigStoreGetBinary, int32, void* pObject, EConfigStore eConfigStore, const char* KeyName, char* Key, uint32 KeySize) {
        if (eConfigStore == k_EConfigStoreUserLocal && pObject && !g_pConfigStoreLocal) {
            g_pConfigStoreLocal = pObject;
            LOG_DECRYPTIONKEY_DEBUG("ConfigStoreGetBinary: captured local ConfigStore at {}", g_pConfigStoreLocal);

        }
        std::string name(KeyName);
        LOG_DECRYPTIONKEY_DEBUG("ConfigStore::GetBinary called for pObject={}, eConfigStore={}, KeyName='{}'", 
                                    pObject, static_cast<uint32>(eConfigStore), name);

        // Ticket read. Packed games fetch the ownership ticket here at startup and
        // fail the packer's validation without one. A fake-license game has no
        // local ticket, so a genuine ticket is patched to the target appid and
        // supplied instead; the signature section is left untouched so the packer's
        // legacy parsing still matches.
        if (name.rfind("apptickets\\", 0) == 0) {
            int32 got = oConfigStoreGetBinary(pObject, eConfigStore, KeyName, Key, KeySize);
            AppId_t ticketAppId = 0;
            try {
                ticketAppId = static_cast<AppId_t>(std::stoul(name.substr(11)));
            } catch (...) {
                return got;
            }
            // Log the key ticket fields: identity and signature offset. When diagnosing ticket
            // problems the length alone cannot tell two tickets apart; the identity is the only
            // clue that lines them up.
            if (got > 0 && Key && KeySize >= static_cast<uint32>(got) &&
                static_cast<uint32>(got) >= AppTicket::kAppTicketSteamIdOffset + sizeof(uint64_t)) {
                uint64_t loggedSid = 0;
                memcpy(&loggedSid, Key + AppTicket::kAppTicketSteamIdOffset, sizeof(loggedSid));
                LOG_DECRYPTIONKEY_INFO("ConfigStore appticket '{}': ret={} sid={} (account {})",
                                       name, got, loggedSid,
                                       static_cast<uint32_t>(loggedSid & 0xFFFFFFFFull));
            } else {
                LOG_DECRYPTIONKEY_DEBUG("ConfigStore appticket '{}': ret={}", name, got);
            }

            // The ticket Steam holds may belong to another account (left behind by a retail copy
            // that ran before), and Denuvo compares the identity inside the ticket with the
            // current session account, rejecting any mismatch. After an account switch we run on
            // the identity recorded in the registry, so rewrite the ticket's identity to the same
            // value; only when the two agree does the ticket-owner check pass.
            if (got > 0 && Key && KeySize >= static_cast<uint32>(got) &&
                static_cast<uint32>(got) >= AppTicket::kAppTicketSteamIdOffset + sizeof(uint64_t)) {
                uint64_t ticketSid = 0;
                memcpy(&ticketSid, Key + AppTicket::kAppTicketSteamIdOffset, sizeof(ticketSid));
                const uint64_t wantedSid = AppTicket::GetSpoofSteamID(ticketAppId);
                if (ticketSid != 0 && wantedSid != 0 && ticketSid != wantedSid) {
                    memcpy(Key + AppTicket::kAppTicketSteamIdOffset, &wantedSid, sizeof(wantedSid));
                    LOG_DECRYPTIONKEY_INFO("ConfigStore appticket '{}': rewritten sid {} -> {}",
                                           name, ticketSid, wantedSid);
                }
            }

            if (got <= 0 && ticketAppId != 0 && Key && KeySize != 0 &&
                LuaConfig::HasDepot(ticketAppId, false)) {
                AppTicket::AppOwnershipTicket forged{};
                if (AppTicket::GetAppOwnershipTicket(ticketAppId, forged,
                        AppTicket::AppTicketSource::ForgeOnly)
                    && !forged.data.empty()
                    && forged.data.size() <= KeySize) {
                    // Also rewrite the appid in the main data area. The insertion
                    // approach only adds an extra copy before the signature, so a
                    // read at the usual offset still returns the donor's value and
                    // the two disagree.
                    if (forged.data.size() > AppTicket::kAppTicketAppIdOffset + sizeof(AppId_t)) {
                        memcpy(forged.data.data() + AppTicket::kAppTicketAppIdOffset,
                               &ticketAppId, sizeof(AppId_t));
                    }
                    memcpy(Key, forged.data.data(), forged.data.size());
                    LOG_DECRYPTIONKEY_DEBUG("ConfigStore appticket '{}': provided forged ticket ({} bytes)",
                                            name, forged.data.size());
                    return static_cast<int32>(forged.data.size());
                }
                LOG_DECRYPTIONKEY_WARN("ConfigStore appticket '{}': no donor ticket available to forge", name);
            }
            return got;
        }

        // Expected shape: ".../<DepotId>\DecryptionKey"
        if (size_t last = name.find("\\DecryptionKey"); last != std::string::npos) {
            if (size_t start = name.find_last_of("\\", last - 1); start != std::string::npos) {
                AppId_t depotId = std::stoul(name.substr(start + 1, last - start - 1));
                if (const auto& key = LuaConfig::GetDecryptionKey(depotId); !key.empty()) {
                    if (KeySize >= key.size()) {
                        LOG_DECRYPTIONKEY_INFO("Providing decryption key for depot {}: {}", depotId,
                                               spdlog::to_hex(key.data(), key.data() + key.size()));
                        memcpy(Key, key.data(), key.size());
                        return static_cast<int32>(key.size());
                    }
                    LOG_DECRYPTIONKEY_WARN("Decryption key for depot {} is too large ({} bytes) for buffer ({} bytes)",
                                            depotId, key.size(), KeySize);
                }
            }
        }
        return oConfigStoreGetBinary(pObject, eConfigStore, KeyName, Key, KeySize);
    }

    std::vector<uint8_t> ReadConfigStoreLocalBinary(const std::string& keyName) {
        if (!g_pConfigStoreLocal || !oConfigStoreGetBinary) {
            LOG_DECRYPTIONKEY_WARN("GetConfigStoreLocalBinary: ConfigStoreGetBinary not ready, cannot get binary value");
            return {};
        }

        std::vector<uint8_t> value(1024);
        int32 result = oConfigStoreGetBinary(g_pConfigStoreLocal, k_EConfigStoreUserLocal,
                                             keyName.c_str(),
                                             reinterpret_cast<char*>(value.data()),
                                             static_cast<uint32>(value.size()));
        if (result <= 0) {
            LOG_DECRYPTIONKEY_DEBUG("GetConfigStoreLocalBinary: failed to read KeyName='{}'", keyName);
            return {};
        }

        value.resize(result);
        LOG_DECRYPTIONKEY_DEBUG("GetConfigStoreLocalBinary: got value for KeyName='{}' ({} bytes)",
                                keyName, value.size());
        return value;
    }
}

namespace Hooks_Decryption {
    void Install() {
        HOOK_BEGIN();
        INSTALL_HOOK_C(ConfigStoreGetBinary);
        HOOK_END();
    }

    void Uninstall() {
        UNHOOK_BEGIN();
        UNINSTALL_HOOK_C(ConfigStoreGetBinary);
        UNHOOK_END();
    }

    std::vector<uint8_t> GetCacheAppOwnershipTicket(AppId_t appId) {
        std::vector<uint8_t> ticket = ReadConfigStoreLocalBinary(std::format("apptickets\\{}", appId));
        if (ticket.empty()) {
            LOG_DECRYPTIONKEY_DEBUG("no cached ticket for AppId {}", appId);
            return ticket;
        }
        LOG_DECRYPTIONKEY_DEBUG("got cached ticket for AppId {} ({} bytes)", appId, ticket.size());
        return ticket;
    }
}
