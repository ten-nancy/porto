#include "device.hpp"

#include "cgroup.hpp"
#include "client.hpp"
#include "util/log.hpp"

extern "C" {
#include <fcntl.h>
#include <linux/kdev_t.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
}

TError TDevice::CheckPath(const TPath &path) {
    if (!path.IsNormal())
        return TError(EError::InvalidValue, "Non-normalized device path: {}", path);

    if (!path.IsInside("/dev"))
        return TError(EError::InvalidValue, "Device path not in /dev: {}", path);

    return OK;
}

TError TDevice::Parse(const TTuple &opt, const TClient &client) {
    if (opt.size() < 2 || opt.size() > 6)
        return TError(EError::InvalidValue, "Invalid device config: " + MergeEscapeStrings(opt, ' '));

    rpc::TContainerDevice spec;
    spec.set_device(opt[0]);
    spec.set_access(opt[1]);
    if (opt.size() > 2)
        spec.set_path(opt[2]);
    if (opt.size() > 3)
        spec.set_mode(opt[3]);
    if (opt.size() > 4)
        spec.set_user(opt[4]);
    if (opt.size() > 5)
        spec.set_group(opt[5]);
    return Load(spec, client);
}

TError TDevice::LoadAttributes(const rpc::TContainerDevice &spec, const TClient &client) {
    TCred owner(Uid, Gid);
    gid_t gid = Gid;
    unsigned mode = Mode & 0777;
    TError error;

    if (spec.has_user()) {
        error = client.ResolveUser(spec.user(), owner);
        if (error)
            return error;
    }
    if (spec.has_group()) {
        error = client.ResolveGroup(spec.group(), gid);
        if (error)
            return error;
    }
    if (spec.has_mode()) {
        error = StringToOct(spec.mode(), mode);
        if (error)
            return error;
        if (mode & ~0777)
            return TError(EError::InvalidValue, "Invalid device mode: " + spec.mode());
    }

    if (!client.Cred.IsRootUser() && client.Cred.GetUid() != Uid &&
        (owner.GetUid() != Uid || gid != Gid || (mode & ~Mode)))
        return TError(EError::Permission, "{} cannot change device {} ownership or permissions", client.Cred.ToString(),
                      Path);

    Uid = owner.GetUid();
    Gid = gid;
    Mode = (Mode & ~0777) | mode;
    return OK;
}

std::string TDevice::FormatNode() const {
    return fmt::format("{}:{}", major(Node), Wildcard ? "*" : std::to_string(minor(Node)));
}

std::string TDevice::FormatAccess() const {
    std::string perm;

    if (MayRead)
        perm += "r";
    if (MayWrite)
        perm += "w";
    if (MayMknod)
        perm += "m";
    if (Wildcard)
        perm += "*";
    if (perm == "")
        perm = "-";
    if (Optional)
        perm += "?";

    return perm;
}

std::string TDevice::Format(const TClient &client) const {
    rpc::TContainerDevice spec;
    Dump(spec, client);
    return fmt::format("{} {} {} {} {} {}", spec.device(), spec.access(), spec.path(), spec.mode(), spec.user(),
                       spec.group());
}

TError TDevice::Load(const rpc::TContainerDevice &spec, const TClient &client) {
    Path = spec.device();
    PathInside = spec.has_path() ? spec.path() : spec.device();
    auto error = CheckPath(Path);
    if (error)
        return error;
    error = CheckPath(PathInside);
    if (error)
        return error;

    auto &access = spec.access();
    if (access.find_first_not_of("rwm*?-") != std::string::npos)
        return TError(EError::InvalidValue, "Invalid access: " + access);

    MayRead = access.find('r') != std::string::npos;
    MayWrite = access.find('w') != std::string::npos;
    Wildcard = access.find('*') != std::string::npos;
    Optional = access.find_first_of("?-") != std::string::npos;
    MayMknod = access.find('m') != std::string::npos || ((MayRead || MayWrite) && !Wildcard);

    if (Wildcard && !client.Cred.IsRootUser())
        return TError(EError::Permission, "{} cannot setup wildcard {}", client.Cred.ToString(), Path);

    struct stat st;
    error = Path.StatFollow(st);
    if (error) {
        if (error.Errno == ENOENT)
            return TError(EError::DeviceNotFound, "Device {} does not exist", Path);
        return error;
    }
    if (!S_ISCHR(st.st_mode) && !S_ISBLK(st.st_mode))
        return TError(EError::DeviceNotFound, "Not a device node: {}", Path);

    // FIXME check acl
    if (MayRead && !TFile::Access(st, client.Cred, TFile::R))
        return TError(EError::Permission, "{} cannot read device {}", client.Cred.ToString(), Path);
    if (MayWrite && !TFile::Access(st, client.Cred, TFile::W))
        return TError(EError::Permission, "{} cannot write device {}", client.Cred.ToString(), Path);

    Node = st.st_rdev;
    Uid = st.st_uid;
    Gid = st.st_gid;
    Mode = st.st_mode;
    return LoadAttributes(spec, client);
}

void TDevice::Dump(rpc::TContainerDevice &dev, const TClient &client) const {
    dev.set_device(Path.ToString());
    dev.set_access(FormatAccess());
    dev.set_path(PathInside.ToString());
    dev.set_mode(fmt::format("{:#o}", Mode & 0777));

    TCred owner(Uid, Gid);
    dev.set_user(client.ResolveUser(owner));
    dev.set_group(client.ResolveGroup(owner));
}

TError TDevice::Makedev(const TFile &dev, const TCred &cred) const {
    TFile dir, node;
    auto error = dir.CreateDirAllAt(dev, PathInside.RelativePath("/dev").DirName(),
                                    {0755, cred, RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS});
    if (error)
        return error;

    if (Wildcard || !MayMknod)
        return OK;

    auto name = PathInside.BaseName();
    error = dir.MknodAt(name, Mode, Node);
    if (error && error.Errno != EEXIST)
        return error;
    if (!error)
        L_ACT("Make {} device node {} {}:{} {:#o} {}:{}", S_ISBLK(Mode) ? "blk" : "chr", PathInside, major(Node),
              minor(Node), Mode & 0777, Uid, Gid);

    struct open_how how = {};
    how.flags = O_PATH | O_NOFOLLOW | O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
    error = node.OpenHow(dir.Fd, name, how);
    if (error)
        return error;

    struct stat st;
    error = node.Stat(st);
    if (error)
        return error;
    if ((st.st_mode & S_IFMT) != (Mode & S_IFMT) || st.st_rdev != Node)
        return TError(EError::Busy, "Different device node {} {:#o} {}:{} in container", PathInside, st.st_mode,
                      major(st.st_rdev), minor(st.st_rdev));

    TPath procPath(fmt::format("/proc/thread-self/fd/{}", node.Fd));
    if (st.st_mode != Mode) {
        L_ACT("Update device node {} permissions {:#o}", PathInside, Mode & 0777);
        error = procPath.Chmod(Mode & 0777);
        if (error)
            return error;
    }
    if (st.st_uid != Uid || st.st_gid != Gid) {
        L_ACT("Update device node {} owner {}:{}", PathInside, Uid, Gid);
        return procPath.Chown(Uid, Gid);
    }

    return OK;
}

TError TDevice::Remove(const TFile &dev, const TPath &path) {
    auto error = CheckPath(path);
    if (error)
        return error;
    auto relative = path.RelativePath("/dev");
    if (relative.DirName() == ".")
        return dev.UnlinkAt(relative);

    TFile dir;
    struct open_how how = {};
    how.flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS;
    error = dir.OpenHow(dev.Fd, relative.DirName(), how);
    if (error)
        return error;
    return dir.UnlinkAt(relative.BaseName());
}

TError TDevices::Parse(const std::string &str, const TClient &client) {
    for (const auto &cfg: SplitEscapedString(str, ' ', ';')) {
        TDevice device;
        auto error = device.Parse(cfg, client);
        if (error) {
            if (error == EError::DeviceNotFound && (device.Optional || AllOptional)) {
                L("Skip optional device: {}", error);
                continue;
            }
            return error;
        }
        if (device.MayRead || device.MayWrite || !device.MayMknod)
            NeedCgroup = true;
        Devices.push_back(device);
    }
    return OK;
}

std::string TDevices::Format(const TClient &client) const {
    std::string str;
    for (const auto &device: Devices)
        str += device.Format(client) + "; ";
    return str;
}

TError TDevices::Makedevs(const TFile &dev, const TCred &cred) const {
    for (const auto &device: Devices) {
        if (!device.Allowed())
            continue;

        auto error = device.Makedev(dev, cred);
        if (error)
            return error;
    }

    return OK;
}

struct TDeviceRule {
    char Mode;
    std::string Node;
    char Action;

    bool operator==(const TDeviceRule &o) {
        return Mode == o.Mode && Node == o.Node && Action == o.Action;
    }

    static std::vector<TDeviceRule> Flatten(const TDevices &devices) {
        std::vector<TDeviceRule> rules;
        for (auto &dev: devices.Devices) {
            auto mode = S_ISBLK(dev.Mode) ? 'b' : 'c';
            auto node = dev.FormatNode();
            if (dev.MayRead)
                rules.push_back({mode, node, 'r'});
            if (dev.MayWrite)
                rules.push_back({mode, node, 'w'});
            if (dev.MayMknod)
                rules.push_back({mode, node, 'm'});
        }
        return rules;
    }

    static TError Parse(const TCgroup &cg, std::vector<TDeviceRule> &rules) {
        std::vector<std::string> lines;
        auto error = CgroupDriver.DevicesSubsystem->GetList(cg, lines);
        return error ?: Parse(lines, rules);
    }

    static TError Parse(const TTuple &lines, std::vector<TDeviceRule> &rules) {
        rules.clear();

        for (auto &line: lines) {
            auto invalidLine = TError(EError::Unknown, "Invalid device rule: '{}'", line);

            /* a|b|c <device> [r][w][m] */
            auto toks = SplitString(line, ' ');
            if (toks.size() != 3)
                return invalidLine;

            if (toks[0].size() != 1)
                return invalidLine;
            if (toks[0][0] != 'b' && toks[0][0] != 'c' && toks[0][0] != 'a')
                return invalidLine;

            auto mode = toks[0][0];
            auto node = toks[1];

            for (auto x: toks[2]) {
                if (x != 'r' && x != 'w' && x != 'm')
                    return invalidLine;
                rules.push_back({mode, node, x});
            }
        }

        return OK;
    }

    static TError Apply(const TCgroup &cg, const std::vector<TDeviceRule> &rules, bool allow) {
        std::map<std::pair<char, std::string>, std::string> grouped;

        for (auto &r: rules)
            grouped[std::make_pair(r.Mode, r.Node)].push_back(r.Action);

        for (auto &p: grouped) {
            auto s = fmt::format("{} {} {}", p.first.first, p.first.second, p.second);
            auto error =
                allow ? CgroupDriver.DevicesSubsystem->SetAllow(cg, s) : CgroupDriver.DevicesSubsystem->SetDeny(cg, s);
            if (error)
                return error;
        }
        return OK;
    }
};

TError TDevices::Apply(const TCgroup &cg) const {
    std::vector<TDeviceRule> curr;
    auto error = TDeviceRule::Parse(cg, curr);
    if (error)
        return error;

    auto next = TDeviceRule::Flatten(*this);

    // symmetrical difference
    std::vector<TDeviceRule> allow, deny;
    for (const auto &r: curr) {
        if (std::find(next.begin(), next.end(), r) == next.end())
            deny.push_back(r);
    }
    for (const auto &r: next) {
        if (std::find(curr.begin(), curr.end(), r) == curr.end())
            allow.push_back(r);
    }

    error = TDeviceRule::Apply(cg, deny, false);
    if (error)
        return error;
    error = TDeviceRule::Apply(cg, allow, true);
    if (error)
        return error;

    return OK;
}

TError TDevices::InitDefault() {
    TError error;

    Devices = {
        {"/dev/null", MKDEV(1, 3)},    {"/dev/zero", MKDEV(1, 5)},    {"/dev/full", MKDEV(1, 7)},
        {"/dev/random", MKDEV(1, 8)},  {"/dev/urandom", MKDEV(1, 9)}, {"/dev/tty", MKDEV(5, 0)},
        {"/dev/console", MKDEV(1, 3)}, {"/dev/ptmx", MKDEV(5, 2)},    {"/dev/pts/*", MKDEV(136, 0)},
    };

    Devices[6].Path = "/dev/null";
    Devices[7].MayMknod = false;
    Devices[8].Wildcard = true;
    Devices[8].MayMknod = false;

    AllOptional = true;

    error = Parse(config().container().extra_devices(), SystemClient);
    if (error)
        return error;

    return OK;
}

TDevices &TDevices::Merge(const TDevices &other) {
    for (auto &dev: other.Devices) {
        auto it = std::find_if(Devices.begin(), Devices.end(),
                               [&dev](const TDevice &d) { return d.PathInside == dev.PathInside; });
        if (it != Devices.end()) {
            *it = dev;
        } else {
            Devices.push_back(dev);
        }
    }
    return *this;
}

bool TDevices::operator<=(const TDevices &other) const {
    for (auto &dev: Devices) {
        if (!dev.Allowed())
            continue;

        auto it = std::find_if(other.Devices.begin(), other.Devices.end(),
                               [&dev](const TDevice &d) { return d.Node == dev.Node; });
        if (it == other.Devices.end())
            return false;

        if (dev.MayRead > it->MayRead || dev.MayWrite > it->MayWrite || dev.MayMknod > it->MayMknod)
            return false;
    }
    return true;
}
