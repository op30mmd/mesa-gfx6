#!/usr/bin/env python3

import argparse
import os
import shutil
import subprocess
from pathlib import Path


def copy_file(src, dst, mode=None):
    src_path = Path(src)
    if not src_path.exists():
        return False
    dst_path = Path(dst)
    dst_path.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)
    if mode is not None:
        os.chmod(dst, mode)
    return True


def ensure_symlink(link_path, target_rel):
    if link_path.is_symlink() or link_path.exists():
        link_path.unlink()
    link_path.symlink_to(target_rel)


def stage_amd64(build_dir, source_dir):
    pkg_dir = source_dir / "pkg"
    lib_dir = pkg_dir / "usr" / "lib" / "x86_64-linux-gnu"
    share_dir = pkg_dir / "usr" / "share"

    dri_dir = build_dir / "src" / "gallium" / "targets" / "dri"
    gallium_libs = list(dri_dir.glob("libgallium-*.so"))
    if gallium_libs:
        for g in gallium_libs:
            copy_file(g, lib_dir / g.name, 0o755)
            video_links = [
                "radeonsi_drv_video.so",
                "r600_drv_video.so",
                "nouveau_drv_video.so",
                "virtio_gpu_drv_video.so",
            ]
            for vl in video_links:
                ensure_symlink(lib_dir / "dri" / vl, f"../{g.name}")

    dril_so = build_dir / "src" / "gallium" / "targets" / "dril" / "libdril_dri.so"
    if dril_so.exists():
        copy_file(dril_so, lib_dir / "dri" / "libdril_dri.so", 0o755)

    copy_file(build_dir / "src" / "gbm" / "libgbm.so.1.0.0", lib_dir / "libgbm.so.1.0.0", 0o755)
    ensure_symlink(lib_dir / "libgbm.so.1", "libgbm.so.1.0.0")

    copy_file(build_dir / "src" / "gbm" / "backends" / "dri" / "dri_gbm.so", lib_dir / "gbm" / "dri_gbm.so", 0o755)

    copy_file(build_dir / "src" / "glx" / "libGLX_mesa.so.0.0.0", lib_dir / "libGLX_mesa.so.0.0.0", 0o755)
    ensure_symlink(lib_dir / "libGLX_mesa.so.0", "libGLX_mesa.so.0.0.0")

    copy_file(build_dir / "src" / "egl" / "libEGL_mesa.so.0.0.0", lib_dir / "libEGL_mesa.so.0.0.0", 0o755)
    ensure_symlink(lib_dir / "libEGL_mesa.so.0", "libEGL_mesa.so.0.0.0")

    copy_file(build_dir / "src" / "amd" / "vulkan" / "libvulkan_radeon.so", lib_dir / "libvulkan_radeon.so", 0o755)
    copy_file(build_dir / "src" / "intel" / "vulkan" / "libvulkan_intel.so", lib_dir / "libvulkan_intel.so", 0o755)
    copy_file(build_dir / "src" / "intel" / "vulkan_hasvk" / "libvulkan_intel_hasvk.so", lib_dir / "libvulkan_intel_hasvk.so", 0o755)
    copy_file(build_dir / "src" / "gallium" / "targets" / "lavapipe" / "libvulkan_lvp.so", lib_dir / "libvulkan_lvp.so", 0o755)

    icd_dir = share_dir / "vulkan" / "icd.d"
    copy_file(build_dir / "src" / "amd" / "vulkan" / "radeon_icd.x86_64.json", icd_dir / "radeon_icd.x86_64.json", 0o644)
    copy_file(build_dir / "src" / "intel" / "vulkan" / "intel_icd.x86_64.json", icd_dir / "intel_icd.x86_64.json", 0o644)
    copy_file(build_dir / "src" / "intel" / "vulkan_hasvk" / "intel_hasvk_icd.x86_64.json", icd_dir / "intel_hasvk_icd.x86_64.json", 0o644)
    copy_file(build_dir / "src" / "gallium" / "targets" / "lavapipe" / "lvp_icd.x86_64.json", icd_dir / "lvp_icd.x86_64.json", 0o644)

    copy_file(build_dir / "src" / "egl" / "50_mesa.json", share_dir / "glvnd" / "egl_vendor.d" / "50_mesa.json", 0o644)


def stage_i386(build_dir, source_dir):
    pkg_dir = source_dir / "pkg32"
    lib_dir = pkg_dir / "usr" / "lib" / "i386-linux-gnu"
    copy_file(build_dir / "src" / "amd" / "vulkan" / "libvulkan_radeon.so", lib_dir / "libvulkan_radeon.so", 0o755)


def build_deb(pkg_dir, deb_path):
    cmd = []
    if shutil.which("fakeroot"):
        cmd.append("fakeroot")
    cmd.extend(["dpkg-deb", "--build", "--root-owner-group", str(pkg_dir), str(deb_path)])
    print(f"Building deb package: {deb_path.name}")
    subprocess.check_call(cmd)


def main():
    parser = argparse.ArgumentParser(description="Stage files and build Debian package for Mesa.")
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--source-dir", required=True, type=Path)
    parser.add_argument("--arch", required=True, choices=["amd64", "i386"])
    parser.add_argument("--stamp", required=True, type=Path)
    args = parser.parse_args()

    if args.arch == "amd64":
        stage_amd64(args.build_dir, args.source_dir)
        build_deb(args.source_dir / "pkg", args.source_dir / "mesa-vulkan-radv-oland.deb")
    elif args.arch == "i386":
        stage_i386(args.build_dir, args.source_dir)
        build_deb(args.source_dir / "pkg32", args.source_dir / "mesa-vulkan-radv-oland-i386.deb")

    args.stamp.parent.mkdir(parents=True, exist_ok=True)
    with open(args.stamp, "w") as f:
        f.write("done\n")


if __name__ == "__main__":
    main()
