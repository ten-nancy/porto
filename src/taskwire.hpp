#pragma once

#include "task.pb.h"
#include "util/unix.hpp"

constexpr int TaskSocketFd = 3;
enum class TaskMsg {
    Error,
    WaitPid,
    TaskPid,
    MakeMounts,  // Reply: dev, followed by proc and sys inside a user namespace.
    ConfigureChild,
    SetupNetwork,
    SetupUserMapping,
    LockMounts,
};

TError SendTask(const TUnixSocket &socket, const runtime::TTaskSpec &spec, const std::vector<int> &fds);
TError ReceiveTask(const TUnixSocket &socket, runtime::TTaskSpec &spec, std::vector<TFile> &fds);
