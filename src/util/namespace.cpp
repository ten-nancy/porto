#include "namespace.hpp"

#include <utility>

#include "log.hpp"

extern "C" {
#include <fcntl.h>
#include <linux/nsfs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
}

TError TNamespaceFd::Open(TPath path) {
    Close();
    Fd = open(path.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (Fd < 0)
        return TError::System("Cannot open " + path.ToString());
    PORTO_ASSERT(Fd > 2);
    return OK;
}

TError TNamespaceFd::OpenInRoot(const TFile &root, const TPath &path) {
    Close();
    TFile file;
    auto error = file.OpenInRoot(root, path, O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (error)
        return error;
    std::swap(Fd, file.SetFd);
    PORTO_ASSERT(Fd > 2);
    return OK;
}

TError TNamespaceFd::Open(pid_t pid, std::string type) {
    return Open("/proc/" + std::to_string(pid) + "/" + type);
}

TError TNamespaceFd::Open(pid_t pid) {
    Close();

    Fd = PidFDOpen(pid, 0);
    if (Fd < 0)
        return TError::System("pidfd_open Cannot open pid {} errno {}", pid, errno);
    PORTO_ASSERT(Fd > 2);
    return OK;
}

TError TNamespaceFd::Open(const TPidFd &pidfd) {
    Close();

    int fd = dup(pidfd.PidFd.Fd);
    if (fd < 0)
        return TError::System("dup");
    Fd = fd;
    return OK;
}

void TNamespaceFd::Close() {
    if (Fd >= 0) {
        PORTO_ASSERT(Fd > 2);

        int ret = close(Fd);
        PORTO_ASSERT(!ret);

        Fd = -1;
    }
}

TError TNamespaceFd::SetNs(int type) const {
    if (Fd >= 0 && setns(Fd, type))
        return TError::System("Cannot set namespace");
    return OK;
}

TError TNamespaceFd::CheckUserNamespace(const TPidFd &task) const {
    TFile proc;
    auto error = task.OpenProcFd(proc);
    if (error)
        return error;

    struct stat expected;
    error = proc.StatAt("ns/user", true, expected);
    if (error)
        return error;

    TFile owner(ioctl(Fd, NS_GET_USERNS));
    if (!owner) {
        if (errno == EPERM)
            return TError(EError::Permission, "Namespace owner is outside the current user namespace");
        return TError::System("Get namespace owner");
    }
    while (true) {
        struct stat actual;
        error = owner.Stat(actual);
        if (error)
            return error;
        if (actual.st_dev == expected.st_dev && actual.st_ino == expected.st_ino)
            return OK;

        int parent = ioctl(owner.Fd, NS_GET_PARENT);
        if (parent < 0) {
            if (errno == EPERM)
                return TError(EError::Permission, "Namespace is owned outside the process user namespace");
            return TError::System("Get parent user namespace");
        }
        owner.Set(parent);
    }
}

TError TNamespaceFd::Chdir() const {
    if (Fd >= 0 && fchdir(Fd))
        return TError::System("Cannot change cwd");
    return OK;
}

TError TNamespaceFd::Chroot() const {
    if (Fd >= 0) {
        int ret = fchdir(Fd);
        if (!ret)
            ret = chroot(".");

        if (ret)
            return TError::System("Cannot change root");
    }

    return OK;
}

ino_t TNamespaceFd::Inode() const {
    struct stat st;
    if (Fd > 0 && fstat(Fd, &st) == 0)
        return st.st_ino;
    return -1;
}

ino_t TNamespaceFd::PidInode(pid_t pid, std::string type) {
    struct stat st;
    if (TPath("/proc/" + std::to_string(pid) + "/" + type).StatFollow(st))
        return 0;
    return st.st_ino;
}
