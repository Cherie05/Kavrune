// SPDX-License-Identifier: MIT
// Including the implementation lets fixtures exercise private parsers without
// exporting Linux topology internals as an application API. This target links
// the core library and GIO, not kavrune-storage. No Storage is instantiated.
#include "../src/storage.cpp"
#include <iostream>
#include <sys/socket.h>

namespace {
unsigned checks = 0;
void check(bool condition, const std::string& message) {
    ++checks;
    if (!condition) throw std::runtime_error("Failed: " + message);
}
template<typename Function> void rejected(Function function, const std::string& message) {
    bool failed = false;
    try { function(); } catch (const kavrune::Error&) { failed = true; }
    check(failed, message);
}
kavrune::Device usb() {
    kavrune::Device device;
    device.object_path = "/org/freedesktop/UDisks2/block_devices/sdb";
    device.drive_path = "/org/freedesktop/UDisks2/drives/Test_USB_SERIAL";
    device.path = "/dev/sdb";
    device.vendor = "Example";
    device.model = "Test USB";
    device.serial = "SERIAL-EXAMPLE";
    device.id = "Example_Test_USB_SERIAL";
    device.connection = "usb";
    device.sysfs_path = "/sys/devices/pci/usb1/block/sdb";
    device.size = 16ULL * 1024 * 1024 * 1024;
    device.device_number = static_cast<uint64_t>(makedev(8, 16));
    device.time_detected = 1000000;
    device.time_media_detected = 1000000;
    device.removable = true;
    return device;
}
void identity_tests() {
    using namespace kavrune;
    auto expected = usb();
    check(same_identity(expected, expected), "the confirmed fingerprint matches");
    for (auto member : {&Device::object_path, &Device::drive_path, &Device::path, &Device::vendor,
                        &Device::model, &Device::serial, &Device::id, &Device::connection, &Device::sysfs_path}) {
        auto actual = expected;
        actual.*member += "-changed";
        check(!same_identity(expected, actual), "every identity string is checked");
    }
    for (auto member : {&Device::size, &Device::device_number, &Device::time_detected, &Device::time_media_detected}) {
        auto actual = expected;
        ++(actual.*member);
        check(!same_identity(expected, actual), "capacity, dev_t, and hotplug generation are checked");
    }
    for (auto member : {&Device::removable, &Device::read_only, &Device::hint_system}) {
        auto actual = expected;
        actual.*member = !(actual.*member);
        check(!same_identity(expected, actual), "changed safety attributes are checked");
    }
    auto actual = expected;
    actual.mount_points = {"/media/user/new-mount"};
    actual.partitions = {"/org/freedesktop/UDisks2/block_devices/sdb1"};
    actual.safety_reason = "changed runtime state";
    check(same_identity(expected, actual), "media layout changes do not impersonate hardware changes");
    for (auto member : {&Device::object_path, &Device::drive_path, &Device::path, &Device::serial, &Device::id, &Device::sysfs_path}) {
        actual = expected;
        actual.*member = "";
        check(!same_identity(actual, actual), "missing identity is never self-validating");
    }
    for (auto member : {&Device::size, &Device::device_number, &Device::time_detected}) {
        actual = expected;
        actual.*member = 0;
        check(!same_identity(actual, actual), "zero capacity/device/generation is refused");
    }
}
void eligibility_tests() {
    using namespace kavrune;
    auto device = usb();
    check(device_safety_reason(device, false, false, false).empty(), "known unused removable USB is eligible");
    check(!device_safety_reason(device, true, false, false).empty(), "a removable system USB is protected");
    check(!device_safety_reason(device, false, true, false).empty(), "active layered holders protect a disk");
    check(!device_safety_reason(device, false, false, true).empty(), "active swap protects a disk");
    for (auto connection : {"ata", "nvme", "", "unknown"}) {
        device = usb(); device.connection = connection;
        check(!device_safety_reason(device, false, false, false).empty(), "internal or unknown buses cannot be selected");
    }
    for (auto connection : {"usb", "sdio", "ieee1394"}) {
        device = usb(); device.connection = connection;
        check(device_safety_reason(device, false, false, false).empty(), "supported removable buses are eligible");
    }
    device = usb(); device.removable = false;
    check(!device_safety_reason(device, false, false, false).empty(), "non-removable USB disks are denied");
    device = usb(); device.read_only = true;
    check(!device_safety_reason(device, false, false, false).empty(), "read-only disks cannot be destructive targets");
    device = usb(); device.hint_system = true;
    check(!device_safety_reason(device, false, false, false).empty(), "UDisks system hint is honored");
    device = usb(); device.serial.clear();
    check(!device_safety_reason(device, false, false, false).empty(), "unknown serial is denied");
    device = usb(); device.id.clear();
    check(!device_safety_reason(device, false, false, false).empty(), "unknown stable hardware ID is denied");
    device = usb(); device.time_detected = 0;
    check(!device_safety_reason(device, false, false, false).empty(), "unknown hotplug generation is denied");
}
void format_tests() {
    using namespace kavrune;
    const auto capacity = usb().size;
    for (const auto scheme : {"gpt", "mbr"}) for (const auto filesystem : {"vfat", "exfat", "ext4"}) {
        validate_format_options({scheme, filesystem, "TEST-123"}, capacity);
        check(true, "all advertised format combinations are accepted");
    }
    for (const auto scheme : {"dos", "GPT", "gpt;rm", ""})
        rejected([&] { validate_format_options({scheme, "vfat", "TEST"}, capacity); }, "unexpected partition formats are denied");
    for (const auto filesystem : {"swap", "ntfs", "empty", "ext4;rm", ""})
        rejected([&] { validate_format_options({"gpt", filesystem, "TEST"}, capacity); }, "unexpected filesystem formats are denied");
    for (const auto label : {"", " rm", "rm ", "$(rm)", "`rm`", "a/b", "a;rm", "a\nb", "été", "a\\b", "'quoted'"})
        rejected([&] { validate_format_options({"gpt", "vfat", label}, capacity); }, "unsafe or ambiguous labels are denied");
    rejected([&] { validate_format_options({"gpt", "vfat", "TWELVECHARS1"}, capacity); }, "FAT labels are at most eleven bytes");
    rejected([&] { validate_format_options({"gpt", "exfat", "1234567890123456"}, capacity); }, "exFAT labels are at most fifteen ASCII bytes");
    rejected([&] { validate_format_options({"gpt", "ext4", "12345678901234567"}, capacity); }, "ext4 labels are at most sixteen bytes");
    rejected([&] { validate_format_options({"gpt", "vfat", "TEST"}, 63ULL * 1024 * 1024); }, "insufficient capacity is denied");
    rejected([&] { validate_format_options({"mbr", "vfat", "TEST"}, 2ULL * 1024 * 1024 * 1024 * 1024 + 1); }, "MBR capacity limit is honored");
    validate_format_options({"gpt", "ext4", "1234567890123456"}, 4ULL * 1024 * 1024 * 1024 * 1024);
    check(true, "GPT supports large data drives");
}
void topology_fixtures() {
    using namespace kavrune;
    std::istringstream fixture(
        "1 0 252:1 / / rw shared:1 - ext4 /dev/mapper/root rw\n"
        "2 1 8:17 / /media/My\\040USB rw - vfat /dev/sdb1 rw\n"
        "3 1 8:17 /users /home rw - ext4 /dev/sdb1 rw\n"
        "4 1 0:45 / /var/lib/docker/overlay2/test/merged rw - overlay overlay rw\n"
        "5 1 0:50 / /run/user/1000/doc rw - fuse.portal portal rw\n"
        "6 1 8:2 / /boot rw - ext4 /dev/sda2 rw\n"
        "7 6 8:1 / /boot/efi rw - vfat /dev/sda1 rw\n"
        "8 1 0:90 /@ /mnt/btrfs rw - btrfs /dev/sdc1 rw,subvol=/@\n");
    const auto mounts = parse_mounts(fixture);
    check(mounts.size() == 8, "mountinfo parses optional fields");
    check(mounts[1].path == "/media/My USB", "kernel escaped mount paths are decoded");
    check(mounts[2].number == static_cast<uint64_t>(makedev(8, 17)), "bind mounts preserve the backing dev_t");
    const auto critical = critical_mounts(mounts, {"/", "/home", "/usr", "/var", "/boot", "/boot/efi"});
    check(critical == std::set<size_t>({0, 2, 5, 6}), "critical filesystem selection uses deepest containing mount");
    auto stacked = mounts;
    stacked.push_back({static_cast<uint64_t>(makedev(8, 33)), "/home", "ext4", "/dev/sdc1"});
    check(critical_mounts(stacked, {"/home"}) == std::set<size_t>({2, 8}), "stacked critical mounts protect every possible backing disk");
    check(should_protect_mount(mounts[0], true), "root is always protected");
    check(!should_protect_mount(mounts[1], false), "desktop external media may be unmounted");
    check(should_protect_mount(mounts[2], true), "USB media bound as /home remains protected");
    const auto account_critical = critical_mounts(mounts, {"/", "/media/My USB/alice"});
    check(account_critical == std::set<size_t>({0, 1}), "a configured home inside /media selects its USB backing mount");
    check(should_protect_mount(mounts[1], account_critical.contains(1)), "a user's actual home on desktop USB media is protected");
    Mount ordinary_usb{static_cast<uint64_t>(makedev(8, 49)), "/media/Ordinary USB", "vfat", "/dev/sdd1"};
    check(!should_protect_mount(ordinary_usb, false), "ordinary desktop USB media remains available after home protection");
    check(!should_protect_mount(mounts[3], false), "auxiliary Docker overlay does not globally disable USB writing");
    check(!should_protect_mount(mounts[4], false), "auxiliary desktop portal does not globally disable USB writing");
    check(should_protect_mount(mounts[7], false), "Btrfs filesystems require the entire device set");
    check(!within("/mediax/data", "/media"), "prefix names cannot bypass mount protection");
    check(within("/home/user", "/home"), "directory boundaries are honored");
    check(!within("/homeuser", "/home"), "critical-directory sibling paths are distinct");
    Mount overlay_root{static_cast<uint64_t>(makedev(0, 10)), "/", "overlay", "overlay"};
    check(should_protect_mount(overlay_root, true), "unresolved overlay root cannot be silently ignored");
    rejected([&] { mount_ancestors(overlay_root); }, "overlay root fails closed before disk access");
    Mount fuse_home{static_cast<uint64_t>(makedev(0, 11)), "/home", "fuse.custom", "custom"};
    check(should_protect_mount(fuse_home, true), "a FUSE home filesystem is safety-critical");
    rejected([&] { mount_ancestors(fuse_home); }, "unknown FUSE critical storage ancestry fails closed");
    Mount tmp_root{static_cast<uint64_t>(makedev(0, 12)), "/", "tmpfs", "tmpfs"};
    check(should_protect_mount(tmp_root, true), "memory-backed root has no assumed disk ancestry");
    rejected([&] { mount_ancestors(tmp_root); }, "memory-backed root fails closed");
    for (const auto bad : {"", "8", "8-1", "8:1extra", "-1:2", "8:4294967296"})
        rejected([&] { (void)parse_device_number(bad); }, "malformed device numbers are denied");
    check(unescape_mount("a\\134b\\011c") == "a\\b\tc", "backslashes and tabs decode from kernel paths");
    rejected([&] { (void)unescape_mount("a\\000b"); }, "embedded NUL paths cannot be interpreted");
    for (const auto bad : {"", "1 0 8:1 / / rw", "1 0 8:1 / / rw - ext4", "1 0 8bad / / rw - ext4 /dev/sda1 rw"})
        rejected([&] { std::istringstream input(bad); (void)parse_mounts(input); }, "incomplete mount records cannot pass protection");
}
void home_directory_fixtures() {
    using namespace kavrune;
    char pattern[] = "/tmp/kavrune-home-test-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (!created) throw std::runtime_error("Cannot create home protection fixtures");
    struct Cleanup {
        fs::path root;
        ~Cleanup() { std::error_code ignored; fs::remove_all(root, ignored); }
    } cleanup{created};
    const auto configured = cleanup.root / "account";
    const auto environment = cleanup.root / "usb-media" / "user";
    const auto link = cleanup.root / "home-link";
    fs::create_directories(configured);
    fs::create_directories(environment);
    fs::create_directory_symlink(environment, link);
    const auto homes = home_directories(configured.string(), link.string());
    check(homes == std::vector<std::string>({configured.string(), environment.string()}), "account and overridden symlink HOME are both canonicalized and protected");
    const std::vector<Mount> mounts{
        {static_cast<uint64_t>(makedev(8, 1)), "/", "ext4", "/dev/sda1"},
        {static_cast<uint64_t>(makedev(8, 17)), environment.parent_path().string(), "ext4", "/dev/sdb1"}
    };
    check(critical_mounts(mounts, homes) == std::set<size_t>({0, 1}), "symlink HOME protects the filesystem containing its destination");
    check(home_directories(configured.string(), configured.string()).size() == 1, "matching account and environment homes are deduplicated");
    check(home_directories(configured.string(), "").size() == 1, "missing HOME cannot hide the account home");
    check(home_directories(configured.string(), (cleanup.root / "absent").string()).size() == 1, "nonexistent optional HOME does not discard account protection");
    rejected([&] { (void)home_directories("", ""); }, "missing account home fails closed");
    rejected([&] { (void)home_directories("relative-home", ""); }, "relative account home fails closed");
    rejected([&] { (void)home_directories((cleanup.root / "absent").string(), ""); }, "nonexistent account home fails closed");
    const auto file = cleanup.root / "file";
    std::ofstream(file) << "fixture";
    rejected([&] { (void)home_directories(file.string(), ""); }, "account home must be a directory");
    rejected([&] { (void)home_directories(configured.string(), file.string()); }, "existing unverifiable HOME cannot bypass protection");
    check(fs::path(account_home()).is_absolute(), "the current account home is resolved through the account database");
}
void zfs_overlay_fuse_fixtures() {
    using namespace kavrune;
    char pattern[] = "/tmp/kavrune-topo-test-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (!created) throw std::runtime_error("Cannot create topology fixtures");
    struct Cleanup {
        fs::path root;
        ~Cleanup() { std::error_code ignored; fs::remove_all(root, ignored); }
    } cleanup{created};

    const auto sys_dev = cleanup.root / "sys/dev/block";
    const auto sys_devices = cleanup.root / "sys/devices";
    const auto udev = cleanup.root / "udev";
    const auto kstat = cleanup.root / "zfs_kstat";
    const auto swaps = cleanup.root / "swaps";
    fs::create_directories(sys_dev);
    fs::create_directories(sys_devices);
    fs::create_directories(udev);
    fs::create_directories(kstat);

    auto make_disk = [&](const std::string& name, unsigned maj, unsigned min) {
        const auto disk_dir = sys_devices / "pci0000:00" / name;
        fs::create_directories(disk_dir / "slaves");
        fs::create_directories(disk_dir / "holders");
        std::ofstream(disk_dir / "dev") << maj << ":" << min << "\n";
        fs::create_directory_symlink(disk_dir, sys_dev / (std::to_string(maj) + ":" + std::to_string(min)));
        return static_cast<uint64_t>(makedev(maj, min));
    };
    auto make_part = [&](const std::string& disk_name, const std::string& part_name, unsigned maj, unsigned min) {
        const auto part_dir = sys_devices / "pci0000:00" / disk_name / part_name;
        fs::create_directories(part_dir / "holders");
        std::ofstream(part_dir / "partition") << "1\n";
        std::ofstream(part_dir / "dev") << maj << ":" << min << "\n";
        fs::create_directory_symlink(part_dir, sys_dev / (std::to_string(maj) + ":" + std::to_string(min)));
        return static_cast<uint64_t>(makedev(maj, min));
    };
    auto make_dm = [&](const std::string& dm_name, unsigned maj, unsigned min, const std::string& slave_majmin) {
        const auto dm_dir = sys_devices / "virtual" / "block" / dm_name;
        fs::create_directories(dm_dir / "slaves" / "backing");
        fs::create_directories(dm_dir / "holders");
        std::ofstream(dm_dir / "dev") << maj << ":" << min << "\n";
        std::ofstream(dm_dir / "slaves" / "backing" / "dev") << slave_majmin << "\n";
        fs::create_directory_symlink(dm_dir, sys_dev / (std::to_string(maj) + ":" + std::to_string(min)));
        return static_cast<uint64_t>(makedev(maj, min));
    };
    auto make_zvol = [&](const std::string& zd_name, unsigned maj, unsigned min, const std::string& pool) {
        const auto zd_dir = sys_devices / "virtual" / "block" / zd_name;
        fs::create_directories(zd_dir / "slaves");
        std::ofstream(zd_dir / "dev") << maj << ":" << min << "\n";
        fs::create_directory_symlink(zd_dir, sys_dev / (std::to_string(maj) + ":" + std::to_string(min)));
        std::ofstream(udev / ("b" + std::to_string(maj) + ":" + std::to_string(min)))
            << "S:zvol/" << pool << "/swap\nE:DEVNAME=/dev/" << zd_name << "\n";
        return static_cast<uint64_t>(makedev(maj, min));
    };
    auto write_udev_zfs = [&](unsigned maj, unsigned min, const std::string& pool) {
        std::ofstream(udev / ("b" + std::to_string(maj) + ":" + std::to_string(min)))
            << "E:ID_FS_TYPE=zfs_member\nE:ID_FS_LABEL=" << pool << "\n";
    };

    const uint64_t nvme = make_disk("nvme0n1", 259, 0);
    (void)make_part("nvme0n1", "nvme0n1p1", 259, 1); // ESP
    (void)make_part("nvme0n1", "nvme0n1p3", 259, 3); // rpool
    (void)make_part("nvme0n1", "nvme0n1p4", 259, 4); // cryptpool slave
    const uint64_t sda = make_disk("sda", 8, 0);
    (void)make_part("sda", "sda1", 8, 1); // Silverblue /sysroot
    (void)make_part("sda", "sda2", 8, 2); // tank mirror 1
    const uint64_t sdc = make_disk("sdc", 8, 32);
    (void)make_part("sdc", "sdc2", 8, 34); // tank mirror 2
    const uint64_t usb_dev = make_disk("sdb", 8, 16);
    (void)make_part("sdb", "sdb1", 8, 17); // removable USB
    (void)make_dm("dm-0", 252, 0, "259:4");
    (void)make_zvol("zd0", 230, 0, "rpool");

    write_udev_zfs(259, 3, "rpool");
    write_udev_zfs(8, 2, "tank");
    write_udev_zfs(8, 34, "tank");
    write_udev_zfs(252, 0, "cryptpool");
    fs::create_directories(kstat / "rpool");
    fs::create_directories(kstat / "tank");
    fs::create_directories(kstat / "cryptpool");
    std::ofstream(swaps) << "Filename\tType\tSize\tUsed\tPriority\n/dev/zd0\tpartition\t1048572\t0\t-2\n";

    // 1. ZFS root + mirror + LUKS-backed ZFS + harmless FUSE/network/AppImage mounts + USB media.
    std::istringstream zfs_mountinfo(
        "1 0 0:42 / / rw,noatime - zfs rpool/ROOT/ubuntu rw,xattr,posixacl\n"
        "2 1 259:1 / /boot/efi rw - vfat /dev/nvme0n1p1 rw\n"
        "3 1 0:43 / /tank rw - zfs tank/data rw\n"
        "4 1 0:44 / /srv/crypt rw - zfs cryptpool/srv rw\n"
        "5 1 0:45 / /home/alice rw - fuse.sshfs alice@host:/home rw\n"
        "6 1 0:46 / /mnt/rclone rw - fuse.rclone remote: rw\n"
        "7 1 0:47 / /run/user/1000/gvfs rw - fuse.gvfsd-fuse gvfsd-fuse rw\n"
        "8 1 0:48 / /run/user/1000/doc rw - fuse.portal portal rw\n"
        "9 1 0:49 / /tmp/.mount_KavruneAbCdEf rw - fuse.Kavrune.AppImage Kavrune-x86_64.AppImage ro\n"
        "10 1 0:50 / /opt/app rw - nfs4 server:/opt rw\n"
        "11 1 0:51 / /srv/smb rw - smb3 //nas/share rw\n"
        "12 1 0:52 / /run rw - tmpfs tmpfs rw\n"
        "13 1 0:53 / /sys/fs/cgroup rw - cgroup2 cgroup2 rw\n"
        "14 1 8:17 / /media/alice/USB rw - vfat /dev/sdb1 rw\n");
    const auto zfs_mounts = parse_mounts(zfs_mountinfo);
    Topology topo;
    topo.sys_dev_block = sys_dev;
    topo.udev_data = udev;
    topo.zfs_kstat = kstat;
    topo.swaps = swaps;
    topo.mounts_override = &zfs_mounts;
    topo.canonical_override = [](const std::string& p) { return p; };
    topo.stat_rdev_override = [&](const std::string& p) -> uint64_t {
        if (p == "/dev/zd0") return static_cast<uint64_t>(makedev(230, 0));
        return 0;
    };
    const auto prot = protections_with(topo, {"/", "/boot/efi", "/home/alice", "/opt/app", "/srv/crypt"});
    check(prot.uncertainty.empty(), "ZFS root + sshfs/rclone/gvfs/portal/AppImage/nfs/smb3 produces zero false-positive lockout");
    check(prot.system.contains(nvme), "ZFS root + LUKS-backed ZFS protects nvme backing disk");
    check(prot.system.contains(sda) && prot.system.contains(sdc), "ZFS mirror protects all member disks");
    check(prot.swap.contains(nvme), "ZFS zvol swap protects its pool backing disk");
    check(!prot.system.contains(usb_dev) && !prot.swap.contains(usb_dev), "unrelated USB drive stays eligible on ZFS root");

    // 2. Fedora Silverblue & NixOS overlay mounts (including self-shadowing /usr and /var/lib/docker).
    std::istringstream overlay_mountinfo(
        "1 0 8:1 / /sysroot ro - ext4 /dev/sda1 ro\n"
        "2 1 8:1 /ostree/deploy/fedora/deploy/0 / rw - ext4 /dev/sda1 rw\n"
        "3 2 0:60 / /etc rw - overlay overlay rw,lowerdir=/sysroot/ostree/etc,upperdir=/sysroot/ostree/var/etc,workdir=/sysroot/ostree/var/.etc-work\n"
        "4 2 0:61 / /usr rw - overlay overlay rw,lowerdir=/usr,upperdir=/run/usroverlay/up,workdir=/run/usroverlay/work\n"
        "5 2 0:62 / /run rw - tmpfs tmpfs rw\n"
        "6 2 0:63 / /var/lib/docker/overlay2/layer/merged rw - overlay overlay rw,lowerdir=l/ABC:l/DEF,upperdir=/var/lib/docker/overlay2/layer/diff,workdir=/var/lib/docker/overlay2/layer/work\n"
        "7 2 8:17 / /media/alice/USB rw - vfat /dev/sdb1 rw\n");
    const auto ovl_mounts = parse_mounts(overlay_mountinfo);
    Topology ovl_topo = topo;
    ovl_topo.zfs_kstat = cleanup.root / "absent_kstat";
    std::ofstream(cleanup.root / "empty_swaps") << "Filename\tType\tSize\tUsed\tPriority\n";
    ovl_topo.swaps = cleanup.root / "empty_swaps";
    ovl_topo.mounts_override = &ovl_mounts;
    const auto ovl_prot = protections_with(ovl_topo, {"/", "/etc", "/usr", "/var"});
    check(ovl_prot.uncertainty.empty(), "Silverblue/NixOS overlays and Docker overlays produce zero false-positive lockout");
    check(ovl_prot.system.contains(sda), "overlay layers resolve and protect physical root disk");
    check(!ovl_prot.system.contains(usb_dev), "unrelated USB drive remains eligible under Silverblue/NixOS overlays");

    // 3. Unresolvable critical ZFS or unknown FUSE or unresolvable overlay still fails closed.
    std::istringstream missing_zfs_mountinfo("1 0 0:99 / / rw - zfs missingpool/ROOT rw\n");
    const auto missing_zfs = parse_mounts(missing_zfs_mountinfo);
    ovl_topo.mounts_override = &missing_zfs;
    check(!protections_with(ovl_topo, {"/"}).uncertainty.empty(), "unresolved critical ZFS pool still fails closed");

    std::istringstream unknown_fuse_mountinfo(
        "1 0 8:1 / / rw - ext4 /dev/sda1 rw\n"
        "2 1 0:98 / /home rw - fuse.custom custom rw\n");
    const auto unknown_fuse = parse_mounts(unknown_fuse_mountinfo);
    ovl_topo.mounts_override = &unknown_fuse;
    check(!protections_with(ovl_topo, {"/", "/home"}).uncertainty.empty(), "unknown critical FUSE mount still fails closed");

    // 4. Overlay mounted over USB path protects that USB disk.
    std::istringstream usb_overlay_mountinfo(
        "1 0 8:1 / / rw - ext4 /dev/sda1 rw\n"
        "2 1 8:17 / /mnt/usb rw - vfat /dev/sdb1 rw\n"
        "3 1 0:64 / /opt/layered rw - overlay overlay rw,lowerdir=/usr,upperdir=/mnt/usb/up,workdir=/mnt/usb/work\n");
    const auto usb_ovl = parse_mounts(usb_overlay_mountinfo);
    ovl_topo.mounts_override = &usb_ovl;
    const auto usb_ovl_prot = protections_with(ovl_topo, {"/", "/opt/layered"});
    check(usb_ovl_prot.uncertainty.empty() && usb_ovl_prot.system.contains(usb_dev),
          "overlay backed by a removable USB directory protects that USB drive");
}
void blank_serial_fallback_tests() {
    using namespace kavrune;
    char pattern[] = "/tmp/kavrune-sysfs-usb-XXXXXX";
    const char* created = ::mkdtemp(pattern);
    if (!created) throw std::runtime_error("Cannot create USB sysfs fixture");
    struct Cleanup {
        fs::path root;
        ~Cleanup() { std::error_code ignored; fs::remove_all(root, ignored); }
    } cleanup{created};

    const auto usb_node = cleanup.root / "devices/pci0000:00/0000:00:14.0/usb1/1-2";
    const auto block_node = usb_node / "1-2:1.0/host0/target0:0:0/0:0:0:0/block/sdb";
    fs::create_directories(block_node);
    fs::create_directories(cleanup.root / "bus/usb");
    fs::create_directory_symlink(cleanup.root / "bus/usb", usb_node / "subsystem");
    std::ofstream(usb_node / "idVendor") << "0781\n";
    std::ofstream(usb_node / "idProduct") << "5567\n";
    std::ofstream(usb_node / "devpath") << "2\n";

    std::string port, vid, pid;
    check(read_usb_hardware_identity(block_node, port, vid, pid), "sysfs USB hardware identity parses VID/PID/devpath");
    check(vid == "0781" && pid == "5567" && port == "1-2 (devpath 2)", "extracted USB port, VID, and PID match sysfs");

    Device blank = usb();
    blank.serial.clear();
    blank.serial_missing = true;
    blank.usb_port = port;
    blank.usb_vid = vid;
    blank.usb_pid = pid;
    blank.id = "Generic-USB@usb:0781:5567:1-2_devpath_2:17179869184:1000000";
    check(device_safety_reason(blank, false, false, false).empty(),
          "blank-serial USB device with port/VID/PID/size/TimeDetected is eligible");
    check(same_identity(blank, blank), "blank-serial composite identity matches itself");

    for (auto member : {&Device::usb_port, &Device::usb_vid, &Device::usb_pid, &Device::id, &Device::path, &Device::sysfs_path}) {
        auto drifted = blank;
        drifted.*member += "-drift";
        check(!same_identity(blank, drifted), "blank-serial identity rejects drift in port/VID/PID/paths");
    }
    for (auto member : {&Device::size, &Device::time_detected, &Device::device_number}) {
        auto drifted = blank;
        ++(drifted.*member);
        check(!same_identity(blank, drifted), "blank-serial identity rejects drift in size/TimeDetected/dev_t");
    }
    for (auto member : {&Device::usb_port, &Device::usb_vid, &Device::usb_pid}) {
        auto missing = blank;
        missing.*member = "";
        check(!device_safety_reason(missing, false, false, false).empty(),
              "blank-serial drive missing port/VID/PID is rejected");
    }
    auto non_usb = blank;
    non_usb.connection = "sdio";
    check(!device_safety_reason(non_usb, false, false, false).empty(),
          "blank-serial fallback requires USB connection bus");

    auto inconsistent = usb();
    inconsistent.serial_missing = true;
    check(!device_safety_reason(inconsistent, false, false, false).empty(),
          "non-empty serial cannot declare serial_missing");
    check(!same_identity(inconsistent, inconsistent),
          "inconsistent serial_missing state is rejected");
}
void dbus_cancellation_and_timeout_audit() {
    using namespace kavrune;
    check(dbus_polkit_timeout_ms == G_MAXINT, "Polkit-authenticated D-Bus calls use infinite G_MAXINT timeout");
    check(dbus_query_timeout_ms == 30000, "read-only metadata queries keep bounded 30s timeout");

    // Pre-cancelled call throws Cancelled without blocking.
    std::atomic_bool pre_cancelled{true};
    bool threw_cancelled = false;
    try {
        (void)call(nullptr, base, block_iface, "OpenForRestore", nullptr, G_VARIANT_TYPE("(h)"),
                   dbus_polkit_timeout_ms, &pre_cancelled);
    } catch (const Cancelled&) {
        threw_cancelled = true;
    }
    check(threw_cancelled, "pre-cancelled D-Bus helper throws Cancelled immediately");

    // Live in-process peer-to-peer D-Bus socketpair cancellation test.
    int sv[2]{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair created for peer D-Bus test");
    GError* err = nullptr;
    GSocket* server_sock = g_socket_new_from_fd(sv[1], &err);
    GSocket* client_sock = g_socket_new_from_fd(sv[0], &err);
    check(server_sock && client_sock, "GIO sockets wrap socketpair");
    GSocketConnection* server_conn_io = g_socket_connection_factory_create_connection(server_sock);
    GSocketConnection* client_conn_io = g_socket_connection_factory_create_connection(client_sock);
    g_object_unref(server_sock);
    g_object_unref(client_sock);

    gchar* guid = g_dbus_generate_guid();
    GDBusConnection* server_dbus = nullptr;
    GMainContext* server_ctx = g_main_context_new();
    GMainLoop* server_loop = g_main_loop_new(server_ctx, FALSE);
    struct ServerState {
        std::vector<GDBusMethodInvocation*> held_invocations;
        std::mutex mutex;
        std::condition_variable cv;
        bool received = false;
    } state;

    std::thread server_thread([&] {
        g_main_context_push_thread_default(server_ctx);
        GError* s_err = nullptr;
        server_dbus = g_dbus_connection_new_sync(G_IO_STREAM(server_conn_io), guid,
            static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_SERVER |
                                              G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_ALLOW_ANONYMOUS),
            nullptr, nullptr, &s_err);
        if (s_err) g_clear_error(&s_err);
        static const gchar xml[] =
            "<node><interface name='org.freedesktop.UDisks2.Block'>"
            "<method name='OpenForRestore'><arg type='a{sv}' name='options' direction='in'/><arg type='h' name='fd' direction='out'/></method>"
            "</interface></node>";
        GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(xml, nullptr);
        GDBusInterfaceVTable vtable{};
        vtable.method_call = +[](GDBusConnection*, const gchar*, const gchar*, const gchar*,
                                 const gchar* method_name, GVariant*, GDBusMethodInvocation* invocation,
                                 gpointer data) {
            if (std::string(method_name) == "OpenForRestore") {
                // Intentionally stall without replying to simulate a waiting Polkit prompt.
                // GIO transfers full ownership of invocation to method_call.
                auto* st = static_cast<ServerState*>(data);
                std::lock_guard<std::mutex> lock(st->mutex);
                st->held_invocations.push_back(invocation);
                st->received = true;
                st->cv.notify_all();
            } else {
                g_dbus_method_invocation_return_dbus_error(invocation,
                    "org.freedesktop.DBus.Error.UnknownMethod", "Unsupported");
            }
        };
        guint reg_id = 0;
        if (server_dbus && info) {
            reg_id = g_dbus_connection_register_object(server_dbus, "/org/freedesktop/UDisks2/block_devices/test",
                                                       info->interfaces[0], &vtable, &state, nullptr, nullptr);
            g_main_loop_run(server_loop);
        }
        if (info) g_dbus_node_info_unref(info);
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            for (auto* inv : state.held_invocations) g_object_unref(inv);
            state.held_invocations.clear();
        }
        if (server_dbus) {
            if (reg_id) g_dbus_connection_unregister_object(server_dbus, reg_id);
            g_dbus_connection_close_sync(server_dbus, nullptr, nullptr);
            while (g_main_context_iteration(server_ctx, FALSE)) {}
            g_object_unref(server_dbus);
            server_dbus = nullptr;
        }
        while (g_main_context_iteration(server_ctx, FALSE)) {}
        g_main_context_pop_thread_default(server_ctx);
    });

    GDBusConnection* client_dbus = g_dbus_connection_new_sync(G_IO_STREAM(client_conn_io), nullptr,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT, nullptr, nullptr, &err);
    if (err) {
        std::string msg = err->message;
        g_clear_error(&err);
        throw std::runtime_error("Client D-Bus auth failed: " + msg);
    }

    std::atomic_bool cancel{false};
    std::thread trigger([&] {
        std::unique_lock<std::mutex> lock(state.mutex);
        state.cv.wait_for(lock, std::chrono::milliseconds(500), [&] { return state.received; });
        cancel.store(true, std::memory_order_relaxed);
    });
    const auto started = std::chrono::steady_clock::now();
    bool live_cancelled = false;
    try {
        GError* call_err = nullptr;
        (void)try_call_fd(client_dbus, "/org/freedesktop/UDisks2/block_devices/test", block_iface,
                          "OpenForRestore", g_variant_new("(@a{sv})", options()),
                          dbus_polkit_timeout_ms, &cancel, &call_err);
        if (call_err) g_clear_error(&call_err);
    } catch (const Cancelled&) {
        live_cancelled = true;
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    trigger.join();
    check(live_cancelled && elapsed_ms < 2000,
          "GCancellable bound to atomic cancel aborts stalled G_MAXINT D-Bus call promptly");

    // Verify error classification distinguishes unavailable methods from Polkit dismissal.
    GError* unknown_err = g_dbus_error_new_for_dbus_error("org.freedesktop.DBus.Error.UnknownMethod", "missing");
    GError* not_supp_err = g_dbus_error_new_for_dbus_error("org.freedesktop.UDisks2.Error.NotSupported", "unsupported");
    GError* dismissed_err = g_dbus_error_new_for_dbus_error("org.freedesktop.UDisks2.Error.NotAuthorizedDismissed", "dismissed");
    check(is_dbus_method_unavailable(unknown_err) && is_dbus_method_unavailable(not_supp_err),
          "UnknownMethod and NotSupported trigger clean OpenDevice fallback");
    check(!is_dbus_method_unavailable(dismissed_err),
          "Polkit dismissal does not fall back to stack a second authorization prompt");
    g_clear_error(&unknown_err);
    g_clear_error(&not_supp_err);
    g_clear_error(&dismissed_err);

    g_dbus_connection_close_sync(client_dbus, nullptr, nullptr);
    g_object_unref(client_dbus);
    g_main_loop_quit(server_loop);
    server_thread.join();
    while (g_main_context_iteration(nullptr, FALSE)) {}
    g_main_loop_unref(server_loop);
    g_main_context_unref(server_ctx);
    g_object_unref(server_conn_io);
    g_object_unref(client_conn_io);
    g_free(guid);
}
}
int main() {
    try {
        identity_tests();
        eligibility_tests();
        format_tests();
        topology_fixtures();
        home_directory_fixtures();
        zfs_overlay_fuse_fixtures();
        blank_serial_fallback_tests();
        dbus_cancellation_and_timeout_audit();
        std::cout << "Storage safety: " << checks << " checks passed (no devices opened).\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
