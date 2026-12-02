#include "task.hpp"

#include <csignal>

#include "config.hpp"
#include "device.hpp"
#include "filesystem.hpp"
#include "util/cred.hpp"
#include "util/log.hpp"
#include "util/mount.hpp"
#include "util/proc.hpp"

extern "C" {
#include <sched.h>
#include <sys/wait.h>
}

std::list<std::string> IpcSysctls = {
    "fs.mqueue.queues_max",
    "fs.mqueue.msg_max",
    "fs.mqueue.msgsize_max",
    "fs.mqueue.msg_default",
    "fs.mqueue.msgsize_default",

    "kernel.shmmax",
    "kernel.shmall",
    "kernel.shmmni",
    "kernel.shm_rmid_forced",

    "kernel.msgmax",
    "kernel.msgmni",
    "kernel.msgmnb",

    "kernel.sem",
};

void InitIpcSysctl() {
    for (const auto &key: IpcSysctls) {
        bool set = false;
        for (const auto &it: config().container().ipc_sysctl())
            set |= it.key() == key;
        std::string val;
        /* load default ipc sysctl from host config */
        if (!set && !GetSysctl(key, val)) {
            auto sysctl = config().mutable_container()->add_ipc_sysctl();
            sysctl->set_key(key);
            sysctl->set_val(val);
        }
    }
}

static TError SetTaskSysctl(const runtime::TTaskSpec &spec, const TPidFd &task) {
    if (spec.sysctl().empty())
        return OK;

    TNamespaceFd cur;
    auto error = cur.Open("/proc/thread-self/ns/ipc");
    if (error)
        return error;
    error = task.SetNs(CLONE_NEWIPC);
    if (error)
        return error;

    TFile procSys;
    error = procSys.OpenDir("/proc/sys");
    if (error)
        goto err;

    for (const auto &sysctl: spec.sysctl()) {
        error = SetSysctlAt(procSys, sysctl.key(), sysctl.value());
        if (error)
            break;
    }
err:
    PORTO_ASSERT(!cur.SetNs(CLONE_NEWIPC));
    return error;
}

static TError RunInChild(std::function<TError()> func) {
    TError error;
    auto pid = vfork();
    if (pid < 0)
        return TError::System("vfork");
    if (!pid) {
        error = func();
        _exit(error ? EXIT_FAILURE : EXIT_SUCCESS);
    }
    (void)waitpid(pid, NULL, 0);
    return error;
}

static TError SendProcSysMounts(const TPidFd &task, const TUnixSocket &sock) {
    TNamespaceFd curPid, curNet;
    auto error = curPid.Open("/proc/thread-self/ns/pid_for_children");
    if (error)
        return error;
    error = curNet.Open("/proc/thread-self/ns/net");
    if (error)
        return error;
    error = task.SetNs(CLONE_NEWPID | CLONE_NEWNET);
    if (error)
        return error;

    {
        TNamespaceFd net;
        error = net.Open("/proc/thread-self/ns/net");
        if (error)
            goto err;
        error = net.CheckUserNamespace(task);
        if (error && error != EError::Permission)
            goto err;
    }

    error = RunInChild([&]() -> TError {
        TMountFd procFd, sysFd;
        error = TMountNamespace::MakeProcSys(procFd, sysFd, !error);
        if (error)
            return error;
        error = sock.SendFd(procFd.Fd);
        if (error)
            return error;
        return sock.SendFd(sysFd.Fd);
    });
err:
    PORTO_ASSERT(!curPid.SetNs(CLONE_NEWPID));
    PORTO_ASSERT(!curNet.SetNs(CLONE_NEWNET));
    return error;
}

TError TTaskEnv::SendMounts() {
    TMountFd dev;
    auto error =
        dev.Create("tmpfs", MOUNT_ATTR_NOSUID, {"mode=755", "size=" + std::to_string(config().container().dev_size()),
                                                "uid=" + std::to_string(Spec.mount().root_uid()),
                                                "gid=" + std::to_string(Spec.mount().root_gid())});
    if (error)
        return error;

    TCred cred(Spec.mount().root_uid(), Spec.mount().root_gid());
    error = Devices.Makedevs(dev, cred);
    if (error)
        return error;
    error = Sock.SendFd(dev.Fd);
    if (error)
        return error;

    if (Spec.mount().inside_userns())
        return SendProcSysMounts(WaitPidFd, Sock);
    return OK;
}

static TError MakeLockedMountTree(const TPidFd &task, TMountFd &tree) {
    TNamespaceFd host;
    auto error = host.Open("/proc/thread-self/ns/mnt");
    if (error)
        return error;

    if (unshare(CLONE_FS))
        return TError::System("Unshare filesystem context");
    error = task.SetNs(CLONE_NEWNS);
    if (error)
        return error;

    // Copying across user namespace owners locks the inherited mount flags.
    if (unshare(CLONE_NEWNS))
        error = TError::System("Copy task mounts in host user namespace");
    else
        error = tree.Clone(TFile(), "/", true);

    PORTO_ASSERT(!host.SetNs(CLONE_NEWNS));
    return error;
}

static TError LockTaskMounts(const TPidFd &task, const TUnixSocket &sock) {
    TMountFd tree;
    auto error = MakeLockedMountTree(task, tree);
    if (error)
        return error;
    return sock.SendFd(tree.Fd);
}

static int AddFd(std::vector<int> &fds, int fd) {
    if (fd < 0)
        return -1;
    fds.push_back(fd);
    return fds.size() - 1;
}

TError TTaskEnv::Launch(TTask &task) {
    TUnixSocket peer;
    auto error = TUnixSocket::SocketPair(Sock, peer);
    if (error)
        return error;
    const char *argv[] = {"/proc/self/exe", "run", nullptr};
    error = task.Spawn(argv, peer.Fd, TaskSocketFd);
    peer.Close();
    return error;
}

TError TTaskEnv::ReceiveTaskPid(TPidFd &pidFd, pid_t &taskPid) {
    if (pidFd)
        return TError("Already received task pidfd");
    auto error = Sock.RecvPidFd(pidFd);
    if (error)
        return error;
    auto pid = pidFd.GetPid();
    if (pid <= 0)
        return TError("No pid for task");
    taskPid = pid;
    return OK;
}

TError TTaskEnv::HandleTaskMessage(TaskMsg code, TError &childError) {
    switch (code) {
    case TaskMsg::Error: {
        childError = Sock.RecvError();
        auto error = Sock.SendZero();
        return childError ? childError : error;
    }
    case TaskMsg::WaitPid: {
        if (WaitPidFd)
            return TError("Duplicate WaitPidFd");
        return ReceiveTaskPid(WaitPidFd, WaitTask.Pid);
    }
    case TaskMsg::SetupUserMapping: {
        if (!WaitPidFd)
            return TError("WaitPidFd is not ready");

        TFile proc;
        auto error = WaitPidFd.OpenProcFd(proc);
        if (error)
            return error;
        error = TCred(Spec.mount().root_uid(), Spec.mount().root_gid()).SetupMapping(proc);
        if (error)
            return error;
        return Sock.SendZero();
    }
    case TaskMsg::SetupNetwork: {
        int fd;
        auto error = Sock.RecvFd(fd, MSG_CMSG_CLOEXEC);
        if (error)
            return error;

        error = SetupNetwork(TNamespaceFd(fd));
        if (error)
            return error;
        return Sock.SendZero();
    }
    case TaskMsg::TaskPid: {
        if (TaskPidFd)
            return TError("Duplicate TaskPidFd");

        auto error = ReceiveTaskPid(TaskPidFd, Task.Pid);
        if (error)
            return error;
        TFile proc;
        error = TaskPidFd.OpenProcFd(proc);
        if (error)
            return error;
        TaskVPid = GetProcVPid(proc);
        return TaskVPid <= 0 ? TError("No vpid for task") : OK;
    }
    case TaskMsg::MakeMounts: {
        return SendMounts();
    }
    case TaskMsg::ConfigureChild: {
        if (!WaitPidFd)
            return TError("WaitPidFd is not ready");
        auto error = Ulimit.Apply(WaitTask.Pid);
        if (error)
            return error;
        error = SetTaskSysctl(Spec, WaitPidFd);
        if (error)
            return error;
        return Sock.SendZero();
    }
    case TaskMsg::LockMounts:
        if (!WaitPidFd)
            return TError("WaitPidFd is not ready");
        return LockTaskMounts(WaitPidFd, Sock);
    default:
        return TError("Unknown message code from portorun: {}", int(code));
    }
}

TError TTaskEnv::CommunicateChild() {
    std::vector<int> fds;
    for (const auto &pin: StreamPins)
        fds.push_back(pin.Fd);
    if (NetFd)
        Spec.set_net_fd(AddFd(fds, NetFd.GetFd()));
    if (PidFd)
        Spec.set_pid_fd(AddFd(fds, PidFd.PidFd.Fd));
    Spec.set_init_fd(AddFd(fds, PortoInit.Fd));
    Spec.set_log_fd(AddFd(fds, LogFile.Fd));

    auto error = SendTask(Sock, Spec, fds);
    if (error)
        return error;

    TError childError("Child did not send OK");
    while (true) {
        int value;
        error = Sock.RecvInt(value);
        if (error == EError::NoValue)
            break;
        if (error) {
            if (error.Errno == EWOULDBLOCK)
                Statistics->StartTimeouts++;
            return error;
        }
        error = HandleTaskMessage(TaskMsg(value), childError);
        if (error)
            return error;
    }
    if (!WaitPidFd || !TaskPidFd)
        return TError("Child did not send pidfd");
    return childError;
}

TError TTaskEnv::SpawnTask() {
    TTask runner;
    auto error = Launch(runner);
    if (error)
        goto cleanup;

    error = CommunicateChild();

cleanup:
    Sock.Close();
    if (error && runner.Pid)
        runner.Kill(SIGKILL);
    if (runner.Pid) {
        auto waitError = runner.Wait();
        if (!error)
            error = waitError;
    }
    if (error) {
        L("Task start failed: {}", error);
        if (WaitPidFd)
            WaitPidFd.Kill(SIGKILL);
        if (TaskPidFd)
            TaskPidFd.Kill(SIGKILL);
        Task.Pid = TaskVPid = WaitTask.Pid = 0;
    }
    return error;
}
