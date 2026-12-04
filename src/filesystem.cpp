#include "filesystem.hpp"

#include <algorithm>

#include "cgroup.hpp"
#include "common.hpp"
#include "mount.pb.h"
#include "util/log.hpp"
#include "util/mount.hpp"

extern "C" {
#include <linux/fs.h>
#include <linux/kdev_t.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
}

static TError MakeDir(const TFile &dir, const TPath &path, mode_t mode) {
    auto error = dir.MkdirAt(path, mode);
    if (error && error.Errno == EEXIST)
        return OK;
    return error;
}

static std::vector<TPath> SystemPaths = {
    "/bin",    "/boot", "/dev",  "/etc",  "/lib", "/lib32", "/lib64",
    "/libx32", "/proc", "/root", "/sbin", "/sys", "/usr",   "/var",
};

static std::vector<TPath> ExcludedSystemPaths = {
    "/var/lib",
};

typedef struct {
    std::string Type;
    std::string Path;
    std::vector<std::string> Options;
    bool Cgroup1;
    bool Cgroup2;
    uint64_t Controllers;
} cgroupInfo;

const std::vector<cgroupInfo> &getCgroupInfos() {
    static const std::vector<cgroupInfo> cgroup = {
        {"cgroup2", "", {}, false, true, CGROUP2}, {"cgroup", "freezer", {"freezer"}, true, true, CGROUP_FREEZER},
        {"cgroup", "pids", {"pids"}, true, false, CGROUP_PIDS},
        {"cgroup", "cpuset", {"cpuset"}, true, false, CGROUP_CPUSET},
        {"cgroup", "memory", {"memory"}, true, false, CGROUP_MEMORY},
        {"cgroup", "blkio", {"blkio"}, true, false, CGROUP_BLKIO},
        {"cgroup", "cpu,cpuacct", {"cpu", "cpuacct"}, true, false, CGROUP_CPU | CGROUP_CPUACCT},
        {"cgroup", "cpuacct", {"cpuacct"}, false, true, CGROUP_CPUACCT},
        {"cgroup", "devices", {"devices"}, true, true, CGROUP_DEVICES},
        {"cgroup", "hugetlb", {"hugetlb"}, true, true, CGROUP_HUGETLB},
        {"cgroup", "net_cls,net_prio", {"net_cls", "net_prio"}, true, false, CGROUP_NETCLS},
        {"cgroup", "perf_event", {"perf_event"}, true, true, CGROUP_PERF},
        {"cgroup", "systemd", {"name=systemd"}, true, false, CGROUP_SYSTEMD},
        {"cgroup2", "unified", {}, true, false, CGROUP2}};
    return cgroup;
}

bool IsSystemPath(const TPath &path) {
    TPath normal = path.NormalPath();

    if (normal.IsRoot())
        return true;

    if (normal == "/home")
        return true;

    for (auto &excluded: ExcludedSystemPaths)
        if (normal.IsInside(excluded))
            return false;

    for (auto &sys: SystemPaths)
        if (normal.IsInside(sys))
            return true;

    return false;
}

TError TBindMount::ParseOptions(const std::string &options) {
    auto error = TMount::ParseMountAttr(options, Attr, Recursive);
    if (error)
        return error;

    if (Attr.Set & MOUNT_ATTR_NOSYMFOLLOW)
        return TError(EError::InvalidValue, "Bind mount option nosymfollow is not supported");

    // by default disable backward propagation
    Propagation = Attr.Propagation ? Attr.Propagation : MS_SLAVE | MS_SHARED;
    Attr.Propagation = 0;

    return OK;
}

uint64_t TBindMount::GetFlags() const {
    uint64_t mnt_flags = Attr.ToFlags();

    if (Recursive)
        mnt_flags |= MS_REC;

    /* default MS_SLAVE | MS_SHARED is not shown */
    return mnt_flags | (Propagation & (MS_PRIVATE | MS_UNBINDABLE));
}

TError TBindMount::Parse(const std::string &str, std::vector<TBindMount> &binds) {
    auto lines = SplitEscapedString(str, ' ', ';');
    TError error;

    for (auto &line: lines) {
        if (line.size() < 2)
            return TError(EError::InvalidValue, "Invalid bind mount {}", str);

        TBindMount bind;

        bind.Source = line[0];
        bind.Target = line[1];

        error = bind.ParseOptions(line.size() > 2 ? line[2] : "");
        if (error)
            return error;

        binds.push_back(bind);
    }

    return OK;
}

std::string TBindMount::Format(const std::vector<TBindMount> &binds) {
    TMultiTuple lines;
    for (auto &bind: binds)
        lines.push_back({bind.Source.ToString(), bind.Target.ToString(), TMount::FormatFlags(bind.GetFlags())});
    return MergeEscapeStrings(lines, ' ', ';');
}

TError TBindMount::Load(const rpc::TContainerBindMount &spec) {
    TError error;
    std::string options;

    Source = spec.source();
    Target = spec.target();

    for (const auto &flag_str: spec.flag())
        options += flag_str + ",";

    error = ParseOptions(options);
    if (error)
        return error;

    return OK;
}

void TBindMount::Dump(rpc::TContainerBindMount &spec) {
    spec.set_source(Source.ToString());
    spec.set_target(Target.ToString());
    uint64_t mnt_flags = GetFlags();
    for (uint64_t flag = 1; flag <= mnt_flags && flag; flag <<= 1)
        if (flag & mnt_flags)
            spec.add_flag(TMount::FormatFlags(flag));
}

TError TBindMount::OpenSource(const TCred &cred, TMountFd &source) const {
    TFile src;
    auto error = src.OpenPath(Source);
    if (error)
        return error;

    if (!(Attr.Set & MOUNT_ATTR_RDONLY)) {
        auto type = src.FsType();
        if (type == PROC_SUPER_MAGIC || type == SYSFS_MAGIC)
            return TError(EError::Permission, "filesystem type is not allowed for write access");
    }
    if (!ControlSource) {
        /* not read-only means read-write, protect system directories from dac override */
        if (!(Attr.Set & MOUNT_ATTR_RDONLY) || (src.IsDirectory() && IsSystemPath(src.RealPath())))
            error = src.WriteAccess(cred);
        else
            error = src.ReadAccess(cred);
        if (error)
            return TError(error, "Bindmount source {}", Source);
    }

    error = source.Clone(src, TPath(), Recursive);
    if (error)
        return error;
    if (Attr.Set || Attr.Clr) {
        error = source.SetAttr(Attr.Set, Attr.Clr, Recursive);
        if (error)
            return error;
    }
    return source.SetFlagsPropagation(Propagation | (Recursive ? MS_REC : 0));
}

TError TBindMount::Mount(TMountFd &source, const TCred &cred, const TPath &target_root) const {
    TFile dst;
    TError error;
    auto directory = source.IsDirectory();

    TFile old_root, new_root;
    if (!target_root.IsRoot()) {
        error = old_root.OpenDir("/");
        if (error)
            return error;
        error = new_root.OpenDir(target_root);
        if (error)
            return TError(error, "Bindmount root {}", target_root);
        error = new_root.Chroot();
        if (error)
            return error;
    }

    if (!Target.Exists()) {
        TPath base = Target.DirName();
        std::list<std::string> dirs;
        TFile dir;

        while (!base.Exists()) {
            dirs.push_front(base.BaseName());
            base = base.DirName();
        }

        if (!error)
            error = dir.OpenDir(base);

        if (!error && target_root.IsRoot() && !ControlTarget)
            error = dir.WriteAccess(cred);

        for (auto &name: dirs) {
            if (!error)
                error = dir.MkdirAt(name, 0775);
            if (!error)
                error = dir.OpenDirStrictAt(dir, name);
            if (!error)
                error = dir.Chown(cred);
        }

        auto base_name = Target.BaseName();
        if (directory) {
            if (!error)
                error = dir.MkdirAt(base_name, 0775);
            if (!error)
                error = dst.OpenAt(dir, base_name, O_DIRECTORY | O_RDONLY | O_NOCTTY | O_NOFOLLOW | O_CLOEXEC, 0);
        } else if (!error) {
            error = dst.OpenAt(dir, base_name, O_CREAT | O_WRONLY | O_CLOEXEC, 0664);
        }
        if (!error)
            error = dst.Chown(cred);
    } else {
        if (!error)
            error = directory ? dst.OpenDir(Target) : dst.OpenRead(Target);

        // do not override non-writable directies in host or system directories
        if (!error && !ControlTarget && (target_root.IsRoot() || IsSystemPath(Target)))
            error = dst.WriteAccess(cred);
    }

    if (old_root) {
        TError error2 = old_root.Chroot();
        PORTO_ASSERT(!error2);
    }

    if (error)
        return TError(error, "Bindmount target {}", Target);

    TPath real_target = dst.RealPath();
    if (new_root && !real_target.IsInside(new_root.RealPath()))
        return TError(EError::InvalidPath, "Bindmount real target {} out of root {}", real_target, target_root);

    return source.Move(dst, TPath());
}

static TBindMount LoadBind(const runtime::TMountSpec::TBind &spec) {
    TBindMount bind;
    bind.Source = spec.source();
    bind.Target = spec.target();
    bind.Attr.Set = spec.attr_set();
    bind.Attr.Clr = spec.attr_clr();
    bind.Propagation = spec.propagation();
    bind.Recursive = spec.recursive();
    bind.ControlSource = spec.control_source();
    bind.ControlTarget = spec.control_target();
    return bind;
}

void TMountNamespace::Load(const runtime::TMountSpec &spec) {
    Cwd = spec.cwd();
    Root = spec.root();
    RootRo = spec.root_ro();
    BindPortoSock = spec.bind_porto_sock();
    IsolateRun = spec.isolate_run();
    RunSize = spec.run_size();
    Systemd = spec.systemd();
    BindCred.SetUid(spec.bind_uid());
    BindCred.SetGid(spec.bind_gid());
    BindCred.Groups.assign(spec.bind_groups().begin(), spec.bind_groups().end());
    BindMounts.clear();
    for (const auto &bind: spec.bind())
        BindMounts.push_back(LoadBind(bind));
    Symlink.clear();
    for (const auto &link: spec.symlink())
        Symlink[link.path()] = link.target();
    MountCgroupFs = spec.mount_cgroup_fs();
    RwCgroupFs = spec.rw_cgroup_fs();
    Cgroup2 = spec.cgroup2();
    Hugetlb = spec.hugetlb();
    EnableTracefs = spec.enable_tracefs();
    DevPtsMax = spec.devpts_max();
    InsideUserNs = spec.inside_userns();
    CgroupControllers = spec.cgroup_controllers();
}

TError TMountNamespace::MountCgroupRoot(const TFile &sysFd, TMountFd &rootFd) {
    // The new sysfs has no cgroup mounts to remove.
    auto error = rootFd.Create(
        "tmpfs", MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_STRICTATIME, {"mode=755"});
    if (error)
        return error;
    return rootFd.Move(sysFd, "fs/cgroup");
}

TError TMountNamespace::MountSystemd(const TFile &sysFd) {
    if (Systemd.empty())
        return OK;

    TMountFd root, systemd;
    auto error = MountCgroupRoot(sysFd, root);
    if (error)
        return error;
    error = MakeDir(root, "systemd", 0755);
    if (error)
        return error;
    error = root.SetAttr(MOUNT_ATTR_RDONLY, 0, false);
    if (error)
        return error;
    error = systemd.Create("cgroup", MOUNT_ATTR_NOSUID | MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NODEV | MOUNT_ATTR_RDONLY,
                           {"name=systemd"});
    if (error)
        return error;
    error = systemd.Move(root, "systemd");
    if (error)
        return error;

    auto path = TPath(Systemd).RelativePath("/");
    return BindMount(systemd, path, systemd, path,
                     {MOUNT_ATTR_NOSUID | MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NODEV, MOUNT_ATTR_RDONLY, 0}, false);
}

TError TMountNamespace::MountCgroups(const TFile &sysFd) {
    TMountFd root;
    auto error = MountCgroupRoot(sysFd, root);
    if (error)
        return error;

    for (const auto &cg: getCgroupInfos()) {
        if (!(Cgroup2 ? cg.Cgroup2 : cg.Cgroup1))
            continue;
        if (!cg.Path.empty()) {
            error = MakeDir(root, cg.Path, 0755);
            if (error)
                return error;
        }

        bool rw =
            RwCgroupFs && cg.Path != "net_cls,net_prio" && (!InsideUserNs || (CgroupControllers & cg.Controllers));
        uint64_t attr = MOUNT_ATTR_NOSUID | MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NODEV;
        // Keep the cgroup2 root writable until its children are mounted.
        if (!rw && !(cg.Path.empty() && cg.Cgroup2))
            attr |= MOUNT_ATTR_RDONLY;

        TMountFd cgroup;
        error = cgroup.Create(cg.Type, attr, cg.Options);
        if (error)
            return error;
        error = cgroup.Move(root, cg.Path);
        if (error)
            return error;
        if (cg.Path.empty())
            root.Swap(cgroup);
    }

    if (!Cgroup2) {
        static const struct {
            TPath path;
            TPath target;
        } symlinks[] = {
            {"cpu", "cpu,cpuacct"},
            {"cpuacct", "cpu,cpuacct"},
            {"net_cls", "net_cls,net_prio"},
            {"net_prio", "net_cls,net_prio"},
        };
        for (const auto &s: symlinks) {
            auto error = root.SymlinkAt(s.path, s.target);
            if (error)
                return error;
        }
    }

    if (Cgroup2 && RwCgroupFs && (!InsideUserNs || (CgroupControllers & CGROUP2)))
        return OK;

    return root.SetAttr(MOUNT_ATTR_RDONLY, 0, false);
}

static TError MountDevPts(const TFile &dev, uint64_t max) {
    auto error = MakeDir(dev, "pts", 0755);
    if (error)
        return error;
    TMountFd pts;
    error = pts.Create("devpts", MOUNT_ATTR_NOSUID | MOUNT_ATTR_NOEXEC,
                       {"newinstance", "ptmxmode=0666", "mode=620", "gid=5", "max=" + std::to_string(max)});
    if (error)
        return error;

    error = pts.Move(dev, "pts");
    return error;
}

static TError LinkDevFiles(const TFile &dev) {
    static const struct {
        TPath path;
        TPath target;
    } symlinks[] = {
        {"ptmx", "pts/ptmx"},          {"fd", "/proc/self/fd"},       {"stdin", "/proc/self/fd/0"},
        {"stdout", "/proc/self/fd/1"}, {"stderr", "/proc/self/fd/2"},
    };
    for (const auto &link: symlinks) {
        auto error = dev.SymlinkAt(link.path, link.target);
        if (error)
            return error;
    }
    return OK;
}

/* Create proc/sys before removing the inherited mounts used by mount_too_revealing(). */
TError TMountNamespace::MakeProcSys(TMountFd &procFd, TMountFd &sysFd, bool writableSys) {
    auto error = procFd.Create("proc", MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NOSUID, {});
    if (error)
        return error;

    std::vector<std::string> props;
    uint64_t attr = MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NOSUID;
    if (!writableSys) {
        attr |= MOUNT_ATTR_RDONLY;
        props.emplace_back("ro");
    }
    return sysFd.Create("sysfs", attr, props);
}

TError TMountNamespace::OpenRoot(TMountFd &rootFd) {
    auto error = rootFd.OpenDir(Root);
    if (error || Root.IsRoot())
        return error;

    if (!rootFd.IsMountPoint() || InsideUserNs) {
        TMountFd mount;
        error = mount.Clone(rootFd, "", true);
        if (error)
            return error;

        error = mount.Move(rootFd, "");
        if (error)
            return error;
        rootFd.Swap(mount);
    }

    error = rootFd.SetAttr(0, MOUNT_ATTR_NOSUID, false);
    if (error && InsideUserNs && error.Errno == EPERM)
        return OK;
    return error;
}

/* Remove inherited system mounts before mounting replacements. */
TError TMountNamespace::CleanRoot(const TMountFd &rootFd) {
    // umount has no fd-relative form. Locked inherited mounts remain underneath replacements.
    auto error = rootFd.Chdir();
    if (error)
        return error;
    for (auto path: {"proc", "sys"}) {
        error = TPath(path).UmountAll();
        if (error)
            return error;
    }
    if (InsideUserNs || !Root.IsRoot())
        error = TPath("dev").UmountAll();
    else if (IsolateRun)
        error = TPath("dev/shm").UmountAll();
    if (error)
        return error;
    error = TPath("/").Chdir();
    if (error)
        return error;
    return OK;
}

/* Inside userns, portod supplies the mount with device nodes already populated. */
TError TMountNamespace::MountDev(const TFile &rootFd, TMountFd &devFd) {
    if (Root.IsRoot() && !InsideUserNs)
        return devFd.OpenDirAt(rootFd, "dev");

    auto error = MakeDir(rootFd, "dev", 0755);
    if (error)
        return error;

    error = devFd.Move(rootFd, "dev");
    if (error)
        return error;

    error = MountDevPts(devFd, DevPtsMax);
    if (error)
        return error;

    error = MakeDir(devFd, "shm", 01777);
    if (error)
        return error;

    error = LinkDevFiles(devFd);
    if (error)
        return error;

    if (InsideUserNs || !Hugetlb)
        return OK;
    TMountFd huge;
    error = MakeDir(devFd, "hugepages", 0755);
    if (error)
        return error;

    error = huge.Create("hugetlbfs", MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV, {"mode=01777"});
    if (error)
        return error;

    error = huge.Move(devFd, "hugepages");
    return error;
}

constexpr uint64_t RUN_SUBDIR_LIMIT = 100u;

static TError ListRun(const TFile &rootFd, std::vector<std::string> &paths, std::vector<struct stat> &stats) {
    TFile run;
    auto error = run.OpenDirAt(rootFd, "run");
    if (error)
        return error.Errno == ENOENT ? OK : error;

    std::vector<std::string> subdirs;
    error = run.ListSubdirs(subdirs);
    if (error)
        return error;

    /* We want to recreate /run dir tree with up to RUN_SUBDIR_LIMIT nodes */
    if (subdirs.size() >= RUN_SUBDIR_LIMIT)
        return TError("Too many subdirectories in /run!");

    paths.reserve(RUN_SUBDIR_LIMIT);
    for (const auto &d: subdirs) {
        /* Skip creating special directories, we'll do it later */
        if (d == "shm" || d == "lock")
            continue;

        paths.push_back(d);
    }

    for (auto it = paths.begin(); it != paths.end(); ++it) {
        TFile current;
        error = current.OpenHow(run, *it, {O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOCTTY, 0, RESOLVE_NO_SYMLINKS});
        if (error)
            return error;

        stats.emplace_back();
        error = current.Stat(stats.back());
        if (error)
            return error;

        error = current.ListSubdirs(subdirs);
        if (error)
            return error;

        if (subdirs.size() + paths.size() >= RUN_SUBDIR_LIMIT)
            return TError("Too many subdirectories in /run!");

        for (const auto &dir: subdirs)
            paths.push_back(*it + "/" + dir);
    }

    return OK;
}

static TError CopyRunDirectories(const TFile &rootFd, const TFile &run) {
    std::vector<std::string> paths;
    std::vector<struct stat> stats;
    auto error = ListRun(rootFd, paths, stats);
    if (error)
        return error;

    for (unsigned i = 0; i < paths.size(); ++i) {
        mode_t mode = stats[i].st_mode;
        if ((mode & 01002) == 02) {
            L("Other writable without sticky: {}", paths[i]);
            mode &= ~02;
        }
        error = run.MkdirAt(paths[i], mode);
        if (error)
            return error;
        error = run.ChownAt(paths[i], stats[i].st_uid, stats[i].st_gid);
        if (error)
            return error;
        error = run.ChmodAt(paths[i], mode);
        if (error)
            return error;
    }
    return OK;
}

static TError MoveRunMounts(std::vector<TMount> &mounts, const TFile &oldRun, const TFile &run) {
    // Keep each mount's entire subtree adjacent, including names with punctuation.
    std::sort(mounts.begin(), mounts.end(),
              [](const TMount &a, const TMount &b) { return a.Target.ToString() + "/" < b.Target.ToString() + "/"; });
    TPath moved;
    for (const auto &mount: mounts) {
        const auto &path = mount.Target;
        if (path.IsEmpty() || path == "." || path == "lock" || (!moved.IsEmpty() && path.IsInside(moved)))
            continue;
        TMountFd source;
        auto error = source.OpenHow(oldRun, path, {O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS});
        if (error && (error.Errno == ENOENT || error.Errno == ENOTDIR || error.Errno == ELOOP))
            continue;
        if (error)
            return error;
        int mountId;
        error = source.GetMountId(mountId);
        if (error)
            return error;
        if (mountId != mount.MountId)
            continue;
        TFile dir;
        error = dir.CreateDirAllAt(run, source.IsDirectory() ? path : path.DirName(),
                                   {0755, TCred(0, 0), RESOLVE_NO_SYMLINKS});
        if (error)
            return error;
        if (!source.IsDirectory()) {
            error = dir.MkfileAt(path.BaseName(), 0);
            if (error && error.Errno != EEXIST)
                return error;
        }
        error = source.Move(run, path);
        if (error)
            return error;
        moved = path;
    }
    return OK;
}

static TError CleanRun(const TFile &rootFd) {
    auto error = rootFd.Chdir();
    if (error)
        return error;
    error = TPath("run").UmountAll();
    if (error)
        return error;
    return TPath("/").Chdir();
}

static TError MountRunSpecials(const TFile &run, TMountFd &portoSock) {
    auto error = MakeDir(run, "lock", 01777);
    if (error)
        return error;
    error =
        BindMount(run, "lock", run, "lock", {MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC, 0, 0}, false);
    if (error)
        return error;
    error = MakeDir(run, "shm", 01777);
    if (error)
        return error;
    if (portoSock) {
        auto path = TPath("/run").InnerPath(PORTO_SOCKET_PATH, false);
        error = run.MkfileAt(path, 0);
        if (error)
            return error;
        return portoSock.Move(run, path);
    }
    return OK;
}

TError TMountNamespace::MountRun(const TFile &rootFd, const TFile &devFd, TMountFd &portoSock) {
    TMountFd run;
    auto error = CleanRun(rootFd);
    if (error)
        return error;
    error = run.Create("tmpfs", MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_STRICTATIME,
                       {"mode=755", "size=" + std::to_string(RunSize)});
    if (error)
        return error;
    if (!InsideUserNs) {
        error = CopyRunDirectories(rootFd, run);
        if (error)
            return error;
    }
    error = MakeDir(rootFd, "run", 0755);
    if (error)
        return error;
    error = run.Move(rootFd, "run");
    if (error)
        return error;
    error = MountRunSpecials(run, portoSock);
    if (error)
        return error;
    return BindMount(run, "shm", devFd, "shm",
                     {MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_STRICTATIME, MOUNT_ATTR__ATIME, 0}, false);
}

TError TMountNamespace::RemountRun(const TFile &rootFd, const TFile &devFd, TMountFd &portoSock) {
    std::vector<TMount> mounts;
    auto error = TPath::ListAllMounts(mounts);
    if (error)
        return error;
    for (auto &mount: mounts)
        mount.Target = (Root / "run").InnerPath(mount.Target, false);

    TMountFd oldRun;
    TFile tmp, run;
    error = oldRun.OpenDirAt(rootFd, "run");
    if (error)
        return error;
    error = tmp.OpenInRoot(rootFd, "tmp", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (error)
        return error;
    error = oldRun.Move(tmp, "");
    if (error)
        return error;

    error = MountRun(rootFd, devFd, portoSock);
    if (error)
        return error;
    error = run.OpenDirAt(rootFd, "run");
    if (error)
        return error;
    error = MoveRunMounts(mounts, oldRun, run);
    if (error)
        return error;

    error = oldRun.Chdir();
    if (error)
        return error;
    error = TPath(".").Umount(UMOUNT_NOFOLLOW | MNT_DETACH);
    if (error)
        return error;
    return TPath("/").Chdir();
}

TError TMountNamespace::MountProcSys(const TFile &rootFd, TMountFd &procFd, TMountFd &sysFd) {
    for (auto mount: {std::make_pair("proc", &procFd), std::make_pair("sys", &sysFd)}) {
        auto error = MakeDir(rootFd, mount.first, 0755);
        if (error)
            return error;

        error = mount.second->Move(rootFd, mount.first);
        if (error)
            return error;
    }

    if (!InsideUserNs) {
        auto error = ProtectProc(rootFd, procFd);
        if (error)
            return error;
    }
    if (MountCgroupFs)
        return MountCgroups(sysFd);
    return MountSystemd(sysFd);
}

TError TMountNamespace::MountTraceFs(const TFile &sysFd, TMountFd &traceFd) {
    if (!traceFd)
        return OK;
    if (traceFd.FsType() != TRACEFS_MAGIC)
        return TError(EError::Unknown, "Tracefs is not mounted");

    auto error = traceFd.SetAttr(MOUNT_ATTR_RDONLY, 0, false);
    if (error)
        return error;

    error = traceFd.Move(sysFd, "kernel/tracing");
    if (error)
        return error;
    if (!sysFd.ExistsAt("kernel/debug"))
        return OK;

    // Linux 5.15 requires attaching the tmpfs before adding its tracing submount.
    TMountFd debug;
    error = debug.Create("tmpfs", 0, {"mode=755", "size=0"});
    if (error)
        return error;

    error = debug.MkdirAt("tracing", 0700);
    if (error)
        return error;

    error = debug.SetAttr(MOUNT_ATTR_RDONLY, 0, false);
    if (error)
        return error;

    error = debug.Move(sysFd, "kernel/debug");
    if (error)
        return error;

    return BindMount(traceFd, "", debug, "tracing", {MOUNT_ATTR_RDONLY, 0, 0}, false);
}

TError TMountNamespace::ProtectProc(const TFile &rootFd, const TFile &procFd) {
    for (auto path: {"sysrq-trigger", "irq", "bus", "sys"}) {
        auto error = BindMount(procFd, path, procFd, path, {MOUNT_ATTR_RDONLY, 0, 0}, false);
        if (error)
            return error;
    }

    return BindMount(rootFd, "dev/null", procFd, "kcore", {MOUNT_ATTR_RDONLY, 0, 0}, false);
}

TError TMountNamespace::OpenBindSources(std::vector<std::pair<const TBindMount *, TMountFd>> &sources) const {
    for (const auto &bind: BindMounts) {
        sources.emplace_back(&bind, TMountFd());
        auto error = bind.OpenSource(BindCred, sources.back().second);
        if (error)
            return error;
    }
    return OK;
}

TError TMountNamespace::MountFilesystems(const TMountFd &rootFd, TMountFd &portoSock) {
    TError error;
    const bool inheritRun = !InsideUserNs && Root.IsRoot() && !IsolateRun;
    const bool remountRun = !InsideUserNs && Root.IsRoot() && IsolateRun;
    bool cloneSocket = BindPortoSock && !inheritRun;
    if (cloneSocket && remountRun) {
        TFile socket;
        error = socket.OpenHow(AT_FDCWD, PORTO_SOCKET_PATH, {O_PATH | O_CLOEXEC | O_NOFOLLOW, 0, 0});
        if (error)
            return error;
        cloneSocket = !socket.IsMountPoint();
    }
    if (cloneSocket) {
        if (remountRun) {
            // Only the discarded /run root needs to be bindable for an ordinary socket.
            error = SetMountAttr(rootFd, "run", {0, 0, MS_PRIVATE}, false);
            if (error)
                return error;
        }
        error = portoSock.Clone(TFile(), PORTO_SOCKET_PATH, false);
        if (error)
            return error;
    }
    error = CleanRoot(rootFd);
    if (error)
        return error;

    error = MountDev(rootFd, DevMount);
    if (error)
        return error;

    error = MountProcSys(rootFd, ProcMount, SysMount);
    if (error)
        return error;

    if (remountRun)
        return RemountRun(rootFd, DevMount, portoSock);
    if (!inheritRun)
        return MountRun(rootFd, DevMount, portoSock);
    return OK;
}

TError TMountNamespace::Setup() {
    TMountFd rootFd, traceFd, portoSock;
    std::vector<std::pair<const TBindMount *, TMountFd>> sources;

    auto error = SetMountAttr(TFile(), "/", {0, 0, MS_SLAVE}, true);
    if (error)
        return error;

    if (EnableTracefs) {
        error = traceFd.Clone(TFile(), "/sys/kernel/tracing", false);
        if (error)
            L_WRN("Cannot clone tracefs: {}", error);
    }

    if (!ProcMount) {
        error = MakeProcSys(ProcMount, SysMount, false);
        if (error)
            return error;
    }

    error = OpenRoot(rootFd);
    if (error)
        return error;

    error = OpenBindSources(sources);
    if (error)
        return error;

    if (RootRo) {
        error = rootFd.SetAttr(MOUNT_ATTR_RDONLY, 0, false);
        if (error)
            return error;
    }

    error = MountFilesystems(rootFd, portoSock);
    if (error)
        return error;

    error = MountTraceFs(SysMount, traceFd);
    if (error)
        L_WRN("Cannot mount tracefs: {}", error);

    for (auto &bind: sources) {
        error = bind.first->Mount(bind.second, BindCred, Root);
        if (error)
            return error;
    }
    error = rootFd.Chdir();
    if (error)
        return error;

    if (!Root.IsRoot()) {
        error = rootFd.PivotRoot();
        if (error)
            return error;
    }
    for (const auto &link: Symlink) {
        error = CreateSymlink(link.first, link.second);
        if (error)
            return error;
    }
    // Userns enables shared propagation after installing the locked tree.
    // MS_SLAVE preserves unbindable mounts; their recursive clone will fail at startup.
    return rootFd.SetPropagation(InsideUserNs ? MS_SLAVE : MS_SHARED, true);
}

TError TMountNamespace::Enter(pid_t pid) {
    TError error;

    error = HostNs.Open("/proc/thread-self/ns/mnt");
    if (error)
        return error;

    error = ContainerNs.Open(pid, "ns/mnt");
    if (error)
        return error;

    if (unshare(CLONE_FS))
        return TError::System("unshare(CLONE_FS)");

    error = ContainerNs.SetNs(CLONE_NEWNS);
    if (error)
        return error;

    error = TPath("/").Chdir();
    if (error) {
        PORTO_ASSERT(!Leave());
        return error;
    }

    return OK;
}

TError TMountNamespace::Leave() {
    TError error;

    error = HostNs.SetNs(CLONE_NEWNS);
    if (error)
        return error;

    error = TPath("/").Chdir();
    if (error)
        return error;

    return OK;
}

TError TMountNamespace::CreateSymlink(const TPath &symlink, const TPath &target) {
    TPath sym = symlink.AbsolutePath(Cwd).NormalPath();
    TPath sym_dir = sym.DirNameNormal();
    TPath sym_name = sym.BaseNameNormal();
    TError error;
    TFile dir;

    for (auto &name: sym_dir.Components()) {
        error = dir ? dir.OpenDirAt(dir, name) : dir.OpenDir(name);
        if (!error)
            continue;
        if (error.Errno != ENOENT)
            return error;
        if (Root.IsRoot()) {
            error = dir.WriteAccess(BindCred);
            if (error)
                return error;
        }
        error = dir.MkdirAt(name, 0775);
        if (error)
            return error;
        error = dir.OpenDirStrictAt(dir, name);
        if (error)
            return error;
        error = dir.Chown(BindCred);
        if (error)
            return error;
    }

    if (Root.IsRoot()) {
        error = dir.WriteAccess(BindCred);
        if (error)
            return error;
    }

    TPath tgt = target.AbsolutePath(Cwd).NormalPath().RelativePath(sym_dir);
    TPath cur_tgt;

    if (!dir.ReadlinkAt(sym_name, cur_tgt)) {
        if (!target) {
            L_ACT("symlink {} remove {}", sym, cur_tgt);
            error = dir.UnlinkAt(sym_name);
        } else if (cur_tgt == tgt) {
            L_ACT("symlink {} already points to {}", sym, tgt);
            // note there is no error variable using,
            // so error from calls above could be propagated in return statement
        } else {
            L_ACT("symlink {} replace {} with {}", sym, cur_tgt, tgt);
            TPath sym_next = ".next_" + sym_name.ToString();
            (void)dir.UnlinkAt(sym_next);
            error = dir.SymlinkAt(sym_next, tgt);
            if (error)
                return error;

            error = dir.ChownAt(sym_next, BindCred);
            if (error)
                return error;

            error = dir.RenameAt(sym_next, sym_name);
        }
    } else {
        L_ACT("symlink {} to {}", sym, tgt);
        error = dir.SymlinkAt(sym_name, tgt);
        if (error)
            return error;

        error = dir.ChownAt(sym_name, BindCred);
    }

    return error;
}
