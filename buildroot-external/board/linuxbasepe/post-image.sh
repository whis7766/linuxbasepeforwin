#!/usr/bin/env bash
# post-image: 把内核与外置 initramfs 打成 BIOS+UEFI 双启动 ISO。
# rootfs 走 rootfs.cpio.gz（grub initrd），不在内核里内嵌，
# 这样包集合变化时 final 阶段无需重编内核。
set -euo pipefail
BOARD_DIR="$(dirname "$0")"
BINARIES_DIR="$1"

ISO_ROOT="$(mktemp -d)"
trap 'rm -rf "${ISO_ROOT}"' EXIT
mkdir -p "${ISO_ROOT}/boot/grub"

cp "${BINARIES_DIR}/bzImage" "${ISO_ROOT}/boot/bzImage"
cp "${BINARIES_DIR}/rootfs.cpio.gz" "${ISO_ROOT}/boot/rootfs.cpio.gz"
cp "${BOARD_DIR}/grub.cfg" "${ISO_ROOT}/boot/grub/grub.cfg"

# 显式生成 UEFI 引导镜像：grub-mkrescue 在部分 runner 上不会自动加 EFI/BOOT，
# 这里用 grub-mkstandalone 内置 cfg，确保 EFI 目录一定存在且能读到 /boot。
mkdir -p "${ISO_ROOT}/EFI/BOOT"
if command -v grub-mkstandalone >/dev/null; then
  ( cd "${ISO_ROOT}" && grub-mkstandalone -O x86_64-efi \
      -o "${ISO_ROOT}/EFI/BOOT/BOOTX64.EFI" \
      --modules="normal linux search part_gpt part_msdos fat iso9660" \
      "boot/grub/grub.cfg=boot/grub/grub.cfg" )
fi

grub-mkrescue -o "${BINARIES_DIR}/linuxbasepe.iso" "${ISO_ROOT}" \
  -- -volid LINUXBASEPE

echo "ISO written: ${BINARIES_DIR}/linuxbasepe.iso"

# 自检默认变体：grub 默认进 selftest 项（default=2），供 CI QEMU / PVE 真机自检直接引导。
# 不在 CI 里重打包主 ISO（isohybrid GPT 重打包会分区重叠）。
SELF_ROOT="$(mktemp -d)"
cp -a "${ISO_ROOT}/." "${SELF_ROOT}/"
sed -i 's/^set default=0/set default=2/; s/^set timeout=3/set timeout=1/' \
  "${SELF_ROOT}/boot/grub/grub.cfg"
if command -v grub-mkstandalone >/dev/null; then
  ( cd "${SELF_ROOT}" && grub-mkstandalone -O x86_64-efi \
      -o "${SELF_ROOT}/EFI/BOOT/BOOTX64.EFI" \
      --modules="normal linux search part_gpt part_msdos fat iso9660" \
      "boot/grub/grub.cfg=boot/grub/grub.cfg" )
fi
grub-mkrescue -o "${BINARIES_DIR}/linuxbasepe-selftest.iso" "${SELF_ROOT}" \
  -- -volid LINUXBASEPE-ST
rm -rf "${SELF_ROOT}"
echo "ISO written: ${BINARIES_DIR}/linuxbasepe-selftest.iso"
