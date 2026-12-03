Name:           kavrune
Version:        0.2.0
Release:        1%{?dist}
Summary:        Native Linux USB image writer with read-back verification

License:        MIT
URL:            https://github.com/Cherie05/Kavrune
Source0:        %{url}/archive/refs/tags/v%{version}/%{name}-%{version}.tar.gz

BuildRequires:  cmake >= 3.22
BuildRequires:  gcc-c++
BuildRequires:  ninja-build
BuildRequires:  pkgconfig(gtk4) >= 4.12
BuildRequires:  pkgconfig(libadwaita-1) >= 1.4
BuildRequires:  pkgconfig(gio-2.0)
BuildRequires:  pkgconfig(gio-unix-2.0)
BuildRequires:  pkgconfig(openssl) >= 3
BuildRequires:  glib2-devel
BuildRequires:  python3
BuildRequires:  desktop-file-utils
BuildRequires:  appstream
BuildRequires:  xorg-x11-server-Xvfb
BuildRequires:  dbus-daemon

Requires:       udisks2 >= 2.9
Requires:       polkit
Requires:       dosfstools
Requires:       exfatprogs
Requires:       e2fsprogs
Requires:       hicolor-icon-theme

%description
Kavrune is a native offline Linux desktop utility and CLI for streaming raw
hybrid ISO, IMG, and RAW disk images to removable USB drives with mandatory
O_DIRECT SHA-256 read-back verification.

Privileged storage operations run strictly unprivileged through UDisks2 and the
desktop Polkit authentication agent without custom root daemons or SUID
binaries. Includes system/ZFS/overlay protection, blank-serial composite USB
pinning, GPT header cleanup, drive formatting, raw backup, and read-only scans.

%prep
%autosetup -n Kavrune-%{version}

%build
%cmake -G Ninja \
  -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_TESTING=ON \
  -DKAVRUNE_BUILD_DESKTOP=ON \
  -DKAVRUNE_SANITIZERS=OFF
%cmake_build

%install
%cmake_install

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/org.kavrune.Kavrune.desktop
appstreamcli validate --no-net %{buildroot}%{_datadir}/metainfo/org.kavrune.Kavrune.metainfo.xml
%ctest --output-on-failure --parallel 1 -E 'offline-local-workflows|synthetic-bios-boot'

%files
%license LICENSE
%{_bindir}/kavrune
%{_bindir}/kavrune-cli
%{_datadir}/applications/org.kavrune.Kavrune.desktop
%{_datadir}/icons/hicolor/scalable/apps/org.kavrune.Kavrune.svg
%{_datadir}/metainfo/org.kavrune.Kavrune.metainfo.xml
%{_datadir}/doc/kavrune/
%exclude %{_datadir}/doc/kavrune/LICENSE

%changelog
* Thu Dec 03 2026 Kavrune Contributors <https://github.com/Cherie05/Kavrune/security> - 0.2.0-1
- Harden D-Bus cancellation (GCancellable) and Polkit infinite timeouts (G_MAXINT)
- Switch raw image flashing to UDisks2 OpenForRestore with OpenDevice fallback
- Fix overlay/FUSE/virtual mount lockouts and add non-privileged ZFS pool resolution
- Add composite USB port + VID:PID + size + TimeDetected fallback for blank-serial drives
- Wipe first and final 1 MiB before streaming to remove ghost backup GPT headers
- Add RPM and AUR packaging metadata and remove distro-specific DEB t64 overrides
