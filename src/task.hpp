#pragma once

#include <functional>
#include <list>
#include <string>
#include <vector>

#include "device.hpp"
#include "env.hpp"
#include "taskwire.hpp"
#include "util/namespace.hpp"
#include "util/task.hpp"

struct TTaskEnv {
    TTask &WaitTask;
    TTask &Task;
    pid_t &TaskVPid;

    runtime::TTaskSpec Spec;
    TUlimit Ulimit;
    std::vector<TFile> StreamPins;
    TDevices Devices;
    TFile PortoInit;
    TPidFd PidFd;
    TNamespaceFd NetFd;
    TUnixSocket Sock;
    std::function<TError(const TNamespaceFd &)> SetupNetwork;
    TPidFd WaitPidFd, TaskPidFd;

    TTaskEnv(TTask &waitTask, TTask &task, pid_t &taskVPid)
        : WaitTask(waitTask),
          Task(task),
          TaskVPid(taskVPid)
    {}

    TError SendMounts();
    TError SpawnTask();
    TError HandleTaskMessage(TaskMsg code, TError &childError);
    TError CommunicateChild();
    TError ReceiveTaskPid(TPidFd &pidFd, pid_t &taskPid);
    TError Launch(TTask &task);
};

extern std::list<std::string> IpcSysctls;
void InitIpcSysctl();
