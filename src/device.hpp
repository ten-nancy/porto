#pragma once

#include <string>

#include "cgroup.hpp"
#include "util/cred.hpp"
#include "util/path.hpp"
#include "util/string.hpp"

class TCgroup;
class TClient;

struct TDevice {
    TPath Path;
    TPath PathInside;

    dev_t Node = 0;
    // Stored ownership is always relative to the host user namespace.
    uid_t Uid = 0;
    gid_t Gid = 0;
    mode_t Mode = S_IFCHR | 0666;

    bool MayRead = true;
    bool MayWrite = true;
    bool MayMknod = true;

    bool Wildcard = false;
    bool Optional = false;

    static TError CheckPath(const TPath &path);

    TDevice() {}
    TDevice(const TPath &path, dev_t node)
        : Path(path),
          PathInside(path),
          Node(node)
    {}

    TError Parse(const TTuple &opt, const TClient &client);
    TError LoadAttributes(const rpc::TContainerDevice &spec, const TClient &client);
    std::string FormatNode() const;
    std::string FormatAccess() const;
    std::string Format(const TClient &client) const;
    TError Makedev(const TFile &dev, const TCred &cred) const;
    static TError Remove(const TFile &dev, const TPath &path);

    TError Load(const rpc::TContainerDevice &dev, const TClient &client);
    void Dump(rpc::TContainerDevice &dev, const TClient &client) const;

    bool Allowed() const {
        return MayRead || MayWrite || MayMknod;
    }
};

struct TDevices {
    std::vector<TDevice> Devices;
    bool NeedCgroup = false;
    bool AllOptional = false;

    TDevices() = default;
    TDevices(const TDevices &other) = default;
    TDevices(TDevices &&other) = default;

    TDevices &operator=(const TDevices &other) = default;

    TError Parse(const std::string &str, const TClient &client);
    std::string Format(const TClient &client) const;

    TError Makedevs(const TFile &dev, const TCred &cred) const;
    TError Apply(const TCgroup &cg) const;

    TError InitDefault();
    TDevices &Merge(const TDevices &devices);

    std::set<TPath> AllowedPaths() const {
        std::set<TPath> paths;
        for (auto &dev: Devices) {
            if (dev.Allowed())
                paths.insert(dev.PathInside);
        }
        return paths;
    }

    TDevices operator|(const TDevices &other) {
        return TDevices(*this).Merge(other);
    }

    bool operator<=(const TDevices &other) const;
};
