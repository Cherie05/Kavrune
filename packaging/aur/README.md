# Arch / Omarchy AUR Packaging (`kavrune`)

These files build Kavrune from the release source tarball using CMake and Ninja, run all non-hardware CTest suites (`core-safety`, `storage-safety`, CLI simulation, and GTK tests), and install the desktop binary, CLI, icons, AppStream metadata, documentation, and MIT license.

## Preparing an AUR release

1. Tag and publish the release tarball (`v0.2.0`).
2. Update `sha256sums` in `PKGBUILD` from `SKIP` to the verified tarball SHA-256:
   ```sh
   updpkgsums
   ```
3. Regenerate `.SRCINFO` from `PKGBUILD`:
   ```sh
   makepkg --printsrcinfo > .SRCINFO
   ```
4. Build, test, and lint locally on an Arch / Omarchy host:
   ```sh
   makepkg -sCc
   namcap PKGBUILD kavrune-*.pkg.tar.zst
   ```
