// SPDX-License-Identifier: MIT
#include "kavrune/storage.hpp"
#include <gio/gunixfdlist.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <functional>
#include <linux/fs.h>
#include <map>
#include <memory>
#include <mutex>
#include <pwd.h>
#include <set>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <thread>
#include <unistd.h>

namespace kavrune {
namespace {
namespace fs = std::filesystem;
constexpr const char* service = "org.freedesktop.UDisks2";
constexpr const char* base = "/org/freedesktop/UDisks2";
constexpr const char* block_iface = "org.freedesktop.UDisks2.Block";
constexpr const char* drive_iface = "org.freedesktop.UDisks2.Drive";
constexpr const char* partition_iface = "org.freedesktop.UDisks2.Partition";
constexpr const char* filesystem_iface = "org.freedesktop.UDisks2.Filesystem";
constexpr const char* swap_iface = "org.freedesktop.UDisks2.Swapspace";
constexpr const char* table_iface = "org.freedesktop.UDisks2.PartitionTable";
constexpr int dbus_query_timeout_ms = 30000;
constexpr int dbus_polkit_timeout_ms = G_MAXINT;
using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
Variant variant(GVariant* value) { return Variant(value, &g_variant_unref); }
using Objects = std::map<std::string, Variant>;

void check_cancelled(const std::atomic_bool* cancel) {
    if (cancel && cancel->load(std::memory_order_relaxed)) throw Cancelled();
}

// Bridges an atomic cancellation flag (from UI or signal handler) to GIO's
// GCancellable so synchronous D-Bus and Polkit waits abort cleanly.
class CancelWatcher {
    GCancellable* cancellable_ = nullptr;
    std::atomic_bool done_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread watcher_;
public:
    explicit CancelWatcher(const std::atomic_bool* cancel) : cancellable_(g_cancellable_new()) {
        if (!cancel) return;
        if (cancel->load(std::memory_order_relaxed)) {
            g_cancellable_cancel(cancellable_);
            return;
        }
        watcher_ = std::thread([this, cancel] {
            std::unique_lock<std::mutex> lock(mutex_);
            while (!done_.load(std::memory_order_relaxed)) {
                if (cancel->load(std::memory_order_relaxed)) {
                    g_cancellable_cancel(cancellable_);
                    break;
                }
                cv_.wait_for(lock, std::chrono::milliseconds(25));
            }
        });
    }
    ~CancelWatcher() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_.store(true, std::memory_order_relaxed);
        }
        cv_.notify_all();
        if (watcher_.joinable()) watcher_.join();
        if (cancellable_) g_object_unref(cancellable_);
    }
    CancelWatcher(const CancelWatcher&) = delete;
    CancelWatcher& operator=(const CancelWatcher&) = delete;
    GCancellable* get() const { return cancellable_; }
};

[[noreturn]] void dbus_error(const std::string& action, GError* error, const std::atomic_bool* cancel = nullptr) {
    const bool cancelled = (error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) ||
        (cancel && cancel->load(std::memory_order_relaxed));
    std::string message = error ? error->message : "No response from the storage service";
    if (error) g_error_free(error);
    if (cancelled) throw Cancelled();
    throw Error(action + ": " + message);
}
bool is_remote_error(GError* error, const char* remote_name) {
    if (!error || !g_dbus_error_is_remote_error(error)) return false;
    gchar* name = g_dbus_error_get_remote_error(error);
    const bool matches = name && std::strcmp(name, remote_name) == 0;
    g_free(name);
    return matches;
}
bool is_dbus_method_unavailable(GError* error) {
    if (!error) return false;
    return g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE) ||
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED) ||
        is_remote_error(error, "org.freedesktop.DBus.Error.UnknownMethod") ||
        is_remote_error(error, "org.freedesktop.DBus.Error.UnknownInterface") ||
        is_remote_error(error, "org.freedesktop.UDisks2.Error.NotSupported");
}
Variant call(GDBusConnection* connection, const std::string& object, const char* interface,
             const char* method, GVariant* parameters, const GVariantType* reply_type,
             int timeout = dbus_query_timeout_ms, const std::atomic_bool* cancel = nullptr) {
    check_cancelled(cancel);
    CancelWatcher watcher(cancel);
    GError* error = nullptr;
    auto result = g_dbus_connection_call_sync(connection, service, object.c_str(), interface,
        method, parameters, reply_type, G_DBUS_CALL_FLAGS_NONE, timeout, watcher.get(), &error);
    if (!result) dbus_error(method, error, cancel);
    return variant(result);
}
int try_call_fd(GDBusConnection* connection, const std::string& object, const char* interface,
                const char* method, GVariant* parameters, int timeout, const std::atomic_bool* cancel,
                GError** out_error) {
    check_cancelled(cancel);
    CancelWatcher watcher(cancel);
    GError* error = nullptr;
    GUnixFDList* list = nullptr;
    auto reply = variant(g_dbus_connection_call_with_unix_fd_list_sync(connection, service,
        object.c_str(), interface, method, parameters, G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, timeout, nullptr, &list, watcher.get(), &error));
    if (!reply) {
        if (list) g_object_unref(list);
        if ((error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) ||
            (cancel && cancel->load(std::memory_order_relaxed))) {
            if (error) g_error_free(error);
            throw Cancelled();
        }
        if (out_error) { *out_error = error; return -1; }
        dbus_error(method, error, cancel);
    }
    gint index = -1;
    g_variant_get(reply.get(), "(h)", &index);
    const int fd = list ? g_unix_fd_list_get(list, index, &error) : -1;
    if (list) g_object_unref(list);
    if (fd < 0) dbus_error("Receiving the storage file descriptor", error, cancel);
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd);
        throw Error("Cannot protect the storage file descriptor");
    }
    return fd;
}
Objects snapshot(GDBusConnection* connection, const std::atomic_bool* cancel = nullptr) {
    auto reply = call(connection, base, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
                      nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"), dbus_query_timeout_ms, cancel);
    auto entries = variant(g_variant_get_child_value(reply.get(), 0));
    GVariantIter iterator;
    g_variant_iter_init(&iterator, entries.get());
    const gchar* path = nullptr;
    GVariant* interfaces = nullptr;
    Objects objects;
    while (g_variant_iter_next(&iterator, "{&o@a{sa{sv}}}", &path, &interfaces))
        objects.emplace(path, variant(interfaces));
    return objects;
}
Variant properties(const Objects& objects, const std::string& path, const char* interface) {
    auto object = objects.find(path);
    if (object == objects.end()) return variant(nullptr);
    return variant(g_variant_lookup_value(object->second.get(), interface, G_VARIANT_TYPE("a{sv}")));
}
std::string string_property(GVariant* properties, const char* key, bool object_path = false) {
    if (!properties) return {};
    const gchar* value = nullptr;
    if (!g_variant_lookup(properties, key, object_path ? "&o" : "&s", &value)) return {};
    return value;
}
bool boolean_property(GVariant* properties, const char* key, bool fallback = false) {
    gboolean value = fallback;
    if (properties) g_variant_lookup(properties, key, "b", &value);
    return value;
}
uint64_t integer_property(GVariant* properties, const char* key) {
    guint64 value = 0;
    if (properties) g_variant_lookup(properties, key, "t", &value);
    return value;
}
std::string bytestring(GVariant* value) {
    if (!value || !g_variant_is_of_type(value, G_VARIANT_TYPE("ay"))) return {};
    gsize size = 0;
    const auto* bytes = static_cast<const char*>(g_variant_get_fixed_array(value, &size, 1));
    if (size == 0 || !bytes || bytes[size - 1] != '\0') return {};
    if (std::memchr(bytes, '\0', size - 1)) return {};
    return std::string(bytes, size - 1);
}
std::string device_path(GVariant* properties) {
    auto value = variant(g_variant_lookup_value(properties, "Device", G_VARIANT_TYPE("ay")));
    return bytestring(value.get());
}
std::vector<std::string> mountpoints(GVariant* properties) {
    std::vector<std::string> paths;
    if (!properties) return paths;
    auto value = variant(g_variant_lookup_value(properties, "MountPoints", G_VARIANT_TYPE("aay")));
    if (!value) return paths;
    for (gsize index = 0; index < g_variant_n_children(value.get()); ++index) {
        auto entry = variant(g_variant_get_child_value(value.get(), index));
        auto path = bytestring(entry.get());
        if (!path.empty()) paths.push_back(path);
    }
    return paths;
}
std::string unescape_mount(const std::string& encoded) {
    std::string result;
    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '\\' && i + 3 < encoded.size() &&
            encoded[i + 1] >= '0' && encoded[i + 1] <= '7' &&
            encoded[i + 2] >= '0' && encoded[i + 2] <= '7' &&
            encoded[i + 3] >= '0' && encoded[i + 3] <= '7') {
            const unsigned value = (encoded[i + 1] - '0') * 64U +
                (encoded[i + 2] - '0') * 8U + (encoded[i + 3] - '0');
            if (value == 0 || value > 255) throw Error("Invalid kernel mount path");
            result += static_cast<char>(value);
            i += 3;
        } else result += encoded[i];
    }
    return result;
}
uint64_t parse_device_number(const std::string& text) {
    const auto colon = text.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == text.size() ||
        text.find(':', colon + 1) != std::string::npos ||
        std::any_of(text.begin(), text.end(), [](char c) { return c != ':' && (c < '0' || c > '9'); }))
        throw Error("Invalid kernel device number");
    unsigned major_number = 0, minor_number = 0;
    char separator = 0;
    std::istringstream input(text);
    if (!(input >> major_number >> separator >> minor_number) || separator != ':' ||
        input.peek() != std::char_traits<char>::eof())
        throw Error("Invalid kernel device number");
    auto number = makedev(major_number, minor_number);
    if (major(number) != major_number || minor(number) != minor_number)
        throw Error("Kernel device number is out of range");
    return static_cast<uint64_t>(number);
}
std::string read_line(const fs::path& path) {
    std::ifstream input(path);
    std::string line;
    if (!input || !std::getline(input, line)) throw Error("Cannot read storage topology: " + path.string());
    return line;
}
struct Mount {
    uint64_t number = 0;
    std::string path, filesystem, source, super_options, id, parent;
};
std::vector<Mount> parse_mounts(std::istream& input) {
    std::vector<Mount> mounts;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream fields(line);
        std::string id, parent, number, root, path, options, token, filesystem, source, super_options;
        if (!(fields >> id >> parent >> number >> root >> path >> options))
            throw Error("Cannot interpret system mount information");
        bool separator = false;
        while (fields >> token) if (token == "-") { separator = true; break; }
        if (!separator || !(fields >> filesystem >> source)) throw Error("Incomplete system mount information");
        if (fields >> super_options) super_options = unescape_mount(super_options);
        mounts.push_back({parse_device_number(number), unescape_mount(path), filesystem, unescape_mount(source), super_options, id, parent});
    }
    if (!input.eof()) throw Error("Cannot finish reading system mount information");
    if (mounts.empty()) throw Error("No system mount information is available");
    return mounts;
}
struct Topology {
    fs::path mountinfo = "/proc/self/mountinfo";
    fs::path sys_dev_block = "/sys/dev/block";
    fs::path btrfs_fs = "/sys/fs/btrfs";
    fs::path udev_data = "/run/udev/data";
    fs::path zfs_kstat = "/proc/spl/kstat/zfs";
    fs::path swaps = "/proc/swaps";
    fs::path dev_disk_by_label = "/dev/disk/by-label";
    fs::path dev_zvol = "/dev/zvol";
    std::map<std::string, std::set<uint64_t>> udisks_zfs_members;
    const std::vector<Mount>* mounts_override = nullptr;
    std::function<uint64_t(const std::string&)> stat_rdev_override;
    std::function<std::string(const std::string&)> canonical_override;
};
const Topology& default_topology() {
    static const Topology instance;
    return instance;
}
std::vector<Mount> read_mounts(const Topology& topology = default_topology()) {
    if (topology.mounts_override) return *topology.mounts_override;
    std::ifstream input(topology.mountinfo);
    if (!input) throw Error("Cannot read the current system mounts");
    return parse_mounts(input);
}
std::string trim_ascii(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '\t'))
        text.pop_back();
    size_t start = 0;
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) ++start;
    return text.substr(start);
}
std::string decode_udev_escaped(const std::string& encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '\\' && i + 3 < encoded.size() && encoded[i + 1] == 'x') {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(encoded[i + 2]), lo = hex(encoded[i + 3]);
            if (hi >= 0 && lo >= 0) {
                const int val = (hi << 4) | lo;
                if (val == 0) throw Error("Embedded NUL in udev property");
                out += static_cast<char>(val);
                i += 3;
                continue;
            }
        }
        out += encoded[i];
    }
    return out;
}
std::string ascii_lower(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}
bool read_usb_hardware_identity(const fs::path& sysfs_block_path, std::string& usb_port, std::string& usb_vid, std::string& usb_pid) {
    usb_port.clear();
    usb_vid.clear();
    usb_pid.clear();
    std::error_code ec;
    fs::path dir = fs::weakly_canonical(sysfs_block_path, ec);
    if (ec || dir.empty()) dir = sysfs_block_path;
    for (unsigned depth = 0; depth < 32 && !dir.empty(); ++depth) {
        const auto vid_file = dir / "idVendor";
        const auto pid_file = dir / "idProduct";
        const auto devpath_file = dir / "devpath";
        if (fs::is_regular_file(vid_file, ec) && fs::is_regular_file(pid_file, ec) && fs::is_regular_file(devpath_file, ec)) {
            bool subsystem_ok = true;
            const auto subsystem_link = dir / "subsystem";
            if (fs::exists(subsystem_link, ec)) {
                const auto target = fs::read_symlink(subsystem_link, ec);
                if (!ec && target.filename() != "usb") subsystem_ok = false;
            }
            if (subsystem_ok) {
                const auto vid = ascii_lower(trim_ascii(read_line(vid_file)));
                const auto pid = ascii_lower(trim_ascii(read_line(pid_file)));
                const auto devpath = trim_ascii(read_line(devpath_file));
                if (!vid.empty() && !pid.empty() && !devpath.empty()) {
                    usb_vid = vid;
                    usb_pid = pid;
                    usb_port = dir.filename().string() + " (devpath " + devpath + ")";
                    return true;
                }
            }
        }
        const auto parent = dir.parent_path();
        if (parent == dir || parent.empty()) break;
        dir = parent;
    }
    return false;
}
fs::path sysfs_for(uint64_t number, const Topology& topology = default_topology()) {
    const auto native = static_cast<dev_t>(number);
    return fs::canonical(topology.sys_dev_block / (std::to_string(major(native)) + ":" + std::to_string(minor(native))));
}
bool within(const std::string& path, const std::string& parent) {
    return path == parent || (path.starts_with(parent) && (parent == "/" || path[parent.size()] == '/'));
}
bool pseudo_filesystem(const std::string& type) {
    if (type.starts_with("cgroup")) return true;
    static const std::set<std::string> pseudo = {"proc", "sysfs", "devtmpfs", "devpts", "tmpfs", "ramfs",
        "cgroup", "cgroup2", "securityfs", "pstore", "debugfs", "tracefs", "configfs", "mqueue",
        "hugetlbfs", "fusectl", "rpc_pipefs", "binfmt_misc", "efivarfs", "bpf", "nsfs", "autofs",
        "selinuxfs", "sockfs", "pipefs", "anon_inodefs"};
    return pseudo.contains(type);
}
bool appimage_fuse_mount(const Mount& mount) {
    if (!mount.filesystem.starts_with("fuse.") || major(static_cast<dev_t>(mount.number)) != 0) return false;
    if (mount.filesystem == "fuse.squashfuse" || mount.filesystem == "fuse.appimage" ||
        mount.filesystem == "fuse.appimaged" || mount.filesystem == "fuse.dwarfs")
        return true;
    const auto leaf = fs::path(mount.path).filename().string();
    if (leaf.starts_with(".mount_")) return true;
    const auto lower_fs = ascii_lower(mount.filesystem);
    const auto lower_src = ascii_lower(mount.source);
    return lower_fs.find("appimage") != std::string::npos || lower_src.find(".appimage") != std::string::npos;
}
bool network_or_portal_filesystem(const Mount& mount) {
    static const std::set<std::string> net_or_portal = {
        "nfs", "nfs4", "cifs", "smb3", "smbfs", "9p", "virtiofs", "ceph", "glusterfs", "afs",
        "fuse.sshfs", "fuse.rclone", "fuse.gvfsd-fuse", "fuse.portal", "fuse.xdg-document-portal",
        "fuse.s3fs", "fuse.gcsfuse", "fuse.curlftpfs"
    };
    return net_or_portal.contains(mount.filesystem) || appimage_fuse_mount(mount);
}
bool is_overlay_filesystem(const Mount& mount) {
    return mount.filesystem == "overlay" || mount.filesystem == "fuse.fuse-overlayfs";
}
struct OverlayLayers {
    bool has_layer_options = false;
    std::vector<std::string> paths;
};
OverlayLayers parse_overlay_layers(const Mount& mount) {
    OverlayLayers result;
    if (mount.super_options.empty()) return result;
    std::vector<std::string> options_list;
    std::string current;
    for (size_t i = 0; i < mount.super_options.size(); ++i) {
        const char ch = mount.super_options[i];
        if (ch == '\\' && i + 1 < mount.super_options.size()) {
            current += ch;
            current += mount.super_options[++i];
        } else if (ch == ',') {
            options_list.push_back(std::move(current));
            current.clear();
        } else {
            current += ch;
        }
    }
    if (!current.empty()) options_list.push_back(std::move(current));

    auto unescape_overlay = [](const std::string& raw) {
        std::string out;
        out.reserve(raw.size());
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size()) {
                out += raw[++i];
            } else {
                out += raw[i];
            }
        }
        return out;
    };

    for (const auto& opt : options_list) {
        if (opt.starts_with("lowerdir=")) {
            result.has_layer_options = true;
            const std::string val = opt.substr(9);
            std::string entry;
            for (size_t i = 0; i < val.size(); ++i) {
                if (val[i] == '\\' && i + 1 < val.size()) {
                    entry += val[++i];
                } else if (val[i] == ':') {
                    if (!entry.empty()) result.paths.push_back(std::move(entry));
                    entry.clear();
                } else {
                    entry += val[i];
                }
            }
            if (!entry.empty()) result.paths.push_back(std::move(entry));
        } else if (opt.starts_with("upperdir=") || opt.starts_with("workdir=")) {
            result.has_layer_options = true;
            const auto eq = opt.find('=');
            const auto decoded = unescape_overlay(opt.substr(eq + 1));
            if (!decoded.empty()) result.paths.push_back(decoded);
        }
    }
    return result;
}
bool resolvable_mount_candidate(const Mount& mount) {
    if (major(static_cast<dev_t>(mount.number)) != 0) return true;
    if (mount.filesystem == "btrfs" || mount.filesystem == "zfs" || mount.filesystem == "fuseblk") return true;
    if (is_overlay_filesystem(mount)) {
        const auto layers = parse_overlay_layers(mount);
        return layers.has_layer_options && !layers.paths.empty();
    }
    return false;
}
std::set<uint64_t> mount_ancestors_with(const Mount& mount, const std::vector<Mount>& mounts, const Topology& topology,
                                        bool critical, std::set<size_t>& visited_mounts, unsigned depth);
std::set<uint64_t> file_ancestors_with(const std::string& path, const std::vector<Mount>& mounts,
                                       const Topology& topology, std::set<size_t>& visited_mounts, unsigned depth);
std::set<uint64_t> ancestors_with(uint64_t number, const Topology& topology, const std::vector<Mount>& mounts,
                                  std::set<size_t>& visited_mounts, unsigned depth);

uint64_t lookup_block_rdev(const std::string& path, const Topology& topology) {
    if (topology.stat_rdev_override) return topology.stat_rdev_override(path);
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || !S_ISBLK(st.st_mode)) return 0;
    return static_cast<uint64_t>(st.st_rdev);
}
std::string zfs_pool_name(const std::string& source) {
    if (source.empty()) return {};
    const auto slash = source.find('/');
    const auto pool = slash == std::string::npos ? source : source.substr(0, slash);
    if (pool.empty() || pool == "." || pool == ".." || pool.find('\0') != std::string::npos) return {};
    return pool;
}
std::set<uint64_t> zfs_pool_members(const std::string& pool, const Topology& topology) {
    std::set<uint64_t> members;
    if (pool.empty()) return members;
    if (const auto it = topology.udisks_zfs_members.find(pool); it != topology.udisks_zfs_members.end())
        members.insert(it->second.begin(), it->second.end());
    std::error_code ec;
    if (fs::is_directory(topology.udev_data, ec) && !ec) {
        for (const auto& entry : fs::directory_iterator(topology.udev_data, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) break;
            const auto name = entry.path().filename().string();
            if (name.size() < 4 || name[0] != 'b') continue;
            uint64_t dev = 0;
            try { dev = parse_device_number(name.substr(1)); } catch (const Error&) { continue; }
            std::ifstream file(entry.path());
            if (!file) continue;
            bool is_zfs = false;
            std::string label;
            std::string line;
            while (std::getline(file, line)) {
                if (line == "E:ID_FS_TYPE=zfs_member") is_zfs = true;
                else if (line.starts_with("E:ID_FS_LABEL=")) label = line.substr(14);
                else if (line.starts_with("E:ID_FS_LABEL_ENC=") && label.empty()) {
                    try { label = decode_udev_escaped(line.substr(18)); } catch (const Error&) {}
                }
            }
            if (is_zfs && label == pool) members.insert(dev);
        }
    }
    const auto by_label = topology.dev_disk_by_label / pool;
    if (const uint64_t dev = lookup_block_rdev(by_label.string(), topology); dev != 0)
        members.insert(dev);
    return members;
}
std::string zvol_pool_from_udev(uint64_t number, const Topology& topology) {
    const auto native = static_cast<dev_t>(number);
    const auto udev_file = topology.udev_data / ("b" + std::to_string(major(native)) + ":" + std::to_string(minor(native)));
    std::ifstream file(udev_file);
    if (file) {
        std::string line;
        while (std::getline(file, line)) {
            if (line.starts_with("S:zvol/")) {
                const auto rest = line.substr(7);
                const auto slash = rest.find('/');
                if (slash != std::string::npos && slash > 0) return rest.substr(0, slash);
            }
        }
    }
    std::error_code ec;
    if (fs::is_directory(topology.dev_zvol, ec) && !ec) {
        for (const auto& pool_entry : fs::directory_iterator(topology.dev_zvol, fs::directory_options::skip_permission_denied, ec)) {
            if (!pool_entry.is_directory(ec)) continue;
            for (const auto& item : fs::recursive_directory_iterator(pool_entry.path(), fs::directory_options::skip_permission_denied, ec)) {
                if (lookup_block_rdev(item.path().string(), topology) == number)
                    return pool_entry.path().filename().string();
            }
        }
    }
    return {};
}
std::set<std::string> active_zfs_pools(const Topology& topology, const std::vector<Mount>& mounts) {
    std::set<std::string> pools;
    for (const auto& mount : mounts) {
        if (mount.filesystem == "zfs") {
            const auto pool = zfs_pool_name(mount.source);
            if (!pool.empty()) pools.insert(pool);
        }
    }
    std::error_code ec;
    if (fs::is_directory(topology.zfs_kstat, ec) && !ec) {
        for (const auto& entry : fs::directory_iterator(topology.zfs_kstat, fs::directory_options::skip_permission_denied, ec)) {
            if (entry.is_directory(ec)) {
                const auto name = entry.path().filename().string();
                if (!name.empty() && name != "." && name != "..") pools.insert(name);
            }
        }
    }
    return pools;
}
std::set<uint64_t> zfs_pool_ancestors(const std::string& pool, const Topology& topology,
                                      const std::vector<Mount>& mounts, std::set<size_t>& visited_mounts, unsigned depth) {
    const auto members = zfs_pool_members(pool, topology);
    if (members.empty()) throw Error("Cannot resolve every device in a ZFS pool");
    std::set<uint64_t> result;
    for (const auto member : members) {
        const auto backing = ancestors_with(member, topology, mounts, visited_mounts, depth + 1);
        result.insert(backing.begin(), backing.end());
    }
    return result;
}
void resolve_ancestors_with(uint64_t number, const Topology& topology, const std::vector<Mount>& mounts,
                          std::set<uint64_t>& result, std::set<uint64_t>& visiting,
                          std::set<size_t>& visited_mounts, unsigned depth) {
    if (depth > 64 || !visiting.insert(number).second) throw Error("Storage topology is cyclic or too deep");
    auto node = sysfs_for(number, topology);
    if (fs::exists(node / "partition")) {
        resolve_ancestors_with(parse_device_number(read_line(node.parent_path() / "dev")),
                               topology, mounts, result, visiting, visited_mounts, depth + 1);
    } else {
        const auto slaves = node / "slaves";
        bool has_slaves = false;
        if (!fs::is_directory(slaves)) throw Error("Cannot inspect storage dependencies");
        for (const auto& entry : fs::directory_iterator(slaves)) {
            has_slaves = true;
            resolve_ancestors_with(parse_device_number(read_line(entry.path() / "dev")),
                                   topology, mounts, result, visiting, visited_mounts, depth + 1);
        }
        if (!has_slaves) {
            if (fs::exists(node / "loop" / "backing_file")) {
                auto backing = read_line(node / "loop" / "backing_file");
                if (backing.empty() || backing.front() != '/') throw Error("Cannot identify a loop device backing file");
                auto backing_devices = file_ancestors_with(unescape_mount(backing), mounts, topology, visited_mounts, depth + 1);
                result.insert(backing_devices.begin(), backing_devices.end());
            } else if (node.string().find("/devices/virtual/") != std::string::npos) {
                const auto name = node.filename().string();
                if (name.starts_with("zram")) {
                    // zram swap has no disk backing; it cannot be selected as a target.
                } else if (name.starts_with("zd")) {
                    const auto pool = zvol_pool_from_udev(number, topology);
                    if (!pool.empty()) {
                        const auto backing = zfs_pool_ancestors(pool, topology, mounts, visited_mounts, depth + 1);
                        result.insert(backing.begin(), backing.end());
                    } else {
                        bool resolved_any = false;
                        for (const auto& active_pool : active_zfs_pools(topology, mounts)) {
                            const auto members = zfs_pool_members(active_pool, topology);
                            if (members.empty()) continue;
                            for (const auto member : members) {
                                const auto backing = ancestors_with(member, topology, mounts, visited_mounts, depth + 1);
                                result.insert(backing.begin(), backing.end());
                            }
                            resolved_any = true;
                        }
                        if (!resolved_any) throw Error("A ZFS volume has unresolved physical storage");
                    }
                } else throw Error("A virtual block device has unresolved physical storage");
            } else result.insert(number);
        }
    }
    visiting.erase(number);
}
std::set<uint64_t> ancestors_with(uint64_t number, const Topology& topology, const std::vector<Mount>& mounts,
                                  std::set<size_t>& visited_mounts, unsigned depth) {
    std::set<uint64_t> result, visiting;
    resolve_ancestors_with(number, topology, mounts, result, visiting, visited_mounts, depth);
    return result;
}
[[maybe_unused]] std::set<uint64_t> ancestors(uint64_t number) {
    std::set<size_t> visited_mounts;
    return ancestors_with(number, default_topology(), {}, visited_mounts, 0);
}
std::set<uint64_t> btrfs_ancestors(const Mount& mount, const Topology& topology, const std::vector<Mount>& mounts,
                                   std::set<size_t>& visited_mounts, unsigned depth) {
    // Btrfs mountinfo can expose an anonymous device number. Resolve every member
    // through the kernel filesystem registry instead of trusting only mount.source.
    std::string source = mount.source;
    if (auto suffix = source.find('['); suffix != std::string::npos) source.resize(suffix);
    const uint64_t rdev = lookup_block_rdev(source, topology);
    if (rdev == 0)
        throw Error("Cannot resolve every device in a Btrfs filesystem");
    if (!fs::is_directory(topology.btrfs_fs)) throw Error("The Btrfs device registry is unavailable");
    for (const auto& filesystem : fs::directory_iterator(topology.btrfs_fs)) {
        const auto devices = filesystem.path() / "devices";
        if (!fs::is_directory(devices)) continue;
        std::set<uint64_t> members;
        for (const auto& entry : fs::directory_iterator(devices))
            members.insert(parse_device_number(read_line(entry.path() / "dev")));
        if (!members.contains(rdev)) continue;
        std::set<uint64_t> result;
        for (const auto member : members) {
            const auto backing = ancestors_with(member, topology, mounts, visited_mounts, depth + 1);
            result.insert(backing.begin(), backing.end());
        }
        return result;
    }
    throw Error("Cannot match the Btrfs filesystem to its complete device set");
}
std::string resolve_accessible_path(const std::string& raw, const Topology& topology) {
    if (topology.canonical_override) return topology.canonical_override(raw);
    std::error_code ec;
    const auto direct = fs::canonical(raw, ec);
    if (!ec) return direct.string();
    fs::path p = fs::path(raw).lexically_normal();
    std::vector<fs::path> suffix;
    while (!p.empty() && p != p.root_path()) {
        const auto resolved = fs::canonical(p, ec);
        if (!ec) {
            fs::path joined = resolved;
            for (auto it = suffix.rbegin(); it != suffix.rend(); ++it) joined /= *it;
            return joined.lexically_normal().string();
        }
        suffix.push_back(p.filename());
        p = p.parent_path();
    }
    return fs::path(raw).lexically_normal().string();
}
std::set<uint64_t> overlay_ancestors(const Mount& mount, const std::vector<Mount>& mounts, const Topology& topology,
                                     bool critical, std::set<size_t>& visited_mounts, unsigned depth) {
    const auto layers = parse_overlay_layers(mount);
    if (!layers.has_layer_options || layers.paths.empty())
        throw Error("This filesystem does not expose verifiable physical disk ancestry");
    const std::vector<Mount>& effective_mounts = mounts.empty() ? read_mounts(topology) : mounts;
    std::set<uint64_t> result;
    bool resolved_any_absolute = false;
    for (const auto& layer : layers.paths) {
        if (!layer.starts_with('/')) {
            if (critical) throw Error("An overlay filesystem layer uses an unresolvable relative path");
            continue;
        }
        resolved_any_absolute = true;
        const std::string resolved = resolve_accessible_path(layer, topology);
        size_t best_len = 0;
        std::vector<size_t> candidates;
        for (size_t i = 0; i < effective_mounts.size(); ++i) {
            if (visited_mounts.contains(i)) continue;
            if (!within(resolved, effective_mounts[i].path)) continue;
            if (effective_mounts[i].path.size() < best_len) continue;
            if (effective_mounts[i].path.size() > best_len) {
                candidates.clear();
                best_len = effective_mounts[i].path.size();
            }
            candidates.push_back(i);
        }
        if (candidates.empty()) throw Error("Cannot identify the filesystem containing an overlay layer");
        for (const size_t idx : candidates) {
            const auto& underlying = effective_mounts[idx];
            if (pseudo_filesystem(underlying.filesystem) && underlying.path != "/") continue;
            if (network_or_portal_filesystem(underlying)) continue;
            visited_mounts.insert(idx);
            const auto backing = mount_ancestors_with(underlying, effective_mounts, topology, critical, visited_mounts, depth + 1);
            visited_mounts.erase(idx);
            result.insert(backing.begin(), backing.end());
        }
    }
    if (!resolved_any_absolute)
        throw Error("This filesystem does not expose verifiable physical disk ancestry");
    return result;
}
std::set<uint64_t> mount_ancestors_with(const Mount& mount, const std::vector<Mount>& mounts, const Topology& topology,
                                        bool critical, std::set<size_t>& visited_mounts, unsigned depth) {
    if (depth > 64) throw Error("Storage mount topology is cyclic or too deep");
    if (mount.filesystem == "btrfs") return btrfs_ancestors(mount, topology, mounts, visited_mounts, depth);
    if (mount.filesystem == "zfs") {
        const auto pool = zfs_pool_name(mount.source);
        if (pool.empty()) throw Error("The ZFS mount does not identify a storage pool");
        return zfs_pool_ancestors(pool, topology, mounts, visited_mounts, depth);
    }
    if (mount.filesystem == "fuseblk") {
        const uint64_t rdev = lookup_block_rdev(mount.source, topology);
        if (rdev == 0)
            throw Error("The FUSE block filesystem has no verifiable device source");
        return ancestors_with(rdev, topology, mounts, visited_mounts, depth + 1);
    }
    if (network_or_portal_filesystem(mount)) return {};
    if (is_overlay_filesystem(mount))
        return overlay_ancestors(mount, mounts, topology, critical, visited_mounts, depth);
    if (mount.filesystem.starts_with("fuse"))
        throw Error("This filesystem does not expose verifiable physical disk ancestry");
    if (major(static_cast<dev_t>(mount.number)) == 0)
        throw Error("The filesystem has no resolvable block device");
    return ancestors_with(mount.number, topology, mounts, visited_mounts, depth + 1);
}
[[maybe_unused]] std::set<uint64_t> mount_ancestors(const Mount& mount) {
    std::set<size_t> visited;
    return mount_ancestors_with(mount, {}, default_topology(), true, visited, 0);
}
std::set<uint64_t> file_ancestors_with(const std::string& path, const std::vector<Mount>& mounts,
                                       const Topology& topology, std::set<size_t>& visited_mounts, unsigned depth) {
    if (depth >= 64) throw Error("File-backed storage topology is cyclic or too deep");
    const std::string canonical = topology.canonical_override ? topology.canonical_override(path) : fs::canonical(path).string();
    const uint64_t direct_blk = lookup_block_rdev(canonical, topology);
    if (direct_blk != 0) return ancestors_with(direct_blk, topology, mounts, visited_mounts, depth + 1);
    if (!topology.stat_rdev_override) {
        struct stat st{};
        if (stat(canonical.c_str(), &st) != 0) throw Error("Cannot inspect the filesystem containing the file");
    }
    const std::vector<Mount>& effective_mounts = mounts.empty() ? read_mounts(topology) : mounts;
    size_t best_len = 0;
    std::optional<size_t> best_index;
    for (size_t i = 0; i < effective_mounts.size(); ++i) {
        if (visited_mounts.contains(i)) continue;
        if (within(canonical, effective_mounts[i].path) && effective_mounts[i].path.size() >= best_len) {
            best_len = effective_mounts[i].path.size();
            best_index = i;
        }
    }
    if (!best_index) throw Error("Cannot identify the filesystem containing the file");
    const auto& best = effective_mounts[*best_index];
    if (pseudo_filesystem(best.filesystem) || network_or_portal_filesystem(best)) return {};
    visited_mounts.insert(*best_index);
    auto result = mount_ancestors_with(best, effective_mounts, topology, false, visited_mounts, depth + 1);
    visited_mounts.erase(*best_index);
    return result;
}
std::set<uint64_t> file_ancestors(const std::string& path) {
    static thread_local unsigned resolution_depth = 0;
    struct DepthGuard {
        unsigned& depth;
        explicit DepthGuard(unsigned& value) : depth(value) {
            if (depth >= 64) throw Error("File-backed storage topology is cyclic or too deep");
            ++depth;
        }
        ~DepthGuard() { --depth; }
    } guard(resolution_depth);
    std::set<size_t> visited;
    return file_ancestors_with(path, {}, default_topology(), visited, resolution_depth);
}
std::set<size_t> critical_mounts(const std::vector<Mount>& mounts, const std::vector<std::string>& directories) {
    std::set<size_t> result;
    for (const auto& directory : directories) {
        size_t length = 0;
        std::set<size_t> selected;
        for (size_t index = 0; index < mounts.size(); ++index) {
            if (!within(directory, mounts[index].path) || mounts[index].path.size() < length) continue;
            if (mounts[index].path.size() > length) selected.clear();
            length = mounts[index].path.size();
            selected.insert(index);
        }
        if (selected.empty()) throw Error("Cannot identify a critical filesystem mount");
        // Stacked mounts can share a mountpoint. Protect every candidate rather
        // than assuming the mountinfo record order identifies the visible one.
        result.insert(selected.begin(), selected.end());
    }
    return result;
}
bool should_protect_mount(const Mount& mount, bool critical) {
    if (critical) {
        if (pseudo_filesystem(mount.filesystem)) return mount.path == "/";
        if (network_or_portal_filesystem(mount)) return false;
        return true;
    }
    if (pseudo_filesystem(mount.filesystem) || network_or_portal_filesystem(mount)) return false;
    if (within(mount.path, "/media") || within(mount.path, "/run/media")) return false;
    return resolvable_mount_candidate(mount);
}
struct Protection {
    std::set<uint64_t> system, swap;
    std::string uncertainty;
};
std::string account_home() {
    // The account database remains authoritative if HOME has been overridden.
    // A bounded buffer avoids trusting an unbounded NSS record.
    const long suggested = ::sysconf(_SC_GETPW_R_SIZE_MAX);
    constexpr size_t maximum = 1024 * 1024;
    size_t size = suggested > 0 ? std::min(static_cast<size_t>(suggested), maximum) : 16384;
    for (;;) {
        std::vector<char> buffer(size);
        struct passwd entry {};
        struct passwd* result = nullptr;
        const int status = ::getpwuid_r(::geteuid(), &entry, buffer.data(), buffer.size(), &result);
        if (status == ERANGE && size < maximum) {
            size = std::min(size * 2, maximum);
            continue;
        }
        if (status != 0 || !result || !entry.pw_dir || !*entry.pw_dir || !fs::path(entry.pw_dir).is_absolute())
            throw Error("Cannot identify the current account's home directory");
        return entry.pw_dir;
    }
}
void append_critical_directory(std::vector<std::string>& directories, const std::string& path, bool required) {
    if (path.empty()) {
        if (required) throw Error("A required storage protection directory is missing");
        return;
    }
    std::error_code error;
    if (!fs::exists(path, error)) {
        if (error || required) throw Error("Cannot inspect a required storage protection directory");
        return;
    }
    if (!fs::is_directory(path, error) || error)
        throw Error("A storage protection path is not a verifiable directory");
    const auto resolved = fs::canonical(path, error);
    if (error) throw Error("Cannot resolve a storage protection directory");
    const auto canonical = resolved.string();
    if (std::find(directories.begin(), directories.end(), canonical) == directories.end())
        directories.push_back(canonical);
}
std::vector<std::string> home_directories(const std::string& configured, const std::string& environment) {
    if (configured.empty() || !fs::path(configured).is_absolute())
        throw Error("The account home directory must be an absolute path");
    std::vector<std::string> directories;
    append_critical_directory(directories, configured, true);
    append_critical_directory(directories, environment, false);
    return directories;
}
Protection protections_with(const Topology& topology, const std::vector<std::string>& directories) {
    Protection result;
    try {
        auto mounts = read_mounts(topology);
        const auto critical = critical_mounts(mounts, directories);
        bool found_root = false;
        for (size_t index = 0; index < mounts.size(); ++index) {
            const auto& mount = mounts[index];
            if (mount.path == "/") found_root = true;
            const bool is_critical = critical.contains(index);
            if (!should_protect_mount(mount, is_critical)) continue;
            std::set<size_t> visited{index};
            const auto backing = mount_ancestors_with(mount, mounts, topology, is_critical, visited, 0);
            result.system.insert(backing.begin(), backing.end());
        }
        if (!found_root) throw Error("The root filesystem cannot be identified");
        // Also protect member disks of any imported ZFS pool visible via kstat even if
        // its datasets are unmounted or only host zvols.
        std::error_code ec;
        if (fs::is_directory(topology.zfs_kstat, ec) && !ec) {
            for (const auto& entry : fs::directory_iterator(topology.zfs_kstat, fs::directory_options::skip_permission_denied, ec)) {
                if (!entry.is_directory(ec)) continue;
                const auto pool = entry.path().filename().string();
                if (pool.empty() || pool == "." || pool == "..") continue;
                const auto members = zfs_pool_members(pool, topology);
                std::set<size_t> visited;
                for (const auto member : members) {
                    const auto backing = ancestors_with(member, topology, mounts, visited, 0);
                    result.system.insert(backing.begin(), backing.end());
                }
            }
        }
        std::ifstream swaps(topology.swaps);
        std::string line;
        if (!swaps || !std::getline(swaps, line)) throw Error("Cannot read active swap information");
        while (std::getline(swaps, line)) {
            std::istringstream fields(line);
            std::string path;
            if (!(fields >> path)) throw Error("Cannot interpret active swap information");
            std::set<size_t> visited;
            const auto backing = file_ancestors_with(unescape_mount(path), mounts, topology, visited, 0);
            result.swap.insert(backing.begin(), backing.end());
        }
        if (!swaps.eof()) throw Error("Cannot finish reading active swap information");
    } catch (const std::exception& error) {
        result.uncertainty = std::string("System disk protection cannot be verified: ") + error.what();
    }
    return result;
}
Protection protections(const std::map<std::string, std::set<uint64_t>>& udisks_zfs_members = {}) {
    Topology topology = default_topology();
    topology.udisks_zfs_members = udisks_zfs_members;
    std::vector<std::string> directories;
    try {
        for (const auto* path : {"/", "/home", "/boot", "/boot/efi", "/usr", "/var", "/etc", "/opt", "/srv", "/root"}) {
            append_critical_directory(directories, path, false);
        }
        const char* environment_home = std::getenv("HOME");
        const auto homes = home_directories(account_home(), environment_home ? environment_home : "");
        directories.insert(directories.end(), homes.begin(), homes.end());
    } catch (const std::exception& error) {
        Protection failed;
        failed.uncertainty = std::string("System disk protection cannot be verified: ") + error.what();
        return failed;
    }
    return protections_with(topology, directories);
}
bool has_holders(uint64_t number) {
    const auto node = sysfs_for(number);
    const auto holders = node / "holders";
    if (!fs::is_directory(holders)) throw Error("Cannot inspect active device holders");
    if (fs::directory_iterator(holders) != fs::directory_iterator()) return true;
    for (const auto& child : fs::directory_iterator(node)) {
        if (!fs::is_directory(child.path()) || !fs::exists(child.path() / "partition")) continue;
        const auto child_holders = child.path() / "holders";
        if (!fs::is_directory(child_holders)) throw Error("Cannot inspect active partition holders");
        if (fs::directory_iterator(child_holders) != fs::directory_iterator()) return true;
    }
    return false;
}
GVariant* options() {
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
    // Authorization is handled by the desktop's Polkit agent. The application
    // stays unprivileged and never installs a permissive authorization rule.
    return g_variant_builder_end(&builder);
}
void require_unmounted(const Device& device, const std::map<std::string, std::set<uint64_t>>& udisks_zfs_members = {}) {
    if (!device.mount_points.empty()) throw Error("The target still contains mounted filesystems");
    Topology topology = default_topology();
    topology.udisks_zfs_members = udisks_zfs_members;
    const auto mounts = read_mounts(topology);
    for (size_t i = 0; i < mounts.size(); ++i) {
        const auto& mount = mounts[i];
        if (pseudo_filesystem(mount.filesystem) || network_or_portal_filesystem(mount) || !resolvable_mount_candidate(mount))
            continue;
        try {
            std::set<size_t> visited{i};
            if (mount_ancestors_with(mount, mounts, topology, false, visited, 0).contains(device.device_number))
                throw Error("The target still backs a mounted filesystem");
        } catch (const Error& error) {
            // Unresolvable critical mounts were already rejected by revalidate.
            // Visible block-device media mounts must also be resolved here.
            throw Error(std::string("Cannot prove that the target is unmounted: ") + error.what());
        }
    }
}
void check_format_options(const FormatOptions& input, uint64_t size) {
    if (input.scheme != "gpt" && input.scheme != "mbr") throw Error("Choose GPT or MBR partitioning");
    if (input.filesystem != "vfat" && input.filesystem != "exfat" && input.filesystem != "ext4")
        throw Error("Choose FAT32, exFAT, or ext4");
    if (size < 64ULL * 1024 * 1024) throw Error("Formatting requires a drive of at least 64 MiB");
    if (input.scheme == "mbr" && size > 2ULL * 1024 * 1024 * 1024 * 1024)
        throw Error("Use GPT for drives larger than 2 TiB");
    const size_t maximum = input.filesystem == "ext4" ? 16 : input.filesystem == "vfat" ? 11 : 15;
    if (input.label.empty() || input.label.size() > maximum)
        throw Error("The label must contain 1–" + std::to_string(maximum) + " ASCII letters, digits, spaces, underscores, or hyphens");
    for (const auto character : input.label) {
        if (!((character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
              (character >= '0' && character <= '9') || character == ' ' || character == '_' || character == '-'))
            throw Error("Labels accept only ASCII letters, digits, spaces, underscores, and hyphens");
    }
    if (input.label.front() == ' ' || input.label.back() == ' ')
        throw Error("The label cannot start or end with a space");
}
std::string sanitize_id_component(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char c : input) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.')
            out += static_cast<char>(c);
        else if (!out.empty() && out.back() != '_')
            out += '_';
    }
    return out;
}
void validate_opened_block_fd(int fd, const Device& expected, bool writable) {
    struct stat st{};
    uint64_t capacity = 0;
    int read_only = 0;
    if (fstat(fd, &st) != 0 || !S_ISBLK(st.st_mode) ||
        static_cast<uint64_t>(st.st_rdev) != expected.device_number)
        throw Error("The opened device does not match the confirmed drive");
    if (ioctl(fd, BLKGETSIZE64, &capacity) != 0 || capacity != expected.size)
        throw Error("The opened drive capacity changed");
    if (ioctl(fd, BLKROGET, &read_only) != 0 || (writable && read_only))
        throw Error("The drive's write protection cannot be verified");
    if (expected.serial_missing || !expected.usb_port.empty()) {
        std::string port, vid, pid;
        if (!read_usb_hardware_identity(sysfs_for(static_cast<uint64_t>(st.st_rdev)), port, vid, pid) ||
            port != expected.usb_port || vid != expected.usb_vid || pid != expected.usb_pid)
            throw Error("The opened USB port or hardware identity changed");
    }
}
std::vector<Device> enumerate_devices(GDBusConnection* connection, const std::atomic_bool* cancel) {
    check_cancelled(cancel);
    const auto objects = snapshot(connection, cancel);
    std::map<std::string, std::set<uint64_t>> zfs_members;
    for (const auto& [object_path, ignored] : objects) {
        (void)ignored;
        auto block = properties(objects, object_path, block_iface);
        if (!block) continue;
        if (string_property(block.get(), "IdType") == "zfs_member") {
            const auto label = string_property(block.get(), "IdLabel");
            const auto devnum = integer_property(block.get(), "DeviceNumber");
            if (!label.empty() && devnum != 0) zfs_members[label].insert(devnum);
        }
    }
    const auto protection = protections(zfs_members);
    std::vector<Device> result;
    for (const auto& [object_path, ignored] : objects) {
        (void)ignored;
        auto block = properties(objects, object_path, block_iface);
        if (!block || properties(objects, object_path, partition_iface)) continue;
        const auto drive_path = string_property(block.get(), "Drive", true);
        auto drive = properties(objects, drive_path, drive_iface);
        if (!drive || boolean_property(drive.get(), "Optical") ||
            !boolean_property(drive.get(), "MediaAvailable")) continue;
        Device device;
        device.object_path = object_path;
        device.drive_path = drive_path;
        device.path = device_path(block.get());
        device.vendor = string_property(drive.get(), "Vendor");
        device.model = string_property(drive.get(), "Model");
        device.serial = string_property(drive.get(), "Serial");
        device.serial_missing = device.serial.empty();
        // Drive.Id describes hardware, unlike Block.Id on removable media, which
        // can derive from the current filesystem and change after a rewrite.
        device.id = string_property(drive.get(), "Id");
        device.connection = string_property(drive.get(), "ConnectionBus");
        device.time_detected = integer_property(drive.get(), "TimeDetected");
        device.time_media_detected = integer_property(drive.get(), "TimeMediaDetected");
        device.removable = boolean_property(drive.get(), "Removable");
        device.read_only = boolean_property(block.get(), "ReadOnly", true);
        device.hint_system = boolean_property(block.get(), "HintSystem", true);
        device.size = integer_property(block.get(), "Size");
        device.device_number = integer_property(block.get(), "DeviceNumber");
        auto filesystem = properties(objects, object_path, filesystem_iface);
        device.mount_points = mountpoints(filesystem.get());
        bool swap = protection.swap.contains(device.device_number);
        bool configured = false;
        auto inspect_child = [&](const std::string& path) {
            auto child = properties(objects, path, block_iface);
            if (child) {
                auto configuration = variant(g_variant_lookup_value(child.get(), "Configuration", G_VARIANT_TYPE("a(sa{sv})")));
                if (configuration && g_variant_n_children(configuration.get()) > 0) configured = true;
                if (string_property(child.get(), "MDRaid", true) != "/" ||
                    string_property(child.get(), "MDRaidMember", true) != "/") configured = true;
            }
            auto child_swap = properties(objects, path, swap_iface);
            swap = swap || boolean_property(child_swap.get(), "Active");
        };
        inspect_child(object_path);
        for (const auto& [path, child_ignored] : objects) {
            (void)child_ignored;
            auto partition = properties(objects, path, partition_iface);
            if (!partition || string_property(partition.get(), "Table", true) != object_path) continue;
            device.partitions.push_back(path);
            auto child_filesystem = properties(objects, path, filesystem_iface);
            const auto points = mountpoints(child_filesystem.get());
            device.mount_points.insert(device.mount_points.end(), points.begin(), points.end());
            inspect_child(path);
        }
        try {
            device.sysfs_path = sysfs_for(device.device_number).string();
            read_usb_hardware_identity(device.sysfs_path, device.usb_port, device.usb_vid, device.usb_pid);
            if (device.serial_missing && !device.usb_port.empty() && !device.usb_vid.empty() && !device.usb_pid.empty()) {
                // Pin blank-serial drives distinctly per port+VID+PID+size+TimeDetected so
                // multiple generic devices without serials remain uniquely addressable.
                const std::string base_id = device.id.empty() ? "usb" : device.id;
                device.id = base_id + "@usb:" + device.usb_vid + ":" + device.usb_pid + ":" +
                    sanitize_id_component(device.usb_port) + ":" + std::to_string(device.size) + ":" +
                    std::to_string(device.time_detected);
            }
            struct stat st{};
            if (stat(device.path.c_str(), &st) != 0 || !S_ISBLK(st.st_mode) ||
                static_cast<uint64_t>(st.st_rdev) != device.device_number)
                throw Error("The device node does not match the kernel hardware identity");
            if (fs::exists(fs::path(device.sysfs_path) / "partition"))
                throw Error("The target is a partition rather than a whole drive");
            device.safety_reason = device_safety_reason(device,
                protection.system.contains(device.device_number), has_holders(device.device_number), swap);
            if (device.safety_reason.empty() && configured)
                device.safety_reason = "Protected: this drive has system configuration or RAID membership";
            if (device.safety_reason.empty() && !protection.uncertainty.empty())
                device.safety_reason = protection.uncertainty;
        } catch (const std::exception& error) {
            device.safety_reason = std::string("Protected: ") + error.what();
        }
        result.push_back(std::move(device));
    }
    std::sort(result.begin(), result.end(), [](const Device& left, const Device& right) { return left.path < right.path; });
    return result;
}
Device revalidate_with(GDBusConnection* connection, const Device& expected, const std::atomic_bool* cancel) {
    for (auto& device : enumerate_devices(connection, cancel)) {
        if (device.object_path != expected.object_path) continue;
        if (!same_identity(expected, device)) throw Error("The drive identity changed. Refresh and select it again");
        if (!device.eligible()) throw Error(device.safety_reason);
        return device;
    }
    throw Error("The selected drive is no longer connected");
}
void unmount_with(GDBusConnection* connection, const Device& expected, const std::atomic_bool* cancel) {
    auto actual = revalidate_with(connection, expected, cancel);
    auto paths = actual.partitions;
    paths.push_back(actual.object_path);
    const auto initial_objects = snapshot(connection, cancel);
    auto deepest_mount = [&](const std::string& path) {
        auto filesystem = properties(initial_objects, path, filesystem_iface);
        size_t depth = 0;
        for (const auto& point : mountpoints(filesystem.get())) depth = std::max(depth, point.size());
        return depth;
    };
    std::sort(paths.begin(), paths.end(), [&](const std::string& left, const std::string& right) {
        return deepest_mount(left) > deepest_mount(right);
    });
    for (const auto& path : paths) {
        actual = revalidate_with(connection, expected, cancel);
        // A partition path can be reused after hotplug; bind it to this drive
        // again in a fresh snapshot immediately before asking for unmount.
        const auto objects = snapshot(connection, cancel);
        auto block = properties(objects, path, block_iface);
        if (!block) continue;
        if (string_property(block.get(), "Drive", true) != actual.drive_path)
            throw Error("A target partition changed its hardware identity");
        if (path != actual.object_path) {
            auto partition = properties(objects, path, partition_iface);
            if (!partition || string_property(partition.get(), "Table", true) != actual.object_path)
                throw Error("A target partition changed its parent drive");
        }
        auto filesystem = properties(objects, path, filesystem_iface);
        if (mountpoints(filesystem.get()).empty()) continue;
        check_cancelled(cancel);
        CancelWatcher watcher(cancel);
        GError* error = nullptr;
        auto reply = variant(g_dbus_connection_call_sync(connection, service, path.c_str(),
            filesystem_iface, "Unmount", g_variant_new("(@a{sv})", options()), G_VARIANT_TYPE("()"),
            G_DBUS_CALL_FLAGS_NONE, dbus_polkit_timeout_ms, watcher.get(), &error));
        if (!reply) {
            if (is_remote_error(error, "org.freedesktop.UDisks2.Error.NotMounted")) {
                g_clear_error(&error);
                continue;
            }
            dbus_error("Unmount", error, cancel);
        }
    }
    require_unmounted(revalidate_with(connection, expected, cancel));
}
void rescan_with(GDBusConnection* connection, const Device& expected, const std::atomic_bool* cancel) {
    const auto actual = revalidate_with(connection, expected, cancel);
    call(connection, actual.object_path, block_iface, "Rescan",
         g_variant_new("(@a{sv})", options()), G_VARIANT_TYPE("()"), dbus_polkit_timeout_ms, cancel);
}
int open_device_with(GDBusConnection* connection, const Device& expected, bool writable,
                     const std::atomic_bool* cancel, int open_flags = O_EXCL | O_CLOEXEC) {
    const auto actual = revalidate_with(connection, expected, cancel);
    require_unmounted(actual);
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&builder, "{sv}", "flags", g_variant_new_int32(open_flags));
    const int fd = try_call_fd(connection, actual.object_path, block_iface, "OpenDevice",
        g_variant_new("(s@a{sv})", writable ? "rw" : "r", g_variant_builder_end(&builder)),
        dbus_polkit_timeout_ms, cancel, nullptr);
    try {
        validate_opened_block_fd(fd, actual, writable);
        require_unmounted(revalidate_with(connection, expected, cancel));
        return fd;
    } catch (...) { close(fd); throw; }
}
} // namespace

void validate_format_options(const FormatOptions& input, uint64_t size) {
    check_format_options(input, size);
}
bool same_identity(const Device& expected, const Device& actual) {
    if (expected.object_path.empty() || expected.drive_path.empty() ||
        expected.path.empty() || expected.sysfs_path.empty() ||
        expected.size == 0 || expected.device_number == 0 || expected.time_detected == 0)
        return false;
    const bool expected_blank = expected.serial.empty();
    const bool actual_blank = actual.serial.empty();
    if (expected_blank != actual_blank || expected.serial_missing != expected_blank ||
        actual.serial_missing != actual_blank)
        return false;
    if (!expected_blank) {
        if (expected.id.empty() || expected.serial != actual.serial || expected.id != actual.id) return false;
    } else {
        if (expected.connection != "usb" || expected.usb_port.empty() ||
            expected.usb_vid.empty() || expected.usb_pid.empty())
            return false;
        if (expected.id != actual.id) return false;
    }
    if (expected.usb_port != actual.usb_port || expected.usb_vid != actual.usb_vid || expected.usb_pid != actual.usb_pid)
        return false;
    return expected.object_path == actual.object_path && expected.drive_path == actual.drive_path &&
        expected.path == actual.path && expected.sysfs_path == actual.sysfs_path &&
        expected.size == actual.size &&
        expected.device_number == actual.device_number && expected.connection == actual.connection &&
        expected.time_detected == actual.time_detected && expected.time_media_detected == actual.time_media_detected &&
        expected.vendor == actual.vendor && expected.model == actual.model &&
        expected.removable == actual.removable && expected.read_only == actual.read_only &&
        expected.hint_system == actual.hint_system;
}
std::string device_safety_reason(const Device& device, bool system_backing, bool holders, bool swap) {
    if (system_backing) return "Protected: this drive backs a system filesystem";
    if (swap) return "Protected: this drive contains active swap";
    if (holders) return "Protected: this drive is used by an active encrypted, RAID, or logical device";
    if (device.hint_system) return "Protected: UDisks identifies this as a system drive";
    if (device.read_only) return "Protected: this drive is read-only";
    if (!device.removable || (device.connection != "usb" && device.connection != "ieee1394" && device.connection != "sdio"))
        return "Protected: only removable USB, FireWire, and SD drives are supported";
    if (device.object_path.empty() || device.drive_path.empty() || device.drive_path == "/" ||
        device.path.empty() || device.sysfs_path.empty() || device.device_number == 0 || device.size == 0 ||
        device.time_detected == 0)
        return "Protected: a stable hardware identity and capacity could not be verified";
    if (!device.serial.empty()) {
        if (device.id.empty() || device.serial_missing)
            return "Protected: a stable hardware identity and capacity could not be verified";
    } else {
        // Fallback composite identity for blank-serial USB devices requires
        // physical USB port devpath + VID + PID + exact size + TimeDetected.
        if (device.connection != "usb" || device.usb_port.empty() ||
            device.usb_vid.empty() || device.usb_pid.empty())
            return "Protected: a stable hardware identity and capacity could not be verified";
    }
    return {};
}
Storage::Storage(const std::atomic_bool* cancel) : cancel_(cancel) {
    check_cancelled(cancel_);
    CancelWatcher watcher(cancel_);
    GError* error = nullptr;
    connection_ = g_bus_get_sync(G_BUS_TYPE_SYSTEM, watcher.get(), &error);
    if (!connection_) dbus_error("Connecting to the system storage service", error, cancel_);
}
Storage::~Storage() { if (connection_) g_object_unref(connection_); }
std::vector<Device> Storage::devices() {
    return enumerate_devices(connection_, cancel_);
}
Device Storage::revalidate(const Device& expected) {
    return revalidate_with(connection_, expected, cancel_);
}
bool Storage::source_on_device(const std::string& source_path, const Device& target) {
    const auto actual = revalidate(target);
    try { return file_ancestors(source_path).contains(actual.device_number); }
    catch (const std::exception& error) {
        throw Error(std::string("Cannot prove the file is stored away from the target drive: ") + error.what());
    }
}
void Storage::unmount(const Device& expected) {
    unmount_with(connection_, expected, cancel_);
}
int Storage::open_device(const Device& expected, bool writable) {
    return open_device_with(connection_, expected, writable, cancel_);
}
RestoreDescriptors Storage::open_for_restore(const Device& expected) {
    const auto actual = revalidate_with(connection_, expected, cancel_);
    require_unmounted(actual);
    // Prefer UDisks2 Block.OpenForRestore where supported to use its dedicated
    // restore authorization path; fall back cleanly to OpenDevice("rw") only
    // if OpenForRestore is unavailable/unsupported on the host's UDisks2 daemon.
    GError* restore_error = nullptr;
    int write_fd = try_call_fd(connection_, actual.object_path, block_iface, "OpenForRestore",
        g_variant_new("(@a{sv})", options()), dbus_polkit_timeout_ms, cancel_, &restore_error);
    if (write_fd < 0) {
        if (is_dbus_method_unavailable(restore_error)) {
            g_clear_error(&restore_error);
            return {open_device_with(connection_, expected, true, cancel_), -1};
        }
        dbus_error("Opening the selected drive for restore", restore_error, cancel_);
    }
    int read_fd = -1;
    try {
        validate_opened_block_fd(write_fd, actual, true);
        const int flags = ::fcntl(write_fd, F_GETFL);
        if (flags < 0) throw Error("Cannot inspect the opened drive descriptor");
        const int accmode = flags & O_ACCMODE;
        if (accmode == O_RDONLY) throw Error("The storage service returned a read-only descriptor");
        if (accmode == O_WRONLY) {
            // OpenForRestore returns O_WRONLY on many UDisks2 builds; retain the
            // exclusive write FD and obtain a companion non-O_EXCL read FD for
            // DirectReadback verification before any byte is written.
            read_fd = open_device_with(connection_, expected, false, cancel_, O_CLOEXEC);
            const int read_flags = ::fcntl(read_fd, F_GETFL);
            if (read_flags < 0 || (read_flags & O_ACCMODE) == O_WRONLY)
                throw Error("The storage service did not provide a readable verification descriptor");
        }
        require_unmounted(revalidate_with(connection_, expected, cancel_));
        return {write_fd, read_fd};
    } catch (...) {
        if (read_fd >= 0) close(read_fd);
        close(write_fd);
        throw;
    }
}
void Storage::rescan(const Device& expected) {
    rescan_with(connection_, expected, cancel_);
}
void Storage::format(const Device& expected, const FormatOptions& input, const ProgressFn& progress, const std::atomic_bool& cancel) {
    validate_format_options(input, expected.size);
    check_cancelled(&cancel);
    // Check missing filesystem tools before changing the target at all.
    const auto capability = call(connection_, std::string(base) + "/Manager", "org.freedesktop.UDisks2.Manager",
        "CanFormat", g_variant_new("(s)", input.filesystem.c_str()), G_VARIANT_TYPE("((bs))"),
        dbus_query_timeout_ms, &cancel);
    gboolean available = FALSE;
    const gchar* utility = nullptr;
    g_variant_get(capability.get(), "((b&s))", &available, &utility);
    if (!available) throw Error("Formatting is unavailable. Install the required filesystem utility: " + std::string(utility ? utility : "unknown"));
    unmount_with(connection_, expected, &cancel);
    const auto actual = revalidate_with(connection_, expected, &cancel);
    require_unmounted(actual);
    check_cancelled(&cancel);
    if (progress) progress({"Creating partition table", 0, 2, 0,
        "UDisks is formatting the drive. This step must finish before cancellation can take effect."});
    // No tear-down, user-provided mkfs arguments, erase options, fstab changes,
    // or shell text are accepted. UDisks and Polkit authorize each destructive method.
    call(connection_, actual.object_path, block_iface, "Format",
         g_variant_new("(s@a{sv})", input.scheme == "gpt" ? "gpt" : "dos", options()),
         G_VARIANT_TYPE("()"), dbus_polkit_timeout_ms, &cancel);
    check_cancelled(&cancel);
    const auto refreshed = revalidate_with(connection_, expected, &cancel);
    require_unmounted(refreshed);
    if (progress) progress({"Creating " + input.filesystem + " filesystem", 1, 2, 0,
        "The filesystem operation must finish before cancellation can take effect."});
    std::string type;
    if (input.scheme == "gpt") type = input.filesystem == "ext4" ?
        "0FC63DAF-8483-4772-8E79-3D69D8477DE4" : "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7";
    else type = input.filesystem == "ext4" ? "0x83" : input.filesystem == "vfat" ? "0x0c" : "0x07";
    GVariantBuilder format_options;
    g_variant_builder_init(&format_options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&format_options, "{sv}", "label", g_variant_new_string(input.label.c_str()));
    g_variant_builder_add(&format_options, "{sv}", "update-partition-type", g_variant_new_boolean(TRUE));
    if (input.filesystem == "ext4")
        g_variant_builder_add(&format_options, "{sv}", "take-ownership", g_variant_new_boolean(TRUE));
    if (input.filesystem == "vfat") {
        // This is a fixed option vector, never input from a user. Without -F32,
        // mkfs.fat may silently choose FAT16 for a small drive.
        const gchar* fat32_arguments[] = {"-F", "32", nullptr};
        g_variant_builder_add(&format_options, "{sv}", "mkfs-args", g_variant_new_strv(fat32_arguments, -1));
    }
    const auto reply = call(connection_, refreshed.object_path, table_iface, "CreatePartitionAndFormat",
        g_variant_new("(ttss@a{sv}s@a{sv})", static_cast<guint64>(1024 * 1024), static_cast<guint64>(0),
            type.c_str(), input.scheme == "gpt" ? input.label.c_str() : "", options(),
            input.filesystem.c_str(), g_variant_builder_end(&format_options)), G_VARIANT_TYPE("(o)"),
        dbus_polkit_timeout_ms, &cancel);
    (void)reply;
    check_cancelled(&cancel);
    rescan_with(connection_, expected, &cancel);
    if (progress) progress({"Formatting complete", 2, 2, 0, "The drive contains one data partition. Formatting does not create bootable media."});
}
} // namespace kavrune
