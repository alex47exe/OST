#include "Hooks_SteamUI.h"
#include "Hooks_Package.h"
#include "OSTPlatform/include/SteamCredentialStore.h"
#include "HookManager.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "steam_messages.pb.h"
#include "Utils/HookSupport/VehCommon.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>
#include <windows.h>

namespace
{
    using namespace std::chrono_literals;
    // Barrier polling: 10ms × 500 = wait at most 5s; on timeout abandon the hijack and
    // return the original handle. Steam's own module load must never be blocked.
    constexpr int kMaxRetry = 500;
    constexpr auto kRetryInterval = 10ms;

    static std::string_view ExtractFileName(std::string_view path) {
        const size_t pos = path.find_last_of("\\/");
        return (pos == std::string_view::npos) ? path : path.substr(pos + 1);
    }

    static std::wstring_view ExtractFileNameW(std::wstring_view path) {
        const size_t pos = path.find_last_of(L"\\/");
        return (pos == std::wstring_view::npos) ? path : path.substr(pos + 1);
    }

    // Quick file-name length check, cheaper than scanning for a suffix;
    // note "steamclient64.dll"=17 and "steamclient.dll"=15 — a miscount kills all redirection.
    static bool IsSteamClientPath(const char* path) {
        if (!path) return false;
        std::string_view fn = ExtractFileName(path);
        switch (fn.size()) {
        case 17: return _strnicmp(fn.data(), "steamclient64.dll", 17) == 0;
        case 15: return _strnicmp(fn.data(), "steamclient.dll", 15) == 0;
        case 13: return _strnicmp(fn.data(), "steamclient64", 13) == 0;
        case 11: return _strnicmp(fn.data(), "steamclient", 11) == 0;
        default: return false;
        }
    }

    static bool IsSteamClientPathW(const wchar_t* path) {
        if (!path) return false;
        std::wstring_view fn = ExtractFileNameW(path);
        switch (fn.size()) {
        case 17: return _wcsnicmp(fn.data(), L"steamclient64.dll", 17) == 0;
        case 15: return _wcsnicmp(fn.data(), L"steamclient.dll", 15) == 0;
        case 13: return _wcsnicmp(fn.data(), L"steamclient64", 13) == 0;
        case 11: return _wcsnicmp(fn.data(), L"steamclient", 11) == 0;
        default: return false;
        }
    }

    // System module lookup redirect: every name-based lookup of steamclient returns the
    // diversion copy handle; otherwise Steam keeps the original module handle internally and
    // every hook misses. FROM_ADDRESS lookups by address are unaffected. Note cloud_redirect
    // must get the copy too: its vtable hook can only catch Cloud RPC when patched into the
    // module Steam actually calls; the original makes its install fail (Steam no longer uses
    // it), cloud sync degrades to the packet layer before KV is ready, and games report cloud
    // sync failure at startup.
    static decltype(&GetModuleHandleA) oGetModuleHandleA = &GetModuleHandleA;
    static decltype(&GetModuleHandleW) oGetModuleHandleW = &GetModuleHandleW;
    static decltype(&GetModuleHandleExA) oGetModuleHandleExA = &GetModuleHandleExA;
    static decltype(&GetModuleHandleExW) oGetModuleHandleExW = &GetModuleHandleExW;

    HMODULE WINAPI hkGetModuleHandleA(LPCSTR lpModuleName)
    {
        if (client_hModule && IsSteamClientPath(lpModuleName)) {
            return static_cast<HMODULE>(client_hModule);
        }
        return oGetModuleHandleA(lpModuleName);
    }

    HMODULE WINAPI hkGetModuleHandleW(LPCWSTR lpModuleName)
    {
        if (client_hModule && IsSteamClientPathW(lpModuleName)) {
            return static_cast<HMODULE>(client_hModule);
        }
        return oGetModuleHandleW(lpModuleName);
    }

    BOOL WINAPI hkGetModuleHandleExA(DWORD dwFlags, LPCSTR lpModuleName, HMODULE* phModule)
    {
        if (client_hModule && !(dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) &&
            IsSteamClientPath(lpModuleName))
        {
            if (!phModule) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            if ((dwFlags & GET_MODULE_HANDLE_EX_FLAG_PIN) &&
                (dwFlags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT))
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            if (!(dwFlags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT)) {
                HMODULE dummy = nullptr;
                if (!oGetModuleHandleExA((dwFlags & GET_MODULE_HANDLE_EX_FLAG_PIN) | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                         reinterpret_cast<LPCSTR>(client_hModule), &dummy))
                {
                    *phModule = nullptr;
                    return FALSE;
                }
            }
            *phModule = static_cast<HMODULE>(client_hModule);
            return TRUE;
        }
        return oGetModuleHandleExA(dwFlags, lpModuleName, phModule);
    }

    BOOL WINAPI hkGetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE* phModule)
    {
        if (client_hModule && !(dwFlags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) &&
            IsSteamClientPathW(lpModuleName))
        {
            if (!phModule) {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            if ((dwFlags & GET_MODULE_HANDLE_EX_FLAG_PIN) &&
                (dwFlags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT))
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return FALSE;
            }
            if (!(dwFlags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT)) {
                HMODULE dummy = nullptr;
                if (!oGetModuleHandleExW((dwFlags & GET_MODULE_HANDLE_EX_FLAG_PIN) | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                         reinterpret_cast<LPCWSTR>(client_hModule), &dummy))
                {
                    *phModule = nullptr;
                    return FALSE;
                }
            }
            *phModule = static_cast<HMODULE>(client_hModule);
            return TRUE;
        }
        return oGetModuleHandleExW(dwFlags, lpModuleName, phModule);
    }

    // ── first-load hijack (1791 isolation fix) ─────────────────────────
    // The 1791 steam.exe no longer fetches steamclient through LoadModuleWithPath but calls
    // LoadLibraryExW directly during startup, outside the hijack's field of view, so adoption
    // never arrives. Hook kernel32's first load as well: any first load that wants steamclient
    // gets the copy handle directly. GetProcAddress locates the kernel32 functions instead of
    // using a pattern (system library addresses are exact, no toml needed).
    static decltype(&LoadLibraryExW) oLoadLibraryExW = nullptr;
    static decltype(&LoadLibraryW) oLoadLibraryW = nullptr;
    static decltype(&LoadLibraryExA) oLoadLibraryExA = nullptr;
    static decltype(&LoadLibraryA) oLoadLibraryA = nullptr;
    static std::atomic<bool> g_bypassFirstLoadRedirect{false};

    static HMODULE TryDivertFirstLoad(LPCWSTR lpLibFileName) {
        if (g_bypassFirstLoadRedirect.load(std::memory_order_acquire)) return nullptr;
        if (!g_IsDiversionActive.load() || !client_hModule) return nullptr;
        if (!IsSteamClientPathW(lpLibFileName)) return nullptr;
        // First-load semantics: the original is already in memory, so this is a repeat
        // request and we pass it through to the original. Otherwise (e.g. we arrived late,
        // the startup load was missed) we would create a split world where the main client
        // runs the original and a latecomer gets the copy, plus setting adopted would block
        // the fallback and kill unlock. This probe must go through oGetModuleHandleW (the real
        // API / trampoline): name lookups are redirected to the copy by this module, so while
        // isolation is active a literal call always hits the copy (non-null) and the hijack is
        // fooled by its own redirect into thinking "the original is present", never stealing.
        auto realGetModuleHandleW = oGetModuleHandleW ? oGetModuleHandleW : &GetModuleHandleW;
        if (realGetModuleHandleW(lpLibFileName) || realGetModuleHandleW(L"steamclient64.dll"))
            return nullptr;
        // Pin the copy before handing it out: later FreeLibrary calls from Steam only drop
        // down to our pin, so the copy stays resident and is never unloaded (the same rule as
        // "never FreeLibrary the copy"). Calling the real API directly (the :: prefix does not
        // bypass Detours' inline patch either, but FROM_ADDRESS makes the hijack pass straight
        // through to the original function, so both pointer kinds are safe; the null check only
        // guards against wild pointers).
        HMODULE dummy = nullptr;
        auto pinFn = oGetModuleHandleExW ? oGetModuleHandleExW : ::GetModuleHandleExW;
        pinFn(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
              reinterpret_cast<LPCWSTR>(client_hModule), &dummy);
        // Goes to the main logger: arming happens before the module log exists, so this can fire at any time.
        LOG_INFO("FirstLoadRedirect: diverted steamclient first load -> diversion {} (adopted)",
                 static_cast<void*>(client_hModule));
        g_DiversionAdopted.store(true);
        return static_cast<HMODULE>(client_hModule);
    }

    HMODULE WINAPI hkLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
    {
        // Resource/datafile loads must not be hijacked: those want file contents, not an executable module.
        constexpr DWORD kDataFlags = LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE |
                                     LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE;
        if (!hFile && !(dwFlags & kDataFlags)) {
            if (HMODULE diverted = TryDivertFirstLoad(lpLibFileName))
                return diverted;
        }
        return oLoadLibraryExW(lpLibFileName, hFile, dwFlags);
    }

    HMODULE WINAPI hkLoadLibraryW(LPCWSTR lpLibFileName)
    {
        if (HMODULE diverted = TryDivertFirstLoad(lpLibFileName))
            return diverted;
        return oLoadLibraryW(lpLibFileName);
    }

    // ANSI mirror: steam.exe's import table also uses the A-series LoadLibrary, and
    // intercepting only the W variants would miss first loads issued through the A ones.
    static HMODULE TryDivertFirstLoadA(LPCSTR lpLibFileName) {
        if (g_bypassFirstLoadRedirect.load(std::memory_order_acquire)) return nullptr;
        if (!g_IsDiversionActive.load() || !client_hModule) return nullptr;
        if (!IsSteamClientPath(lpLibFileName)) return nullptr;
        auto realGetModuleHandleA = oGetModuleHandleA ? oGetModuleHandleA : &GetModuleHandleA;
        if (realGetModuleHandleA(lpLibFileName) || realGetModuleHandleA("steamclient64.dll"))
            return nullptr;
        HMODULE dummy = nullptr;
        auto pinFn = oGetModuleHandleExA ? oGetModuleHandleExA : ::GetModuleHandleExA;
        pinFn(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
              reinterpret_cast<LPCSTR>(client_hModule), &dummy);
        LOG_INFO("FirstLoadRedirect: diverted steamclient first load (ANSI) -> diversion {} (adopted)",
                 static_cast<void*>(client_hModule));
        g_DiversionAdopted.store(true);
        return static_cast<HMODULE>(client_hModule);
    }

    HMODULE WINAPI hkLoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
    {
        constexpr DWORD kDataFlags = LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE |
                                     LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE;
        if (!hFile && !(dwFlags & kDataFlags)) {
            if (HMODULE diverted = TryDivertFirstLoadA(lpLibFileName))
                return diverted;
        }
        return oLoadLibraryExA(lpLibFileName, hFile, dwFlags);
    }

    HMODULE WINAPI hkLoadLibraryA(LPCSTR lpLibFileName)
    {
        if (HMODULE diverted = TryDivertFirstLoadA(lpLibFileName))
            return diverted;
        return oLoadLibraryA(lpLibFileName);
    }

    // ── API surface redirect (M3): late-bound GetProcAddress must be covered too ──────────
    // When someone takes the original handle first (FROM_ADDRESS lookup, direct startup link)
    // and then calls GetProcAddress for exports such as CreateInterface, hand out the copy's
    // implementation; otherwise we get a half-isolated world where the module runs the copy
    // but the interface calls back into the original. Redirection only happens while isolation
    // is active, everything else passes through; the original is located by handle equality,
    // file names are never read, and the hot path pays only one extra atomic load.
    static decltype(&GetProcAddress) oGetProcAddress = nullptr;

    FARPROC WINAPI hkGetProcAddress(HMODULE hModule, LPCSTR lpProcName)
    {
        if (lpProcName && hModule && client_hModule &&
            g_IsDiversionActive.load(std::memory_order_acquire) &&
            !g_bypassFirstLoadRedirect.load(std::memory_order_acquire) &&
            hModule != static_cast<HMODULE>(client_hModule) && oGetProcAddress)
        {
            HMODULE orig = nullptr;
            if (oGetModuleHandleW) {
                orig = oGetModuleHandleW(L"steamclient64.dll");
                if (!orig)
                    orig = oGetModuleHandleW(L"steamclient.dll");
            }
            if (orig && hModule == orig) {
                if (FARPROC diverted = oGetProcAddress(
                        static_cast<HMODULE>(client_hModule), lpProcName))
                    return diverted;
            }
        }
        return oGetProcAddress(hModule, lpProcName);
    }

    HOOK_FUNC(LoadModuleWithPath, void*, const char* path, bool flags)
    {
        LOG_STEAMUI_INFO("LoadModuleWithPath called with path: {}, flags: {}",
                         path ? path : "(null)", flags);

        const bool isSteamClient = IsSteamClientPath(path);

        if (isSteamClient) {
            // Wait for the client-side hooks to install; on timeout abandon the hijack and
            // return the original handle, never block.
            bool logged = false;
            for (int i = 0; i < kMaxRetry && !g_HooksInstalled.load(); ++i) {
                if (!logged) {
                    LOG_STEAMUI_DEBUG("LoadModuleWithPath: waiting for hooks to be installed...");
                    logged = true;
                }
                std::this_thread::sleep_for(kRetryInterval);
            }
        }

        void* h = oLoadModuleWithPath(path, flags);

        if (isSteamClient) {
            if (!g_HooksInstalled.load()) {
                LOG_STEAMUI_WARN("LoadModuleWithPath: hooks initialization timed out after {} ms, aborting diversion",
                                 kMaxRetry * static_cast<int>(kRetryInterval.count()));
                return h;
            }

            if (client_hModule) {
                if (g_IsDiversionActive.load()) {
                    LOG_STEAMUI_INFO("LoadModuleWithPath: diverted {} (original {}) -> diversion {}{}",
                                     path ? path : "steamclient64.dll", h, client_hModule,
                                     (h == client_hModule) ? " (already loaded)" : "");
                    // Steam switched to the copy = isolation is active, the timeout fallback watchdog stops acting.
                    g_DiversionAdopted.store(true);
                } else {
                    LOG_STEAMUI_INFO("LoadModuleWithPath: returned fallback steamclient64.dll ({})",
                                     client_hModule);
                }
                return client_hModule;
            }
        }

        return h;
    }

    RESOLVE_FUNC(RepeatedFieldUint32_Add, void, void* field, const uint32* value);

    CAPTURE_THIS_FUNC(GetAppByID, CSteamApp*, g_pController,void* pThis, AppId_t appId, bool bCreate);
    CAPTURE_THIS_FUNC(MarkAppChange,void*,g_pAppChangeSource,void* pThis,AppId_t appId, EAppChangeFlags changeFlags);

    // 当前登录账号的 accountid，取一次存住。界面刷新会反复走到这里，
    // 账号在进程生命周期内不会变，没必要每次都查注册表；卸载时清掉，
    // 热重载后重新取，避免沿用上一轮缓存的值。
    std::atomic<uint32_t> g_selfAccountId{0};

    static uint32_t SelfAccountId()
    {
        uint32_t selfAccount = g_selfAccountId.load(std::memory_order_relaxed);
        if (selfAccount != 0) return selfAccount;

        std::wstring universe;
        if (OSTPlatform::SteamCredentialStore::GetActiveUser(selfAccount, universe) !=
            OSTPlatform::SteamCredentialStore::Status::Ok)
        {
            return 0;
        }
        g_selfAccountId.store(selfAccount, std::memory_order_relaxed);
        return selfAccount;
    }

    HOOK_FUNC(FillInAppOverview, void *, void *pThis, void *pAppOverview, CSteamApp *pApp)
    {
        if (pApp && LuaConfig::HasDepot(pApp->nAppID, false))
        {
            // 归属要显示成自己。两种情况都得处理：
            //   假入库的游戏 Steam 填的是 accountid 0 的占位值；
            //   家庭库里借来的写的是出借人。后一种只要配置里有这个 AppId，
            //   就说明用户要按自有处理，归属也该跟着改成自己，否则界面一直
            //   挂着"来自家庭库"，和实际的许可状态对不上。
            const uint32_t selfAccount = SelfAccountId();
            if (selfAccount != 0 && pApp->SteamID.GetAccountID() != selfAccount)
            {
                pApp->SteamID.Set(selfAccount, k_EUniversePublic, k_EAccountTypeIndividual);
                LOG_STEAMUI_DEBUG("FillInAppOverview: appId={} owner set to self ({})",
                                  pApp->nAppID, selfAccount);
            }

            // 配置里有这个 AppId，界面上就该按自有展示：补上自有许可标志，
            // 同时清掉共享位，否则详情页仍会挂一条"来自家庭库"。
            // 冷启动时 Steam 还没认这条许可，标志是空的，会显示成可购买；
            // 家庭库里借来的则带着共享位。两种情况都在这里抹平。
            const uint32_t wanted =
                (static_cast<uint32>(pApp->OwnershipFlags) | k_EAppOwnershipFlags_OwnsLicense)
                & ~static_cast<uint32>(k_EAppOwnershipFlags_SharedLicense);
            if (static_cast<uint32>(pApp->OwnershipFlags) != wanted)
            {
                pApp->OwnershipFlags = static_cast<EAppOwnershipFlags>(wanted);
                LOG_STEAMUI_DEBUG("FillInAppOverview: appId={} ownership flags patched to 0x{:X}",
                                  pApp->nAppID, wanted);
            }

            uint32_t t = LuaConfig::GetPurchaseTime(pApp->nAppID);
            if (t)
            {
                pApp->PurchasedTime = t;
                LOG_STEAMUI_TRACE("FillInAppOverview: set PurchasedTime={} for appId={}",
                                  pApp->PurchasedTime, pApp->nAppID);
            }
        }
        return oFillInAppOverview(pThis, pAppOverview, pApp);
    }

    // Apps to drop from the library: queued off-thread, marked on the UI thread.
    std::mutex g_removalMutex;
    std::vector<AppId_t> g_pendingRemovals;
    std::unordered_set<AppId_t> g_removedAppIds;
    // 新入库的 app，同样排到界面线程去补进库里。
    std::vector<AppId_t> g_pendingAdditions;

    // 全量重建时 Steam 只列出当前还在库里的条目，不会带 removed_appid，
    // 所以我们自己知道的那些下架的 id 要补进去，否则它们会重新冒出来。
    // 补完就清空：这些 id 的 OwnershipFlags 已经是 None，后续重建本来就不会
    // 把它们算进来，攒着只会让每一批变更都带上"有东西被移除"的标记，
    // 新入库的游戏反而刷不出来。
    HOOK_FUNC(BuildCompleteAppOverviewChange, void, void *pController,
              CAppOverview_Change *pChange, void *optionalCallbackSlot)
    {
        oBuildCompleteAppOverviewChange(pController, pChange, optionalCallbackSlot);
        std::lock_guard<std::mutex> lock(g_removalMutex);
        if (g_removedAppIds.empty()) return;

        // 只有真补进去了才清空。这一批快照带上这些 id 之后，后续重建靠
        // OwnershipFlags 已是 None 自然把它们排除在外。如果这次没补成
        // （pChange 为空或补字段的函数没解析到），留着等下一次重建再补。
        if (pChange && oRepeatedFieldUint32_Add)
        {
            auto* field = pChange->mutable_removed_appid();
            for (AppId_t appId : g_removedAppIds){
                oRepeatedFieldUint32_Add(field, &appId);
            }
            LOG_STEAMUI_DEBUG("BuildCompleteAppOverviewChange: appended {} removed_appid entries",
                              g_removedAppIds.size());
            g_removedAppIds.clear();
        }
    }


    // Clearing ownership makes ShouldShowAppInLibrary() false (delta drops it,
    // the full snapshot skips it); MarkAppChange triggers the flush.
    HOOK_FUNC(CSteamUIAppControllerRunFrame, void *, void *pController)
    {
        if (CAPTURE_READY(GetAppByID) && CAPTURE_READY(MarkAppChange))
        {
            // 新增优先处理：先把新 app 补进库里，再处理要下架的。
            // 顺序反过来的话，同一批变更里既有增又有删时，删除会把刚加上的
            // 许可又抹掉。
            std::vector<AppId_t> adding;
            {
                std::lock_guard<std::mutex> lock(g_removalMutex);
                adding.swap(g_pendingAdditions);
            }
            for (AppId_t appId : adding)
            {
                // 已经不在配置里就别加回库里，不然删掉的文件会被重新塞进库。
                if (!LuaConfig::HasDepot(appId, false))
                {
                    LOG_STEAMUI_DEBUG("RunFrame: appId {} no longer configured, skipping addition", appId);
                    continue;
                }
                // 用 AddedOrCreated 而不是配置变更：前者是"这个 app 刚出现"
                // 的语义，Steam 收到后会把它当新条目建进库里；后者只更新已有
                // 条目，新入库的游戏因此一直刷不出来。
                oMarkAppChange(g_pAppChangeSource, appId, EAppChangeFlags::AddedOrCreated);
            }

            std::vector<AppId_t> draining;
            {
                std::lock_guard<std::mutex> lock(g_removalMutex);
                draining.swap(g_pendingRemovals);
            }
            for (AppId_t appId : draining)
            {
                if (LuaConfig::IsOwned(appId))
                {
                    LOG_STEAMUI_DEBUG("RunFrame: appId {} is owned again, skipping removal", appId);
                    continue;
                }
                if (CSteamApp *pApp = oGetAppByID(g_pController, appId, false))
                {
                    // Only remove from the library if it's not already uninstalled
                    pApp->OwnershipFlags = k_EAppOwnershipFlags_None;
                    if(pApp->AppStateFlags == k_EAppStateUninstalled){
                        std::lock_guard<std::mutex> lock(g_removalMutex);
                        g_removedAppIds.insert(appId);
                    }
                }
                
                oMarkAppChange(g_pAppChangeSource, appId, EAppChangeFlags::AppInfoOrConfig);
            }
        }
        return oCSteamUIAppControllerRunFrame(pController);
    }
}

namespace Hooks_SteamUI
{
    void Install()
    {
        ARM_CAPTURE_U(GetAppByID);
        ARM_CAPTURE_U(MarkAppChange);

        RESOLVE_U(RepeatedFieldUint32_Add);

        HOOK_BEGIN();
        INSTALL_HOOK_U(LoadModuleWithPath);
        INSTALL_HOOK_U(FillInAppOverview);
        INSTALL_HOOK_U(BuildCompleteAppOverviewChange);
        INSTALL_HOOK_U(CSteamUIAppControllerRunFrame);
        // System module handle redirect (Diversion shadow isolation): must happen in the same
        // transaction — calling DetourAttach outside one fails (DetourAttach failed) and the
        // hook is effectively not installed.
        OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oGetModuleHandleA), reinterpret_cast<void*>(hkGetModuleHandleA));
        OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oGetModuleHandleW), reinterpret_cast<void*>(hkGetModuleHandleW));
        OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oGetModuleHandleExA), reinterpret_cast<void*>(hkGetModuleHandleExA));
        OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oGetModuleHandleExW), reinterpret_cast<void*>(hkGetModuleHandleExW));
        HOOK_END();
    }

    bool IsDiversionRedirectArmed()
    {
        return oLoadModuleWithPath != nullptr;
    }

    void InstallFirstLoadRedirect()
    {
        // kernel32 is always resident and GetProcAddress locates the exports exactly, no
        // pattern/toml needed; there is no dependency on the SteamUI hooks, so install as early
        // as possible after injection — the earlier we arm, the wider the window for catching
        // Steam's first load. Logs always go to the main logger, which may fire before the
        // module log exists.
        const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        if (!kernel32) {
            LOG_WARN("FirstLoadRedirect: kernel32 handle missing, skipping");
            return;
        }
        oLoadLibraryExW = reinterpret_cast<decltype(oLoadLibraryExW)>(
            GetProcAddress(kernel32, "LoadLibraryExW"));
        oLoadLibraryW = reinterpret_cast<decltype(oLoadLibraryW)>(
            GetProcAddress(kernel32, "LoadLibraryW"));
        oLoadLibraryExA = reinterpret_cast<decltype(oLoadLibraryExA)>(
            GetProcAddress(kernel32, "LoadLibraryExA"));
        oLoadLibraryA = reinterpret_cast<decltype(oLoadLibraryA)>(
            GetProcAddress(kernel32, "LoadLibraryA"));
        oGetProcAddress = reinterpret_cast<decltype(oGetProcAddress)>(
            GetProcAddress(kernel32, "GetProcAddress"));
        if (!oLoadLibraryExW || !oLoadLibraryW) {
            LOG_WARN("FirstLoadRedirect: GetProcAddress failed, skipping");
            oLoadLibraryExW = nullptr;
            oLoadLibraryW = nullptr;
            oLoadLibraryExA = nullptr;
            oLoadLibraryA = nullptr;
            oGetProcAddress = nullptr;
            return;
        }
        HOOK_BEGIN();
        OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oLoadLibraryExW),
                                    reinterpret_cast<void*>(hkLoadLibraryExW));
        OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oLoadLibraryW),
                                    reinterpret_cast<void*>(hkLoadLibraryW));
        // The A-series hooks are a mirror; failing to install them does not affect the main W path.
        if (oLoadLibraryExA) {
            OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oLoadLibraryExA),
                                        reinterpret_cast<void*>(hkLoadLibraryExA));
        }
        if (oLoadLibraryA) {
            OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oLoadLibraryA),
                                        reinterpret_cast<void*>(hkLoadLibraryA));
        }
        // API surface fallback: redirect late-bound lookups of the original exports to the
        // copy; the first-load logic works without it too.
        if (oGetProcAddress) {
            OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oGetProcAddress),
                                        reinterpret_cast<void*>(hkGetProcAddress));
        }
        HOOK_END();
        LOG_INFO("FirstLoadRedirect: armed (steamclient first load will be diverted)");
    }

    bool IsFirstLoadRedirectArmed()
    {
        return oLoadLibraryExW != nullptr;
    }

    void SetFirstLoadRedirectBypass(bool bypass)
    {
        g_bypassFirstLoadRedirect.store(bypass, std::memory_order_release);
    }

    void Uninstall()
    {
        // Re-fetch the account after a hot reload instead of reusing the previous cached value.
        g_selfAccountId.store(0, std::memory_order_relaxed);
        {
            // 队列里的东西是给下一轮界面线程用的，换一份 hook 之后不该再留着。
            std::lock_guard<std::mutex> lock(g_removalMutex);
            g_pendingAdditions.clear();
            g_pendingRemovals.clear();
            g_removedAppIds.clear();
        }
        UNHOOK_BEGIN();
        OSTPlatform::Detour::Detach(reinterpret_cast<void**>(&oGetModuleHandleA), reinterpret_cast<void*>(hkGetModuleHandleA));
        OSTPlatform::Detour::Detach(reinterpret_cast<void**>(&oGetModuleHandleW), reinterpret_cast<void*>(hkGetModuleHandleW));
        OSTPlatform::Detour::Detach(reinterpret_cast<void**>(&oGetModuleHandleExA), reinterpret_cast<void*>(hkGetModuleHandleExA));
        OSTPlatform::Detour::Detach(reinterpret_cast<void**>(&oGetModuleHandleExW), reinterpret_cast<void*>(hkGetModuleHandleExW));
        UNINSTALL_HOOK(LoadModuleWithPath);
        UNINSTALL_HOOK(LoadLibraryExW);
        UNINSTALL_HOOK(LoadLibraryW);
        UNINSTALL_HOOK(LoadLibraryExA);
        UNINSTALL_HOOK(LoadLibraryA);
        UNINSTALL_HOOK(GetProcAddress);
        UNINSTALL_HOOK(FillInAppOverview);
        UNINSTALL_HOOK(BuildCompleteAppOverviewChange);
        UNINSTALL_HOOK(CSteamUIAppControllerRunFrame);
        UNHOOK_END();
    }

    void QueueRemoval(AppId_t appId)
    {
        std::lock_guard<std::mutex> lock(g_removalMutex);
        g_pendingRemovals.push_back(appId);
    }

    void QueueAddition(AppId_t appId)
    {
        std::lock_guard<std::mutex> lock(g_removalMutex);
        // 同一个 id 可能因为连着几次刷新被排进来，重复的没必要处理两遍。
        if (std::find(g_pendingAdditions.begin(), g_pendingAdditions.end(), appId) ==
            g_pendingAdditions.end())
        {
            g_pendingAdditions.push_back(appId);
        }
    }

    void CancelRemoval(AppId_t appId)
    {
        std::lock_guard<std::mutex> lock(g_removalMutex);
        std::erase(g_pendingRemovals, appId);
        g_removedAppIds.erase(appId);
    }
}
