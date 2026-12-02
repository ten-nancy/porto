#pragma once

#include <array>
#include <string>

#include "common.hpp"
#include "util/path.hpp"
#include "util/unix.hpp"

class TNamespaceFd: public TNonCopyable {
    int Fd;

public:
    TNamespaceFd()
        : Fd(-1)
    {}
    explicit TNamespaceFd(int fd)
        : Fd(fd)
    {}
    ~TNamespaceFd() {
        Close();
    }
    TNamespaceFd &operator=(TNamespaceFd &&other) {
        Close();
        Fd = other.Fd;
        other.Fd = -1;
        return *this;
    }
    TError Open(TPath path);
    TError OpenInRoot(const TFile &root, const TPath &path);
    TError Open(pid_t pid, std::string type);
    TError Open(pid_t pid);
    TError Open(const TPidFd &pidfd);
    int GetFd() const {
        return Fd;
    }
    operator bool() const {
        return Fd >= 0;
    }
    void Close();
    TError SetNs(int type = 0) const;
    // Require an owner in the task's user namespace or one of its descendants.
    TError CheckUserNamespace(const TPidFd &task) const;
    TError Chroot() const;
    TError Chdir() const;
    ino_t Inode() const;
    static ino_t PidInode(pid_t pid, std::string type);
};
