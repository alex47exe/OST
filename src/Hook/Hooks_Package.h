#pragma once

#include "dllmain.h"

namespace Hooks_Package {
    // LoadPackage + CheckAppOwnership — patches the package store so that
    // user-supplied depots appear owned and accessible.
    void Install();
    void Uninstall();

    // Mark package 0 as changed and trigger CClientAppManager_ProcessPendingLicenseUpdates.
    void NotifyLicenseChanged();

    // Fallback-scenario bootstrap: Steam has already finished checking ownership
    // before the hook takes effect and will not re-query on its own afterwards.
    // On the next CheckAppOwnership call, use the now-available CUser to force one
    // license refresh. Fires only once to avoid loops. The normal path (with a
    // steady stream of natural queries) is unaffected.
    void RequestRequeryOnce();

    // Whether the signed-in account already had a license for this game (bought or borrowed via
    // Family Sharing). This is the native result Steam computed before the fake license was
    // injected, so later tampering and registry leftovers cannot skew it.
    bool HadNativeLicense(AppId_t appId);

}
