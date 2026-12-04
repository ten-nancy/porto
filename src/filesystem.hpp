#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "util/cred.hpp"
#include "util/error.hpp"
#include "util/file.hpp"
#include "util/mount.hpp"
#include "util/namespace.hpp"

namespace runtime {
class TMountSpec;
}

struct TBindMount {
    TPath Source;
    TPath Target;
    TMountAttr Attr = {0, 0, 0};                 /* MOUNT_ATTR_* to set and clear, Propagation unused */
    uint64_t Propagation = MS_SLAVE | MS_SHARED; /* MS_PRIVATE, MS_SLAVE, MS_SHARED, MS_UNBINDABLE */
    bool Recursive = false;
    bool ControlSource = false;
    bool ControlTarget = false;

    TError OpenSource(const TCred &cred, TMountFd &source) const;
    TError Mount(TMountFd &source, const TCred &cred, const TPath &target_root) const;

    static TError Parse(const std::string &str, std::vector<TBindMount> &binds);
    static std::string Format(const std::vector<TBindMount> &binds);

    TError Load(const rpc::TContainerBindMount &spec);
    void Dump(rpc::TContainerBindMount &spec);

    /* options of bind property: "ro,nodev,rec,..." */
    TError ParseOptions(const std::string &options);
    /* MS_* and MS_ALLOW_* flags of bind property for formatting */
    uint64_t GetFlags() const;
};

struct TMountNamespace {
public:
    TCred BindCred;
    TPath Cwd;
    TPath Root; /* path in ParentNs.Mnt */
    TMountFd ProcMask;
    bool RootRo;
    std::vector<TBindMount> BindMounts;
    std::map<TPath, TPath> Symlink;
    bool BindPortoSock;
    bool IsolateRun = false;
    uint64_t RunSize;
    std::string Systemd;

    bool MountCgroupFs = false;
    bool RwCgroupFs = false;
    bool Cgroup2 = false;
    bool Hugetlb = false;
    bool EnableTracefs = false;
    uint64_t DevPtsMax = 0;
    bool InsideUserNs = false;
    uint64_t CgroupControllers = 0;

    TMountFd DevMount;
    TMountFd SysMount;
    TMountFd ProcMount;

    TNamespaceFd HostNs;
    TNamespaceFd ContainerNs;

    static TError MakeProcSys(TMountFd &procFd, TMountFd &sysFd, bool writableSys);
    TError OpenRoot(TMountFd &rootFd);
    TError CleanRoot(const TMountFd &rootFd);
    TError MountDev(const TFile &rootFd, TMountFd &devFd);
    TError MountRun(const TFile &rootFd, const TFile &devFd, TMountFd &portoSock);
    TError RemountRun(const TFile &rootFd, const TFile &devFd, TMountFd &portoSock);
    TError MountFilesystems(const TMountFd &rootFd, TMountFd &portoSock);
    TError MountProcSys(const TFile &rootFd, TMountFd &procFd, TMountFd &sysFd);
    TError MountTraceFs(const TFile &sysFd, TMountFd &traceFd);
    TError ProtectProc(const TFile &rootFd, const TFile &procFd);
    TError MountCgroupRoot(const TFile &sysFd, TMountFd &rootFd);
    TError MountSystemd(const TFile &sysFd);
    TError MountCgroups(const TFile &sysFd);

    void Load(const runtime::TMountSpec &spec);
    TError OpenBindSources(std::vector<std::pair<const TBindMount *, TMountFd>> &sources) const;
    TError Setup();

    TError Enter(pid_t pid);
    TError Leave();
    TError CreateSymlink(const TPath &symlink, const TPath &target);
};

bool IsSystemPath(const TPath &path);
