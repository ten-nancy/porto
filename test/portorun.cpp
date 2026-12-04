// Standalone private startup protocol tests. No daemon connection or reload.
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "common.hpp"
#include "config.hpp"
#include "rpc.pb.h"
#include "src/filesystem.hpp"
#include "src/task.hpp"
#include "util/log.hpp"

using std::string;
using std::vector;
static string Binary, Self, Init;
static bool CloseStdio, HideProc;
#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::cerr << __LINE__ << ": " << #expr << " (errno " << errno << ")\n"; \
            exit(1);                                                                \
        }                                                                           \
    } while (0)

static string Read(const string &path) {
    std::ifstream input(path);
    CHECK(input.good());
    return string(std::istreambuf_iterator<char>(input), {});
}

static string Link(const string &path) {
    char data[PATH_MAX];
    auto size = readlink(path.c_str(), data, sizeof(data));
    CHECK(size >= 0 && size < (ssize_t)sizeof(data));
    return string(data, size);
}

static string Proc(pid_t pid) {
    return "/proc/" + std::to_string(pid);
}

struct TTemp {
    string Path;
    TTemp() {
        char path[] = "/tmp/portorun-test-XXXXXX";
        CHECK(mkdtemp(path));
        Path = path;
    }
    ~TTemp() {
        // Only the host-side stream and work directory can exist outside private mounts.
        unlink((Path + "/stdout").c_str());
        rmdir((Path + "/work").c_str());
        rmdir(Path.c_str());
    }
};

struct TFd {
    int Fd;
    explicit TFd(int fd)
        : Fd(fd)
    {
        CHECK(fd >= 0);
    }
    ~TFd() {
        close(Fd);
    }
    TFd(const TFd &) = delete;
    TFd &operator=(const TFd &) = delete;
};

static int Temporary() {
    char path[] = "/tmp/portorun-output-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK(!unlink(path));
    return fd;
}

static string Output(int fd) {
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    string data;
    char buffer[4096];
    ssize_t size;
    while ((size = read(fd, buffer, sizeof(buffer))) > 0)
        data.append(buffer, size);
    CHECK(size == 0);
    return data;
}

static void Write(int fd, const void *data, size_t size) {
    while (size) {
        auto count = send(fd, data, size, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR)
            continue;
        CHECK(count > 0);
        data = static_cast<const char *>(data) + count;
        size -= count;
    }
}

struct TResponse {
    vector<int> Errors;
    string Text;
    string Network;
    TTask WaitTask, Task;
    pid_t TaskVPid = 0;
    std::map<pid_t, int> Statuses;
    pid_t Runner;
};

static void Receive(TTaskEnv &env, TResponse &result) {
    env.SetupNetwork = [&result](const TNamespaceFd &net) {
        CHECK(result.WaitTask.Pid > 0 && !result.Task.Pid);
        CHECK(result.Network.empty());
        result.Network = Link("/proc/self/fd/" + std::to_string(net.GetFd()));
        CHECK(result.Network == Link(Proc(result.WaitTask.Pid) + "/ns/net"));
        return OK;
    };
    for (;;) {
        int value;
        auto error = env.Sock.RecvInt(value);
        if (error == EError::NoValue)
            return;
        CHECK(!error);
        auto code = TaskMsg(value);
        if (code == TaskMsg::WaitPid)
            CHECK(!result.Task.Pid);
        if (code == TaskMsg::TaskPid) {
            CHECK(result.WaitTask.Pid > 0);
            CHECK(env.Spec.has_net_fd() || !result.Network.empty());
        }
        TError childError;
        error = env.HandleTaskMessage(code, childError);
        if (code == TaskMsg::Error) {
            result.Errors.push_back(childError.Error);
            result.Text = childError.Text;
            CHECK(childError || (!childError.Errno && result.Text.empty()));
        }
        CHECK(!error || childError);
        if (childError)
            return;
    }
}

static pid_t Launch(TUnixSocket &socket) {
    TUnixSocket child;
    CHECK(!TUnixSocket::SocketPair(socket, child));
    timeval timeout{10, 0};
    CHECK(!setsockopt(socket.Fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid)
        return pid;
    CHECK(dup2(child.Fd, TaskSocketFd) == TaskSocketFd);
    CHECK(!fcntl(TaskSocketFd, F_SETFD, 0));
    TFile::CloseAllExcept({STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, TaskSocketFd});
    if (CloseStdio)
        for (int fd = 0; fd < 3; ++fd)
            close(fd);
    if (HideProc) {
        CHECK(!unshare(CLONE_NEWNS));
        CHECK(!mount("tmpfs", "/proc", "tmpfs", 0, "mode=755"));
    }
    char *args[] = {const_cast<char *>(Binary.c_str()), const_cast<char *>("run"), nullptr};
    char *env[] = {nullptr};
    execve(Binary.c_str(), args, env);
    _exit(127);
}

static TDevices DefaultDevices() {
    TDevices devices;
    devices.Devices.emplace_back("/dev/null", makedev(1, 3));
    return devices;
}

static TResponse Exchange(const runtime::TTaskSpec &spec, const vector<int> &fds = {},
                          const TDevices &devices = DefaultDevices()) {
    TResponse result;
    TTaskEnv env(result.WaitTask, result.Task, result.TaskVPid);
    env.Spec = spec;
    env.Devices = devices;
    result.Runner = Launch(env.Sock);
    CHECK(!SendTask(env.Sock, spec, fds));
    Receive(env, result);
    return result;
}

static void Reap(TResponse &result) {
    int status;
    pid_t pid;
    do {
        pid = waitpid(-1, &status, 0);
        CHECK(pid > 0);
        result.Statuses[pid] = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    } while (!result.Statuses.count(result.Runner) ||
             (result.WaitTask.Pid && !result.Statuses.count(result.WaitTask.Pid)));
}

static TResponse Run(const runtime::TTaskSpec &spec, const vector<int> &fds = {}) {
    auto result = Exchange(spec, fds);
    Reap(result);
    return result;
}

static void Success(const TResponse &result, int status = 0) {
    CHECK(result.Errors == vector<int>{0});
    CHECK(result.WaitTask.Pid > 0 && result.Task.Pid > 0);
    CHECK(result.Statuses.at(result.WaitTask.Pid) == status);
    for (auto entry: result.Statuses)
        CHECK(entry.second == 0 || entry.first == result.WaitTask.Pid);
}

static void Stop(TResponse &result) {
    CHECK(!kill(result.WaitTask.Pid, SIGKILL));
    Reap(result);
    Success(result, -SIGKILL);
}

static runtime::TTaskSpec Spec(const vector<string> &argv = {"/bin/true"}) {
    runtime::TTaskSpec spec;
    spec.set_name("portorun-test");
    spec.set_id(1);
    spec.set_uid(0);
    spec.set_gid(0);
    spec.set_login_uid(UINT_MAX);
    spec.set_command_argv(true);
    for (auto &arg: argv)
        spec.add_argv(arg);
    // Explicit proto defaults, including required fields, without reflection.
    auto mount = spec.mutable_mount();
    mount->set_cwd("/");
    mount->set_root("/");
    mount->set_root_ro(false);
    mount->set_bind_porto_sock(false);
    mount->set_isolate_run(false);
    mount->set_run_size(1024 * 1024);
    mount->set_systemd("");
    mount->set_bind_uid(0);
    mount->set_bind_gid(0);
    mount->set_mount_cgroup_fs(false);
    mount->set_rw_cgroup_fs(false);
    mount->set_cgroup2(false);
    mount->set_hugetlb(false);
    mount->set_enable_tracefs(false);
    mount->set_devpts_max(4);
    for (int i = 0; i < 3; ++i)
        spec.add_streams()->set_source(runtime::TStreamSpec::Null);
    return spec;
}

static void Redirect(runtime::TTaskSpec &spec, int stream, int pin) {
    spec.mutable_streams(stream)->set_source(runtime::TStreamSpec::Redirect);
    spec.mutable_streams(stream)->set_pin(pin);
}

static string Capture(runtime::TTaskSpec spec, vector<int> fds = {}) {
    TFd output(Temporary());
    Redirect(spec, 1, fds.size());
    fds.push_back(output.Fd);
    Success(Run(spec, fds));
    return Output(output.Fd);
}

static runtime::TTaskSpec Probe(const string &mode) {
    return Spec({Self, "--probe", mode});
}

static string MountState() {
    std::istringstream info(Read("/proc/self/mountinfo"));
    string line, result = Link("/proc/self/ns/mnt") + "\n";
    while (std::getline(info, line)) {
        std::istringstream fields(line);
        string field;
        for (int i = 0; i < 5; ++i)
            fields >> field;
        if (field == "/" || field == "/proc" || field == "/proc/sys" || field == "/sys" || field == "/sys/fs/cgroup")
            result += line + "\n";
    }
    return result;
}

static bool ReadOnly(const string &path) {
    struct statvfs info;
    CHECK(!statvfs(path.c_str(), &info));
    return info.f_flag & ST_RDONLY;
}

static void Credentials() {
    gid_t groups[16];
    int size = getgroups(16, groups);
    CHECK(size == 2);
    std::sort(groups, groups + size);
    std::cout << getuid() << ' ' << getgid() << ' ' << groups[0] << ' ' << groups[1] << ' ' << umask(0) << '\n';
    std::istringstream status(Read("/proc/self/status"));
    string line;
    while (std::getline(status, line))
        if (line.compare(0, 7, "CapEff:") == 0 || line.compare(0, 7, "CapBnd:") == 0)
            std::cout << line << '\n';
}

static void Descriptors() {
    auto directory = opendir("/proc/self/fd");
    CHECK(directory);
    vector<int> fds;
    while (auto entry = readdir(directory)) {
        if (entry->d_name[0] == '.')
            continue;
        int fd = atoi(entry->d_name);
        if (fd != dirfd(directory))
            fds.push_back(fd);
    }
    CHECK(!closedir(directory));
    std::sort(fds.begin(), fds.end());
    for (int fd: fds)
        std::cout << fd << '\n';
}

static int Payload(const string &mode) {
    if (mode == "pid")
        std::cout << getpid() << '\n';
    else if (mode == "net")
        std::cout << Link("/proc/self/ns/net") << '\n';
    else if (mode == "seccomp") {
        errno = 0;
        long result = syscall(SYS_getppid);
        std::cout << result << ' ' << errno << '\n';
    } else if (mode == "mount") {
        std::istringstream stat(Read("/proc/self/stat"));
        int pid;
        stat >> pid;
        std::cout << getpid() << ' ' << pid << ' ' << ReadOnly("/proc/sys") << ' ' << ReadOnly("/sys") << '\n';
    } else if (mode == "creds")
        Credentials();
    else if (mode == "fds")
        Descriptors();
    else
        CHECK(false);
    return 0;
}

static void TrueTest() {
    Success(Run(Spec()));
}

static void StatisticsTest() {
    TFd file(open(PORTOD_STAT_FILE, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    CHECK(!ftruncate(file.Fd, sizeof(TStatistics)));
    auto stats =
        static_cast<TStatistics *>(mmap(nullptr, sizeof(TStatistics), PROT_READ | PROT_WRITE, MAP_SHARED, file.Fd, 0));
    CHECK(stats != MAP_FAILED);
    stats->Errors = 7;
    stats->LogLines = 11;

    TFd log(Temporary());
    auto spec = Spec();
    spec.set_log_fd(0);
    spec.set_resctrl_group("portorun-test-missing-" + std::to_string(getpid()));
    CHECK(access(("/sys/fs/resctrl/" + spec.resctrl_group()).c_str(), F_OK) < 0 && errno == ENOENT);
    Success(Run(spec, {log.Fd}));

    auto text = Output(log.Fd);
    CHECK(text.find("Failed attach to resctrl") != string::npos);
    CHECK(stats->Errors == 8);
    CHECK(stats->LogLines == 11 + static_cast<uint64_t>(std::count(text.begin(), text.end(), '\n')));
    CHECK(stats->LogBytes == text.size());
    CHECK(!munmap(stats, sizeof(TStatistics)));
}

static void ExitTest() {
    for (auto command: {"exit 130", "kill -TERM $$"}) {
        auto result = Run(Spec({"/bin/sh", "-c", command}));
        Success(result, command[0] == 'e' ? 130 : -SIGTERM);
        CHECK(result.WaitTask.Pid == result.Task.Pid);
    }
}

static void SeccompTest() {
    auto spec = Probe("seccomp");
    spec.mutable_seccomp()->mutable_default_action()->set_action(seccomp::Allow);
    auto rule = spec.mutable_seccomp()->add_rules();
    rule->set_syscall("getppid");
    rule->mutable_action()->set_action(seccomp::Errno);
    rule->mutable_action()->set_value(EPERM);
    CHECK(Capture(spec) == "-1 1\n");
}

static void QuadroTest() {
    auto spec = Spec({"/bin/sh", "-c", "exit 23"});
    spec.set_isolate(true);
    spec.set_quadro_fork(true);
    spec.set_init_fd(0);
    spec.set_init_cap_bound(1 << 5);
    TFd init(open(Init.c_str(), O_RDONLY));
    auto result = Run(spec, {init.Fd});
    Success(result, 23);
    CHECK(result.WaitTask.Pid != result.Task.Pid);
}

static void LowTest() {
    CloseStdio = true;
    auto spec = Spec({"/bin/sh", "-c", "printf payload; printf error >&2; exit 29"});
    spec.set_isolate(true);
    spec.set_quadro_fork(true);
    spec.set_init_fd(0);
    spec.set_init_cap_bound(1 << 5);
    spec.set_log_fd(1);
    spec.set_operation_id("deadbeef");
    Redirect(spec, 1, 2);
    Redirect(spec, 2, 3);
    TFd init(open(Init.c_str(), O_RDONLY)), log(Temporary()), out(Temporary()), err(Temporary());
    Success(Run(spec, {init.Fd, log.Fd, out.Fd, err.Fd}), 29);
    CHECK(Output(out.Fd) == "payload");
    CHECK(Output(err.Fd) == "error");
    CHECK(Output(log.Fd).find("][deadbeef]:") != string::npos);
    CHECK(Output(log.Fd).find("Exec") != string::npos);
}

static void MetaTest() {
    auto spec = Spec();
    spec.set_meta(true);
    spec.set_init_fd(0);
    TFd init(open(Init.c_str(), O_RDONLY));
    auto result = Exchange(spec, {init.Fd});
    struct stat actual, expected;
    CHECK(!stat((Proc(result.Task.Pid) + "/exe").c_str(), &actual));
    CHECK(!stat(Init.c_str(), &expected));
    CHECK(actual.st_ino == expected.st_ino && actual.st_dev == expected.st_dev);
    Stop(result);
}

static void IsolateTest() {
    auto spec = Probe("pid");
    spec.set_isolate(true);
    CHECK(Capture(spec) == "1\n");
}

static void MountTest() {
    auto before = MountState();
    auto spec = Probe("mount");
    spec.set_isolate(true);
    spec.set_new_mount_ns(true);
    CHECK(Capture(spec) == "1 1 1 1\n");
    CHECK(MountState() == before);
}

static void DeviceNodeSymlinkTest() {
    CHECK(!mkdir("/run/dev", 0755));
    CHECK(!mknod("/run/outside", S_IFCHR | 0600, makedev(1, 3)));
    struct stat before, after;
    CHECK(!stat("/run/outside", &before));
    TFile dev;
    CHECK(!dev.OpenDir("/run/dev"));
    TDevice node("/dev/null", makedev(1, 3));
    node.Mode = S_IFCHR | 0640;
    node.Uid = 1234;
    node.Gid = 5678;

    for (auto target: {"/run/outside", "../outside", "/run/missing"}) {
        CHECK(!symlink(target, "/run/dev/null"));
        CHECK(node.Makedev(dev, TCred(0, 0)));
        CHECK(!stat("/run/outside", &after));
        CHECK(after.st_ino == before.st_ino && after.st_rdev == before.st_rdev);
        CHECK(after.st_mode == before.st_mode);
        CHECK(after.st_uid == before.st_uid && after.st_gid == before.st_gid);
        CHECK(!lstat("/run/dev/null", &after));
        CHECK(S_ISLNK(after.st_mode));
        CHECK(after.st_uid == 0 && after.st_gid == 0);
        CHECK(!unlink("/run/dev/null"));
    }
    CHECK(access("/run/missing", F_OK) < 0 && errno == ENOENT);
}

static void DeviceNodeUpdateTest() {
    CHECK(!mkdir("/run/dev", 0755));
    TFile dev;
    CHECK(!dev.OpenDir("/run/dev"));
    TDevice node("/dev/sub/node", makedev(1, 3));
    node.Mode = S_IFCHR | 0640;
    node.Uid = 1234;
    node.Gid = 5678;
    CHECK(!node.Makedev(dev, TCred(0, 0)));
    struct stat info;
    CHECK(!stat("/run/dev/sub/node", &info));
    CHECK(info.st_mode == node.Mode && info.st_rdev == node.Node);
    CHECK(info.st_uid == node.Uid && info.st_gid == node.Gid);

    node.Mode = S_IFCHR | 0600;
    node.Uid = 4321;
    node.Gid = 1234;
    CHECK(!node.Makedev(dev, TCred(0, 0)));
    CHECK(!stat("/run/dev/sub/node", &info));
    CHECK(info.st_mode == node.Mode && info.st_rdev == node.Node);
    CHECK(info.st_uid == node.Uid && info.st_gid == node.Gid);
    CHECK(!TDevice::Remove(dev, node.PathInside));
    CHECK(access("/run/dev/sub/node", F_OK) < 0 && errno == ENOENT);
}

static void DeviceReadonlyTest() {
    CHECK(!mkdir("/run/dev", 0755));
    TFile dev;
    CHECK(!dev.OpenDir("/run/dev"));
    TDevice node("/dev/node", makedev(1, 3));
    node.Mode = S_IFCHR | 0600;
    CHECK(!node.Makedev(dev, TCred(0, 0)));
    CHECK(!mount("/run/dev", "/run/dev", nullptr, MS_BIND, nullptr));
    CHECK(!mount(nullptr, "/run/dev", nullptr, MS_REMOUNT | MS_BIND | MS_RDONLY, nullptr));
    CHECK(!dev.OpenDir("/run/dev"));
    CHECK(!node.Makedev(dev, TCred(0, 0)));

    node.Mode = S_IFCHR | 0640;
    CHECK(node.Makedev(dev, TCred(0, 0)).Errno == EROFS);
}

static void DeviceThreadFdTest() {
    CHECK(!mkdir("/run/dev", 0755));
    TFile dev;
    CHECK(!dev.OpenDir("/run/dev"));
    TDevice node("/dev/node", makedev(1, 3));
    node.Mode = S_IFCHR | 0600;
    node.Uid = 1234;
    node.Gid = 5678;
    std::thread worker([&] {
        CHECK(!unshare(CLONE_FILES));
        CHECK(!node.Makedev(dev, TCred(0, 0)));
        node.Mode = S_IFCHR | 0640;
        CHECK(!node.Makedev(dev, TCred(0, 0)));
    });
    worker.join();
    struct stat info;
    CHECK(!stat("/run/dev/node", &info));
    CHECK(info.st_mode == node.Mode && info.st_rdev == node.Node);
    CHECK(info.st_uid == node.Uid && info.st_gid == node.Gid);
}

static void DeviceParentSymlinkTest() {
    CHECK(!mkdir("/run/dev", 0755));
    CHECK(!mkdir("/run/outside", 0755));
    TFile dev, outside;
    CHECK(!dev.OpenDir("/run/dev"));
    CHECK(!outside.Create("/run/outside/marker", O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
    CHECK(!outside.WriteAll("unchanged"));
    CHECK(!symlink("/run/outside", "/run/dev/sub"));

    TDevice node("/dev/sub/node", makedev(1, 3));
    CHECK(node.Makedev(dev, TCred(0, 0)));
    CHECK(access("/run/outside/node", F_OK) < 0 && errno == ENOENT);
    CHECK(TDevice::Remove(dev, "/dev/sub/marker"));
    CHECK(Read("/run/outside/marker") == "unchanged");

    CHECK(!unlink("/run/dev/sub"));
    CHECK(!mkdir("/run/dev/sub", 0755));
    CHECK(!symlink("/run/outside/marker", "/run/dev/sub/marker"));
    CHECK(!TDevice::Remove(dev, "/dev/sub/marker"));
    CHECK(access("/run/dev/sub/marker", F_OK) < 0 && errno == ENOENT);
    CHECK(Read("/run/outside/marker") == "unchanged");
}

static void PrepareRunDirectories(const string &root) {
    for (auto path: {"/run", "/run/portorun-service", "/run/portorun-service/nested"})
        CHECK(!mkdir((root + path).c_str(), 0755));
}

static void CheckFreshRun(const string &root) {
    CHECK(access((root + "/run/portorun-discarded").c_str(), F_OK) < 0 && errno == ENOENT);
    struct stat info;
    for (auto path: {"/run/lock", "/run/shm", "/dev/shm"}) {
        CHECK(!stat((root + path).c_str(), &info));
        CHECK(S_ISDIR(info.st_mode) && (info.st_mode & 07777) == 01777);
        CHECK(info.st_uid == 0 && info.st_gid == 0);
    }
}

static void RootTest() {
    auto before = MountState();
    auto spec = Spec();
    spec.set_meta(true);
    spec.set_isolate(true);
    spec.set_new_mount_ns(true);
    spec.set_init_fd(0);
    // RunCase mounts a private tmpfs at /run, including this test's fixtures.
    spec.mutable_mount()->set_root("/run/portorun-root");
    CHECK(!mkdir(spec.mount().root().c_str(), 0755));
    PrepareRunDirectories(spec.mount().root());
    CHECK(!mkdir("/run/parent-only", 0755));
    auto link = spec.mutable_mount()->add_symlink();
    link->set_path("/test-link");
    link->set_target("/dev/null");
    TFd init(open(Init.c_str(), O_RDONLY));
    auto result = Exchange(spec, {init.Fd});
    CHECK(result.Errors == vector<int>{0});
    string root = Proc(result.Task.Pid) + "/root";
    struct stat info;
    CHECK(!stat((root + "/dev/null").c_str(), &info));
    CHECK(S_ISCHR(info.st_mode) && info.st_rdev == makedev(1, 3));
    CHECK(Link(root + "/dev/ptmx") == "pts/ptmx");
    CHECK(Link(root + "/dev/fd") == "/proc/self/fd");
    CHECK(Link(root + "/test-link") == "dev/null");
    CHECK(Read(root + "/proc/1/status").find("Pid:\t1\n") != string::npos);
    CHECK(ReadOnly(root + "/proc/sys"));
    CheckFreshRun(root);
    CHECK(!stat((root + "/run/portorun-service").c_str(), &info));
    CHECK(S_ISDIR(info.st_mode));
    CHECK(!stat((root + "/run/portorun-service/nested").c_str(), &info));
    CHECK(S_ISDIR(info.st_mode));
    CHECK(access((root + "/run/parent-only").c_str(), F_OK) < 0 && errno == ENOENT);
    CHECK(access((spec.mount().root() + "/dev/null").c_str(), F_OK) < 0 && errno == ENOENT);
    Stop(result);
    CHECK(!access((spec.mount().root() + "/run/portorun-service/nested").c_str(), F_OK));
    CHECK(MountState() == before);
}

static void PrepareRunMounts() {
    CHECK(!mkdir("/run/shm", 01777));
    CHECK(!mount("tmpfs", "/run/shm", "tmpfs", 0, "mode=1777"));
    std::ofstream shared("/run/shm/marker");
    shared << "shared memory";
    shared.close();
    CHECK(shared.good());
    CHECK(!mkdir("/run/covered", 0755));
    CHECK(!mkdir("/run/covered/hidden", 0755));
    CHECK(!mkdir("/run/covered/hidden/child", 0755));
    CHECK(!mount("tmpfs", "/run/covered/hidden/child", "tmpfs", 0, "mode=755"));
    CHECK(!mkdir("/run/covered/link", 0755));
    CHECK(!mkdir("/run/covered/link/child", 0755));
    CHECK(!mount("tmpfs", "/run/covered/link/child", "tmpfs", 0, "mode=755"));
    CHECK(!mount("tmpfs", "/run/covered", "tmpfs", 0, "mode=755"));
    CHECK(!symlink("ignored", "/run/covered/link"));
    std::ofstream covered("/run/covered/hidden");
    covered << "covered mount";
    covered.close();
    CHECK(covered.good());
    CHECK(!mkdir("/run/covered-other", 0755));
    CHECK(!mount("tmpfs", "/run/covered-other", "tmpfs", 0, "mode=755"));
    CHECK(!mkdir("/run/portorun-service", 0755));
    CHECK(!mkdir("/run/portorun-service/nested", 0755));
    // Only the visible top of this stack should be moved.
    CHECK(!mount("tmpfs", "/run/portorun-service/nested", "tmpfs", 0, "mode=755"));
    CHECK(!mount("tmpfs", "/run/portorun-service/nested", "tmpfs", 0, "mode=755"));
    CHECK(!mkdir("/run/portorun-service/nested/child", 0755));
    CHECK(!mount("tmpfs", "/run/portorun-service/nested/child", "tmpfs", 0, "mode=755"));
    std::ofstream nested("/run/portorun-service/nested/child/marker");
    nested << "nested mount";
    nested.close();
    CHECK(nested.good());
    std::ofstream file("/run/portorun-file");
    file << "file mount";
    file.close();
    CHECK(file.good());
    CHECK(!link("/run/portorun-file", PORTO_SOCKET_PATH));
    CHECK(!mount("/run/portorun-file", "/run/portorun-file", nullptr, MS_BIND, nullptr));
    CHECK(!mount(nullptr, "/run/portorun-file", nullptr, MS_BIND | MS_REMOUNT | MS_RDONLY, nullptr));
    std::ofstream marker("/run/portorun-service/nested/marker");
    marker << "parent mount";
    marker.close();
    CHECK(marker.good());
    std::ofstream discarded("/run/portorun-discarded");
    discarded << "not a mount";
    discarded.close();
    CHECK(discarded.good());
}

static void FreshRunTest(bool unbindable) {
    auto before = MountState();
    CHECK(!mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777"));
    CHECK(!mkdir("/tmp/parent-only", 0755));
    PrepareRunMounts();
    if (unbindable) {
        CHECK(!mount(PORTO_SOCKET_PATH, PORTO_SOCKET_PATH, nullptr, MS_BIND, nullptr));
        CHECK(!mount(nullptr, PORTO_SOCKET_PATH, nullptr, MS_UNBINDABLE, nullptr));
        CHECK(!mount(nullptr, "/run/portorun-service/nested", nullptr, MS_UNBINDABLE, nullptr));
        CHECK(!mount(nullptr, "/run", nullptr, MS_UNBINDABLE, nullptr));
    }
    auto spec = Spec();
    spec.set_meta(true);
    spec.set_isolate(true);
    spec.set_new_mount_ns(true);
    spec.set_init_fd(0);
    spec.mutable_mount()->set_isolate_run(true);
    spec.mutable_mount()->set_bind_porto_sock(true);
    TFd init(open(Init.c_str(), O_RDONLY));
    auto result = Exchange(spec, {init.Fd});
    CHECK(result.Errors == vector<int>{0});
    const string root = Proc(result.Task.Pid) + "/root";
    CheckFreshRun(root);
    CHECK(Read(root + PORTO_SOCKET_PATH) == "file mount");
    CHECK(TPath("/dev").IsSameInode(root + "/dev"));
    CHECK(TPath("/dev/pts").IsSameInode(root + "/dev/pts"));
    CHECK(TPath("/tmp").IsSameInode(root + "/tmp"));
    CHECK(!access((root + "/tmp/parent-only").c_str(), F_OK));
    CHECK(TPath("/run/covered-other").IsSameInode(root + "/run/covered-other"));
    CHECK(Read(root + "/run/portorun-service/nested/marker") == "parent mount");
    CHECK(Read(root + "/run/portorun-service/nested/child/marker") == "nested mount");
    CHECK(Read(root + "/run/portorun-file") == "file mount");
    CHECK(ReadOnly(root + "/run/portorun-file"));
    CHECK(Read(root + "/run/covered/hidden") == "covered mount");
    CHECK(Link(root + "/run/covered/link") == "ignored");
    CHECK(Read(root + "/run/shm/marker") == "shared memory");
    CHECK(access((root + "/dev/shm/marker").c_str(), F_OK) < 0 && errno == ENOENT);
    CHECK(!TPath(root + "/run/shm").IsSameInode(root + "/dev/shm"));
    CHECK(TPath("/run/portorun-file").IsSameInode(root + "/run/portorun-file"));
    CHECK(!TPath("/run").IsSameInode(root + "/run"));
    Stop(result);
    CHECK(Read("/run/portorun-service/nested/marker") == "parent mount");
    CHECK(Read("/run/portorun-discarded") == "not a mount");
    if (unbindable) {
        TMountFd source;
        auto error = source.Clone(TFile(), "/run/portorun-service/nested", false);
        CHECK(error.Errno == EINVAL);
    }
    CHECK(MountState() == before);
}

static void CheckInheritedRun() {
    const bool runShm = TPath("/run/shm").Exists();
    CHECK(!SetMountAttr(TFile(), "/dev/shm", {MOUNT_ATTR_RDONLY, 0, 0}, false));
    auto spec = Spec();
    spec.set_meta(true);
    spec.set_new_mount_ns(true);
    spec.set_init_fd(0);
    spec.mutable_mount()->set_bind_porto_sock(true);
    TFd init(open(Init.c_str(), O_RDONLY));
    auto result = Exchange(spec, {init.Fd});
    CHECK(result.Errors == vector<int>{0});
    const string root = Proc(result.Task.Pid) + "/root";
    CHECK(TPath("/run").IsSameInode(root + "/run"));
    CHECK(TPath("/dev/shm").IsSameInode(root + "/dev/shm"));
    CHECK(Read(root + "/dev/shm/marker") == Read("/dev/shm/marker"));
    if (TPath("/dev/shm/nested").Exists())
        CHECK(TPath("/dev/shm/nested").IsSameInode(root + "/dev/shm/nested"));
    CHECK(ReadOnly(root + "/dev/shm"));
    struct statvfs parent, child;
    CHECK(!statvfs("/dev/shm", &parent));
    CHECK(!statvfs((root + "/dev/shm").c_str(), &child));
    CHECK(parent.f_flag == child.f_flag);
    if (runShm) {
        CHECK(Read(root + "/run/shm/marker") == Read("/run/shm/marker"));
        CHECK(TPath("/run/shm").IsSameInode(root + "/run/shm"));
    } else
        CHECK(access((root + "/run/shm").c_str(), F_OK) < 0 && errno == ENOENT);
    CHECK(Read(root + "/run/portorun-discarded") == "not a mount");
    CHECK(Read(root + "/run/portorun-service/nested/child/marker") == "nested mount");
    CHECK(Read(root + "/run/portorun-file") == "file mount");
    Stop(result);
}

static void InheritedRunTest() {
    PrepareRunMounts();
    CHECK(!mount("tmpfs", "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME, "mode=1777"));
    std::ofstream marker("/dev/shm/marker");
    marker << "dev shared memory";
    marker.close();
    CHECK(marker.good());
    CHECK(!mkdir("/dev/shm/nested", 0755));
    CHECK(!mount("tmpfs", "/dev/shm/nested", "tmpfs", 0, "mode=755"));
    CHECK(!mount(nullptr, "/dev/shm/nested", nullptr, MS_UNBINDABLE, nullptr));
    CHECK(!mount(nullptr, "/dev/shm", nullptr, MS_UNBINDABLE, nullptr));
    CHECK(!mount(nullptr, "/run", nullptr, MS_UNBINDABLE, nullptr));
    CheckInheritedRun();
}

static void InheritedDevShmTest(bool link) {
    PrepareRunMounts();
    CHECK(!mount("/run/shm", "/dev/shm", nullptr, MS_BIND, nullptr));
    CHECK(!umount2("/run/shm", MNT_DETACH));
    CHECK(!rmdir("/run/shm"));
    if (link)
        CHECK(!symlink("/dev/shm", "/run/shm"));
    CheckInheritedRun();
}

static void DirectoryNoSpaceTest() {
    CHECK(!mount("tmpfs", "/run", "tmpfs", 0, "nr_inodes=1"));
    TFile run;
    CHECK(!run.OpenDir("/run"));
    auto error = run.MkdirAt("service", 0755);
    CHECK(error.Errno == ENOSPC);
    CHECK(error == EError::NoSpace);
}

static void AlternateRootRunTest() {
    CHECK(!mkdir("/run/image", 0755));
    CHECK(!mkdir("/run/image/tmp", 01777));
    CHECK(!mkdir("/run/image/run", 0755));
    CHECK(!mount("tmpfs", "/run/image/run", "tmpfs", 0, "mode=755"));
    CHECK(!mkdir("/run/image/run/mount", 0755));
    CHECK(!mount("tmpfs", "/run/image/run/mount", "tmpfs", 0, "mode=755"));
    std::ofstream marker("/run/image/run/mount/marker");
    marker << "image mount";
    marker.close();
    CHECK(marker.good());

    TMountNamespace mnt;
    mnt.Root = "/run/image";
    mnt.IsolateRun = true;
    mnt.RunSize = 1024 * 1024;
    TFile root, dev;
    TMountFd socket;
    CHECK(!root.OpenDir(mnt.Root));
    CHECK(!dev.OpenDir("/dev"));
    CHECK(!mnt.RemountRun(root, dev, socket));
    CHECK(Read("/run/image/run/mount/marker") == "image mount");
}

// RunCase isolates both mount targets; retain the input tree to test MountRun itself.
static TError RemountRun() {
    TMountNamespace mnt;
    mnt.Root = "/run";
    mnt.RunSize = 1024 * 1024;
    TMountFd root, socket;
    TFile dev;
    CHECK(!root.OpenDir("/run"));
    CHECK(!dev.OpenDir("/dev"));
    std::vector<string> paths;
    CHECK(!root.ReadDirectory(paths));
    CHECK(!root.MkdirAt("run", 0755));
    for (const auto &path: paths)
        CHECK(!root.RenameAt(path, TPath("run") / path));
    CHECK(!chdir("/"));
    umask(0);
    auto error = mnt.MountRun(root, dev, socket);
    if (error)
        return error;
    error = root.OpenDirAt(root, "run");
    if (error)
        return error;
    return root.Move(TFile(), "/run");
}

static void RunHierarchyTest() {
    umask(0);
    CHECK(!mkdir("/run/service", 0750));
    CHECK(!mkdir("/run/service/nested", 0710));
    CHECK(!chown("/run/service/nested", 1234, 5678));
    struct stat before, after;
    CHECK(!stat("/run/service/nested", &before));
    TFd marker(open("/run/service/nested/state", O_WRONLY | O_CREAT | O_EXCL, 0600));
    CHECK(!mkfifo("/run/service/fifo", 0600));
    CHECK(!symlink("service", "/run/link"));
    CHECK(!symlink("missing", "/run/dangling"));
    CHECK(!RemountRun());

    CHECK(!stat("/run/service", &after));
    CHECK(S_ISDIR(after.st_mode) && (after.st_mode & 07777) == 0750);
    CHECK(!stat("/run/service/nested", &after));
    CHECK(after.st_mode == before.st_mode);
    CHECK(after.st_uid == before.st_uid && after.st_gid == before.st_gid);
    CHECK(after.st_dev != before.st_dev);
    for (auto path: {"/run/service/nested/state", "/run/service/fifo", "/run/link", "/run/dangling"})
        CHECK(lstat(path, &after) < 0 && errno == ENOENT);
}

static void RunDirectoryModesTest() {
    const std::pair<mode_t, mode_t> modes[] = {{0777, 0775}, {01777, 01777}, {0770, 0770}};
    umask(0);
    for (auto mode: modes)
        CHECK(!mkdir(("/run/mode-" + std::to_string(mode.first)).c_str(), mode.first));
    CHECK(!RemountRun());
    for (auto mode: modes) {
        struct stat info;
        CHECK(!stat(("/run/mode-" + std::to_string(mode.first)).c_str(), &info));
        CHECK(S_ISDIR(info.st_mode) && (info.st_mode & 07777) == mode.second);
    }
}

static void RunSetgidTest() {
    CHECK(!mkdir("/run/setgid", 0700));
    CHECK(!chown("/run/setgid", 1234, 5678));
    CHECK(!chmod("/run/setgid", 02770));
    CHECK(!RemountRun());
    struct stat info;
    CHECK(!stat("/run/setgid", &info));
    CHECK(S_ISDIR(info.st_mode) && (info.st_mode & 07777) == 02770);
    CHECK(info.st_uid == 1234 && info.st_gid == 5678);
}

static void RunSpecialDirectoriesTest() {
    for (auto path: {"/run/lock", "/run/shm"}) {
        CHECK(!mkdir(path, 0700));
        CHECK(!chown(path, 1234, 5678));
        CHECK(!mkdir((string(path) + "/old").c_str(), 0700));
    }
    CHECK(!RemountRun());
    CheckFreshRun("");
    struct stat run, dev;
    CHECK(!stat("/run/shm", &run));
    CHECK(!stat("/dev/shm", &dev));
    CHECK(run.st_dev == dev.st_dev && run.st_ino == dev.st_ino);
    for (auto path: {"/run/lock/old", "/run/shm/old"})
        CHECK(lstat(path, &run) < 0 && errno == ENOENT);
}

static void RunDirectoryLimitTest() {
    for (unsigned i = 0; i < 99; ++i)
        CHECK(!mkdir(("/run/dir-" + std::to_string(i)).c_str(), 0755));
    CHECK(!RemountRun());
    struct stat info;
    for (unsigned i = 0; i < 99; ++i) {
        CHECK(!stat(("/run/dir-" + std::to_string(i)).c_str(), &info));
        CHECK(S_ISDIR(info.st_mode));
    }
}

static void RunDirectoryThresholdTest() {
    for (unsigned i = 0; i < 100; ++i)
        CHECK(!mkdir(("/run/dir-" + std::to_string(i)).c_str(), 0755));
    auto error = RemountRun();
    CHECK(error && error.Text.find("Too many subdirectories in /run") != string::npos);
}

static void RunNestedBoundaryTest() {
    CHECK(!mkdir("/run/service", 0755));
    for (unsigned i = 0; i < 98; ++i)
        CHECK(!mkdir(("/run/service/dir-" + std::to_string(i)).c_str(), 0755));
    CHECK(!RemountRun());
    struct stat info;
    for (unsigned i = 0; i < 98; ++i) {
        CHECK(!stat(("/run/service/dir-" + std::to_string(i)).c_str(), &info));
        CHECK(S_ISDIR(info.st_mode));
    }
}

static void RunNestedLimitTest() {
    CHECK(!mkdir("/run/service", 0755));
    for (unsigned i = 0; i < 99; ++i)
        CHECK(!mkdir(("/run/service/dir-" + std::to_string(i)).c_str(), 0755));
    auto error = RemountRun();
    CHECK(error && error.Text.find("Too many subdirectories in /run") != string::npos);
}

static void RunSpecialLimitTest() {
    for (unsigned i = 0; i < 98; ++i)
        CHECK(!mkdir(("/run/dir-" + std::to_string(i)).c_str(), 0755));
    CHECK(!mkdir("/run/lock", 0700));
    CHECK(!mkdir("/run/shm", 0700));
    auto error = RemountRun();
    CHECK(error && error.Text.find("Too many subdirectories in /run") != string::npos);
}

static void PrepareInheritedDev() {
    // All mounts are private to RunCase; keep null available to the launcher.
    CHECK(!mount("tmpfs", "/dev", "tmpfs", 0, "mode=755"));
    CHECK(!mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3)));
    std::ofstream marker("/dev/portorun-inherited");
    marker << "parent device tree";
    marker.close();
    CHECK(marker.good());
}

static void DevTest(bool inherit) {
    auto before = MountState();
    PrepareInheritedDev();
    auto spec = Spec();
    spec.set_meta(true);
    spec.set_isolate(true);
    spec.set_new_mount_ns(true);
    spec.set_init_fd(0);
    if (!inherit) {
        CHECK(!mkdir("/run/portorun-dev-root", 0755));
        spec.mutable_mount()->set_root("/run/portorun-dev-root");
    }
    TFd init(open(Init.c_str(), O_RDONLY));
    auto result = Exchange(spec, {init.Fd});
    CHECK(result.Errors == vector<int>{0});
    const string root = Proc(result.Task.Pid) + "/root";
    CHECK(!access((root + "/dev/null").c_str(), F_OK));
    CHECK(TPath("/dev").IsSameInode(root + "/dev") == inherit);
    if (inherit)
        CHECK(Read(root + "/dev/portorun-inherited") == "parent device tree");
    else
        CHECK(access((root + "/dev/portorun-inherited").c_str(), F_OK) < 0 && errno == ENOENT);
    CHECK(ReadOnly(root + "/proc/kcore"));
    TFd kcore(open((root + "/proc/kcore").c_str(), O_RDONLY | O_CLOEXEC));
    char byte;
    CHECK(read(kcore.Fd, &byte, 1) == 0);
    Stop(result);
    CHECK(Read("/dev/portorun-inherited") == "parent device tree");
    CHECK(!access("/dev/null", F_OK));
    CHECK(MountState() == before);
}

static void CheckPtmx(const string &root) {
    CHECK(Link(root + "/dev/ptmx") == "pts/ptmx");
    struct stat info;
    for (auto path: {"/dev/ptmx", "/dev/pts/ptmx"}) {
        CHECK(!stat((root + path).c_str(), &info));
        CHECK(S_ISCHR(info.st_mode) && info.st_rdev == makedev(5, 2));
        CHECK((info.st_mode & 07777) == 0666);
        CHECK(info.st_uid == 0 && info.st_gid == 0);
    }
}

static void PtmxTest() {
    auto spec = Spec();
    spec.set_meta(true);
    spec.set_isolate(true);
    spec.set_new_mount_ns(true);
    spec.set_init_fd(0);
    CHECK(!mkdir("/run/portorun-ptmx-root", 0755));
    spec.mutable_mount()->set_root("/run/portorun-ptmx-root");
    TFd init(open(Init.c_str(), O_RDONLY));
    auto result = Exchange(spec, {init.Fd});
    CHECK(result.Errors == vector<int>{0});
    CheckPtmx(Proc(result.Task.Pid) + "/root");
    Stop(result);
}

static void NamespaceAnchor(const string &root, int ready) {
    CHECK(!unshare(CLONE_NEWIPC | CLONE_NEWUTS | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWCGROUP | CLONE_NEWNET));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!chroot(root.c_str()));
        CHECK(!chdir(root == "/" ? "/" : "/work"));
        char byte = 'R';
        CHECK(write(ready, &byte, 1) == 1);
        close(ready);
        for (;;)
            pause();
    }
    close(ready);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    _exit(0);
}

struct TNamespaceParent {
    pid_t Anchor, Pid;
    explicit TNamespaceParent(const string &root = "/") {
        int ready[2];
        CHECK(!pipe2(ready, O_CLOEXEC));
        Anchor = fork();
        CHECK(Anchor >= 0);
        if (!Anchor) {
            close(ready[0]);
            NamespaceAnchor(root, ready[1]);
        }
        close(ready[1]);
        TFd pipe(ready[0]);
        pollfd event{pipe.Fd, POLLIN, 0};
        CHECK(poll(&event, 1, 10000) == 1);
        char byte;
        CHECK(read(pipe.Fd, &byte, 1) == 1 && byte == 'R');
        std::istringstream children(Read(Proc(Anchor) + "/task/" + std::to_string(Anchor) + "/children"));
        CHECK(bool(children >> Pid));
        CHECK(!(children >> byte));
    }
    ~TNamespaceParent() {
        kill(Pid, SIGKILL);
        int status;
        CHECK(waitpid(Anchor, &status, 0) == Anchor);
    }
};

static void SharedTest() {
    TNamespaceParent parent;
    TFd pidfd(syscall(SYS_pidfd_open, parent.Pid, 0));
    for (auto command: {"exit 130", "kill -TERM $$"}) {
        auto spec = Spec({"/bin/sh", "-c", command});
        spec.set_pid_fd(0);
        auto result = Run(spec, {pidfd.Fd});
        Success(result, command[0] == 'e' ? 130 : -SIGTERM);
        CHECK(result.WaitTask.Pid == result.Task.Pid);
    }
}

static void TripleTest() {
    TNamespaceParent parent;
    TFd pidfd(syscall(SYS_pidfd_open, parent.Pid, 0));
    auto spec = Probe("pid");
    spec.set_isolate(true);
    spec.set_pid_fd(0);
    CHECK(Capture(spec, {pidfd.Fd}) == "1\n");
}

static void CheckParentNamespaces(const TResponse &result, pid_t parent, const string &cwd) {
    for (auto kind: {"ipc", "uts", "pid", "mnt", "cgroup", "net"})
        CHECK(Link(Proc(result.Task.Pid) + "/ns/" + kind) == Link(Proc(parent) + "/ns/" + kind));
    CHECK(Link(Proc(result.WaitTask.Pid) + "/root") == "/");
    CHECK(Link(Proc(result.Task.Pid) + "/root") == "/");
    CHECK(Link(Proc(result.Task.Pid) + "/cwd") == cwd);
}

static void ParentTest() {
    TTemp directory;
    CHECK(!mkdir((directory.Path + "/work").c_str(), 0755));
    TNamespaceParent parent(directory.Path);
    TFd pidfd(syscall(SYS_pidfd_open, parent.Pid, 0)), init(open(Init.c_str(), O_RDONLY));
    TFd net(open((Proc(parent.Pid) + "/ns/net").c_str(), O_RDONLY));
    auto spec = Spec();
    spec.set_meta(true);
    spec.set_pid_fd(0);
    spec.set_init_fd(1);
    spec.set_net_fd(2);
    spec.mutable_mount()->set_cwd(".");
    auto result = Exchange(spec, {pidfd.Fd, init.Fd, net.Fd});
    CHECK(result.Errors == vector<int>{0});
    CheckParentNamespaces(result, parent.Pid, directory.Path + "/work");
    Stop(result);
}

static void NewNetworkTest() {
    TNamespaceParent parent;
    TFd pidfd(syscall(SYS_pidfd_open, parent.Pid, 0)), output(Temporary());
    auto spec = Probe("net");
    spec.set_pid_fd(0);
    Redirect(spec, 1, 1);
    auto result = Run(spec, {pidfd.Fd, output.Fd});
    Success(result);
    CHECK(result.Network != Link("/proc/self/ns/net"));
    CHECK(result.Network != Link(Proc(parent.Pid) + "/ns/net"));
    CHECK(Output(output.Fd) == result.Network + "\n");
}

static void NetworkTest() {
    TNamespaceParent parent;
    TFd pidfd(syscall(SYS_pidfd_open, parent.Pid, 0)), net(open("/proc/self/ns/net", O_RDONLY));
    CHECK(Link(Proc(parent.Pid) + "/ns/net") != Link("/proc/self/ns/net"));
    auto spec = Probe("net");
    spec.set_pid_fd(0);
    spec.set_net_fd(1);
    CHECK(Capture(spec, {pidfd.Fd, net.Fd}) == Link("/proc/self/ns/net") + "\n");
}

static void Rejected(const TResponse &result) {
    CHECK(!result.Errors.empty() && result.Errors.back() != 0);
    CHECK(!result.WaitTask.Pid && !result.Task.Pid);
}

static void ChildReadyFailureTest() {
    HideProc = true;
    auto result = Run(Spec());
    CHECK(!result.Errors.empty() && result.Errors.back() != 0);
    CHECK(result.WaitTask.Pid > 0 && !result.Task.Pid);
    CHECK(result.Text.find("/proc/thread-self/ns/net") != string::npos);
}

static void InvalidNetworkFdTest() {
    auto spec = Spec();
    for (int fd: {-1, 0}) {
        spec.set_net_fd(fd);
        Rejected(Run(spec));
    }
}

static void DeadTest() {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        for (;;)
            pause();
    }
    TFd fd(syscall(SYS_pidfd_open, pid, 0));
    CHECK(!kill(pid, SIGKILL));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    auto spec = Spec();
    spec.set_pid_fd(0);
    Rejected(Run(spec, {fd.Fd}));
}

static void NamespaceFdTest() {
    TFd fd(open("/proc/self/ns/pid", O_RDONLY));
    auto spec = Spec();
    spec.set_pid_fd(0);
    Rejected(Run(spec, {fd.Fd}));
}

static void CredsTest() {
    auto spec = Probe("creds");
    spec.set_uid(65534);
    spec.set_gid(65534);
    spec.add_groups(65534);
    spec.add_groups(1);
    spec.set_umask(0027);
    CHECK(Capture(spec) == "65534 65534 1 65534 23\nCapEff:\t0000000000000000\nCapBnd:\t0000000000000000\n");
}

static void WordexpTest() {
    auto spec = Spec();
    spec.set_command_argv(false);
    spec.set_command("/bin/echo \"$SPECIAL\"");
    auto env = spec.add_env();
    env->set_name("SPECIAL");
    env->set_value("space ; literal $HOME");
    CHECK(Capture(spec) == "space ; literal $HOME\n");
}

static void SubstitutionTest() {
    auto spec = Spec();
    spec.set_command_argv(false);
    spec.set_command("/bin/echo $(printf forbidden)");
    CHECK(Run(spec).Errors.back() == rpc::InvalidCommand);
}

static void CwdTest() {
    auto spec = Spec();
    spec.mutable_mount()->set_cwd("/nonexistent-portorun-cwd");
    CHECK(Run(spec).Errors.back() == rpc::InvalidPath);
}

static void HostOutputTest() {
    TTemp directory;
    TFd fd(open(directory.Path.c_str(), O_PATH | O_DIRECTORY));
    auto spec = Spec({"/bin/echo", "host output"});
    auto stream = spec.mutable_streams(1);
    stream->set_source(runtime::TStreamSpec::Host);
    stream->set_pin(0);
    stream->set_path("stdout");
    stream->set_uid(65534);
    stream->set_gid(65534);
    Success(Run(spec, {fd.Fd}));
    CHECK(Read(directory.Path + "/stdout") == "host output\n");
    struct stat info;
    CHECK(!stat((directory.Path + "/stdout").c_str(), &info));
    CHECK(info.st_uid == 65534 && info.st_gid == 65534);
}

static void ContainerOutputTest() {
    TTemp directory;
    auto spec = Spec({"/bin/sh", "-c", "test \"$(wc -c)\" -eq 0 && printf empty"});
    spec.mutable_streams(1)->set_source(runtime::TStreamSpec::Container);
    spec.mutable_streams(1)->set_path(directory.Path + "/stdout");
    Success(Run(spec));
    CHECK(Read(directory.Path + "/stdout") == "empty");
}

static void ExecTest() {
    auto result = Run(Spec({"/nonexistent-portorun-command"}));
    CHECK(result.Errors.back() == rpc::InvalidCommand);
    CHECK(result.Text.find("cannot exec") != string::npos);
}

static void MalformedTest() {
    TResponse result;
    TTaskEnv env(result.WaitTask, result.Task, result.TaskVPid);
    result.Runner = Launch(env.Sock);
    int size = 1;
    Write(env.Sock.Fd, &size, sizeof(size));
    Write(env.Sock.Fd, "\x80", size);
    Receive(env, result);
    Reap(result);
    Rejected(result);
}

static void MissingInitTest() {
    auto spec = Spec();
    spec.set_meta(true);
    auto result = Run(spec);
    CHECK(result.Errors.back() != 0);
}

static void InvalidStreamTest() {
    auto spec = Spec();
    Redirect(spec, 1, 0);
    CHECK(Run(spec).Errors.back() != 0);
}

static void ArgvTest() {
    auto spec = Spec({"/bin/sh", "-c", "printf '%s|%s|' \"$1\" \"$SPECIAL\"; cat; printf error >&2", "sh",
                      "arg ; $HOME \"quotes\""});
    auto env = spec.add_env();
    env->set_name("SPECIAL");
    env->set_value("env ; $PATH = spaces");
    TFd in(Temporary()), out(Temporary()), err(Temporary());
    CHECK(write(in.Fd, "input data\n", 11) == 11);
    // Match the existing test: the helper must reopen the input from offset zero.
    for (int i = 0; i < 3; ++i)
        Redirect(spec, i, i);
    Success(Run(spec, {in.Fd, out.Fd, err.Fd}));
    CHECK(Output(out.Fd) == "arg ; $HOME \"quotes\"|env ; $PATH = spaces|input data\n");
    CHECK(Output(err.Fd) == "error");
}

static void FdsTest() {
    TFd out(Temporary()), unused(Temporary());
    auto spec = Probe("fds");
    Redirect(spec, 1, 0);
    Success(Run(spec, {out.Fd, unused.Fd}));
    CHECK(Output(out.Fd) == "0\n1\n2\n");
}

static void PeerTest() {
    TUnixSocket socket;
    TResponse result;
    result.Runner = Launch(socket);
    socket.Close();
    Reap(result);
    CHECK(!result.Statuses.empty());
}

static void Cleanup() {
    // Each case has its own subreaper. Repeatedly kill newly adopted descendants.
    for (;;) {
        std::istringstream children(Read("/proc/self/task/" + std::to_string(getpid()) + "/children"));
        pid_t pid;
        bool found = false;
        while (children >> pid) {
            kill(pid, SIGKILL);
            found = true;
        }
        if (!found)
            return;
        int status;
        while (waitpid(-1, &status, WNOHANG) > 0) {
        }
        usleep(1000);
    }
}

struct TCase {
    const char *Name;
    void (*Run)();
};
static const TCase Cases[] = {{"true", TrueTest}, {"exit_status", ExitTest}, {"statistics", StatisticsTest},
                              {"shared_pid_namespace_without_waiter", SharedTest},
                              {"seccomp", SeccompTest},
                              {"low_descriptors", LowTest},
                              {"quadro_fork", QuadroTest},
                              {"meta_init", MetaTest},
                              {"isolated_pid_namespace", IsolateTest},
                              {"mount_namespace_proc_protection", MountTest},
                              {"device_node_rejects_symlinks", DeviceNodeSymlinkTest},
                              {"device_node_updates", DeviceNodeUpdateTest},
                              {"device_node_readonly", DeviceReadonlyTest},
                              {"device_node_thread_fd", DeviceThreadFdTest},
                              {"device_parent_rejects_symlinks", DeviceParentSymlinkTest},
                              {"temporary_root_mounts_devices_symlinks", RootTest},
                              {"run_inherits_parent", InheritedRunTest},
                              {"run_inherits_symlink_shm", [] { InheritedDevShmTest(true); }},
                              {"run_inherits_dev_shm_without_run_shm", [] { InheritedDevShmTest(false); }},
                              {"directory_creation_reports_no_space", DirectoryNoSpaceTest},
                              {"run_copies_parent_mounts", [] { FreshRunTest(false); }},
                              {"run_copies_unbindable_mount", [] { FreshRunTest(true); }},
                              {"run_copies_alternate_root_mounts", AlternateRootRunTest},
                              {"run_recreates_hierarchy_and_ownership", RunHierarchyTest},
                              {"run_directory_write_permissions", RunDirectoryModesTest},
                              {"run_preserves_setgid", RunSetgidTest},
                              {"run_recreates_special_directories", RunSpecialDirectoriesTest},
                              {"run_directory_limit_allows_99", RunDirectoryLimitTest},
                              {"run_directory_limit_rejects_100", RunDirectoryThresholdTest},
                              {"run_directory_limit_allows_99_nested", RunNestedBoundaryTest},
                              {"run_directory_limit_rejects_100_nested", RunNestedLimitTest},
                              {"run_directory_limit_counts_specials", RunSpecialLimitTest},
                              {"fresh_dev_masks_kcore", [] { DevTest(false); }},
                              {"dev_inherits_parent", [] { DevTest(true); }},
                              {"devpts_ptmx_defaults", PtmxTest},
                              {"triple_fork_nested_pid_namespace", TripleTest},
                              {"parent_pidfd_namespaces_root_cwd", ParentTest},
                              {"new_network_namespace", NewNetworkTest},
                              {"parent_pidfd_network_override", NetworkTest},
                              {"invalid_network_fd", InvalidNetworkFdTest},
                              {"child_ready_preparation_failure", ChildReadyFailureTest},
                              {"dead_parent_pidfd", DeadTest},
                              {"parent_pidfd_rejects_namespace_fd", NamespaceFdTest},
                              {"credentials_caps_umask", CredsTest},
                              {"wordexp", WordexpTest},
                              {"wordexp_rejects_substitution", SubstitutionTest},
                              {"invalid_cwd", CwdTest},
                              {"host_output_creation", HostOutputTest},
                              {"container_output_null_input", ContainerOutputTest},
                              {"exec_failure", ExecTest},
                              {"malformed_spec", MalformedTest},
                              {"missing_init", MissingInitTest},
                              {"invalid_stream_fd", InvalidStreamTest},
                              {"argv_env_stdio", ArgvTest},
                              {"no_inherited_fds", FdsTest},
                              {"peer_close", PeerTest}};

static bool RunCase(const TCase &test) {
    std::cout << test.Name << ": " << std::flush;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0));
        CHECK(!unshare(CLONE_NEWNS));
        CHECK(!mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr));
        CHECK(!mount("tmpfs", "/run", "tmpfs", 0, "mode=755"));
        alarm(30);
        test.Run();
        exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    Cleanup();
    bool ok = WIFEXITED(status) && !WEXITSTATUS(status);
    std::cout << (ok ? "OK" : "FAILED") << '\n';
    return ok;
}

int main(int argc, char **argv) {
    Self = Link("/proc/self/exe");
    if (argc == 3 && string(argv[1]) == "--probe")
        return Payload(argv[2]);
    if (geteuid()) {
        std::cout << "SKIP: requires root\n";
        return 77;
    }
    const char *binary = getenv("PORTOD_BINARY");
    char resolved[PATH_MAX];
    CHECK(realpath(binary ? binary : "./portod", resolved));
    Binary = resolved;
    Init = Binary.substr(0, Binary.rfind('/') + 1) + "portoinit";
    CHECK(!access(Binary.c_str(), X_OK));
    CHECK(!prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0));
    config().mutable_container()->set_dev_size(1024 * 1024);
    int failures = 0, count = 0;
    for (auto &test: Cases) {
        if (argc > 1 && string(argv[1]) != test.Name)
            continue;
        ++count;
        if (!RunCase(test))
            ++failures;
    }
    CHECK(count);
    std::cout << count << " tests, " << failures << " failures\n";
    return failures ? 1 : 0;
}
