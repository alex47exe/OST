#include "Hooks_IPC.h"
#include "Hooks_IPC_ISteamUser.h"
#include "Hooks_Package.h"
#include "PendingAPICalls.h"
#include "Utils/Tickets/AppTicket.h"
#include "Pipe/PipeManager.h"
#include "Pipe/Features/DenuvoAuth/DenuvoAuth.h"
#include "Utils/Logging/Log.h"
#include "Hooks_Misc.h"

#include <span>
#include <vector>

namespace {
    using namespace IPCMessages::IClientUser;

    // [Post-Handler]: IClientUser::GetSteamID
    void HandlerPost_IClientUser_GetSteamID(CPipeClient* pipe,CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        AppId_t appId = Hooks_Misc::ResolveAppId();
        GetSteamIDResp resp{pWrite};
        if (!resp.ok()) return;

        if (!PipeManager::DenuvoAuth::IsAuthorizedPipe(pipe)) {
            LOG_IPC_TRACE("IClientUser::GetSteamID: AppId={} not in authorization window, skip spoofing", appId);
            return;
        }

        const uint64 spoofed = AppTicket::GetSpoofSteamID(appId);
        if (!spoofed) {
            LOG_IPC_WARN("IClientUser::GetSteamID: AppId={} no valid steamid - cannot spoof", appId);
            return;
        }

        LOG_IPC_DEBUG("IClientUser::GetSteamID: AppId={} Original: {} -> Spoofed: 0x{:X}({})", 
                        appId,resp.DebugString(),spoofed, spoofed);
        resp.set_returnValue(spoofed);
    }

    // [Post-Handler]: IClientUser::GetAppOwnershipTicketExtendedData
    void HandlerPost_IClientUser_GetAppOwnershipTicketExtendedData(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        GetAppOwnershipTicketExtendedDataReq req{pRead};
        if (!req.ok()) return;

        LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData:{}", req.DebugString());
        if (req.cbMaxTicket() < 0) return;

        AppTicket::AppOwnershipTicket ticket{};
        AppId_t appId = req.unAppID() == kOnlineFixAppId ? Hooks_Misc::ResolveAppId() : req.unAppID();
        
        AppTicket::AppTicketSource ticketSource;
        if (PipeManager::DenuvoAuth::IsAuthorizedPipe(pipe)) {
            ticketSource = AppTicket::AppTicketSource::CredentialStoreOnly;
        } else if (PipeManager::DenuvoAuth::IsGamePipe(pipe)) {
            // A real game outside the window: Denuvo is checking something else by now, so hand
            // out a forged ticket.
            LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} not in authorization window, only forge available", appId);
            ticketSource = AppTicket::AppTicketSource::ForgeOnly;
        } else {
            // Not a game process installed in this Steam library, most likely an external tool
            // extracting a ticket. Such calls must get a natively signed Steam ticket; a forged
            // one would poison it into a fake.
            LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} external caller, keep native ticket", appId);
            return;
        }
        if (!AppTicket::GetAppOwnershipTicket(appId, ticket, ticketSource)) return;

        if (ticket.data.size() > static_cast<size_t>(req.cbMaxTicket())) {
            LOG_IPC_WARN("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} ticket too large ({} bytes) for buffer ({} bytes)",
                         appId, ticket.data.size(), req.cbMaxTicket());
            return;
        }

        GetAppOwnershipTicketExtendedDataResp resp{pWrite, static_cast<size_t>(req.cbMaxTicket())};
        if (!resp.ok()) return;

        resp.set_returnValue(ticket.totalSize);
        if (!resp.set_pTicket(ticket.data)) return;
        resp.set_piAppId(ticket.appIdOffset);
        resp.set_piSteamId(ticket.steamIdOffset);
        resp.set_piSignature(ticket.signatureOffset);
        resp.set_pcbSignature(ticket.signatureSize);

        LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} {}",
                        appId,resp.DebugString());
    }

    // [Post-Handler]: IClientUser::RequestEncryptedAppTicket
    // Reads the hAsyncCall steamclient already wrote into the response,
    // so we know which AppId to mint an eticket for in GetAPICallResult.
    void HandlerPost_IClientUser_RequestEncryptedAppTicket(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        RequestEncryptedAppTicketResp resp{pWrite};
        if (!resp.ok()) return;

        AppId_t appId = Hooks_Misc::ResolveAppId();
        std::vector<uint8_t> ticket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);
        if (ticket.empty()) {
            LOG_IPC_DEBUG("RequestEncryptedAppTicket: AppId={} - no cached eticket, skip", appId);
            return;
        }

        const SteamAPICall_t hAsyncCall = resp.returnValue();
        PendingAPICalls::RecordEncryptedTicket(hAsyncCall, appId);
        LOG_IPC_DEBUG("RequestEncryptedAppTicket: AppId={} hAsyncCall=0x{:X} - recorded",
                      appId, hAsyncCall);
    }

    // The encrypted ticket Steam signed natively; empty means there was none this time. The
    // ticket carries the authorization data Denuvo actually needs: a retail account can get it,
    // a fake-license-only account cannot, so a copy must be taken while the retail account runs
    // or there is nothing to use after an account switch.
    std::vector<uint8_t> TakeNativeEncryptedTicket(CUtlBuffer* pWrite)
    {
        if (!pWrite) return {};

        GetEncryptedAppTicketResp native{pWrite};
        if (!native.ok() || !native.returnValue()) return {};

        const uint32_t size = native.pcbTicket();
        if (size == 0 || size > 4096) return {};

        const std::span<const uint8> raw = native.pTicket();
        if (raw.size() < size) return {};

        return std::vector<uint8_t>(raw.data(), raw.data() + size);
    }

    // [Post-Handler]: IClientUser::GetEncryptedAppTicket
    void HandlerPost_IClientUser_GetEncryptedAppTicket(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        AppId_t appId = Hooks_Misc::ResolveAppId();

        // Steam produced a ticket itself, which means the current account already has a license
        // for this game and the response already holds a usable ticket: pass it through as is and
        // copy it into the credential store for account switches. Do not replace it with an older
        // ticket from the credential store — that may come from another account and would not
        // match this session.
        const std::vector<uint8_t> native = TakeNativeEncryptedTicket(pWrite);
        if (!native.empty()) {
            if (AppTicket::WriteEncryptedTicket(appId, native)) {
                LOG_IPC_INFO("GetEncryptedAppTicket: AppId={} stored native eticket ({} bytes)",
                             appId, native.size());
            }
            LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} native ticket present, keep it", appId);
            return;
        }

        std::vector<uint8_t> ticket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);
        if (ticket.empty()) {
            LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} - no cached eticket, skip", appId);
            return;
        }

        uint32 ticketSize = static_cast<uint32>(ticket.size());
        uint32 newCapacity = pWrite->Capacity() + ticketSize;
        if (!Hooks_Misc::EnsureBufferCapacity(pWrite, newCapacity,true)) {
            LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} - failed to ensure buffer size", appId);
            return;
        }

        GetEncryptedAppTicketResp resp{pWrite};
        if (!resp.ok()) return;

        resp.set_returnValue(true);
        resp.set_pcbTicket(ticketSize);
        if (!resp.set_pTicket(ticket)) return;

        LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} {}", appId, resp.DebugString());
    }

} // namespace

namespace Hooks_IPC_ISteamUser {
    void Register() {
        IPCHandlerEntry UserEntries[] = {
            ADD_IPC_POST_HANDLER(IClientUser, GetSteamID),
            ADD_IPC_POST_HANDLER(IClientUser, GetAppOwnershipTicketExtendedData),
            ADD_IPC_POST_HANDLER(IClientUser, RequestEncryptedAppTicket),
            ADD_IPC_POST_HANDLER(IClientUser, GetEncryptedAppTicket),
        };
        Hooks_IPC::RegisterHandlers(UserEntries);
    }
}
