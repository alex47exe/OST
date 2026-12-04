#pragma once

#include "Pipe/PipeTypes.h"

namespace PipeManager::DenuvoAuth {

    // Per-handshake entry point: runs the one-time Denuvo detection (cached per
    // process) and advances the authorization state machine.
    void Apply(const PipeContext& ctx);

    // True only while the pipe is the selected authorization pipe and Denuvo has
    // not reached the end-authorization handshake.
    bool IsAuthorizedPipe(const CPipeClient* pipe);

    // Whether the process behind this pipe is a real game (an executable installed under a Steam
    // library folder). The ticket path branches on this: only real games get a forged ticket,
    // external tools must receive Steam's native one.
    bool IsGamePipe(const CPipeClient* pipe);

} // namespace PipeManager::DenuvoAuth
