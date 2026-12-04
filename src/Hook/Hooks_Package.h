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

    // 当前登录账号本来就有这个游戏的许可（自己买的或家庭共享借来的）。
    // 取的是假许可注入之前 Steam 算出的原生结果，不受后续篡改和注册表残留影响。
    bool HadNativeLicense(AppId_t appId);

}
