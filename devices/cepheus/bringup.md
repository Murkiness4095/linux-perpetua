# Xiaomi Mi 9 (cepheus) bring-up record

Kept in this tree's branch, not in the device workspace: it holds no
serial numbers, addresses or backups. The full add-device record with
those belongs in the device's own workspace.

## Step 0: survey (2026-12-22)

- Device: Xiaomi Mi 9, codename `cepheus`, SoC SM8150 (Snapdragon 855),
  upstream dtsi `sm8150`.
- Boot chain on the test device: **Mu UEFI (Project Aloha 2412.74) →
  systemd-boot → Linux**, root on the internal UFS, ext4 or tmpfs.
  systemd-boot loads the EFI kernel, external DTB and generation initrd.
  This does not use the Android boot-image adapter or the built-in FDT handoff.
- Bootloader tree: the Mu UEFI image ships
  `Platforms/SurfaceDuo1Pkg/Device/xiaomi-cepheus/DeviceTreeBlob/Linux/linux-cepheus.dtb`,
  whose root is model "Xiaomi Mi 9", compatible "xiaomi,cepheus",
  "qcom,sm8150", with simple-framebuffer and the board clocks in /chosen.
  This is the firmware's fallback tree, not the per-generation DTB we test.
- Reference kernel: Murkiness4095/cepheus-linux at `f3ef4c6`, based on
  qianxiao1234/cepheus-linux. It has the device tree, the EA8076 panel
  driver, the FTS521 touch driver (vendor style, `fts_lib` included), the
  wireless charger (idt,p9220) and a full defconfig-derived config.
- 5 GHz Wi-Fi authentication times out on the reference; RTC is wrong.

## Step 1: import (in progress)

Imported:

- `sm8150-xiaomi-cepheus.dts`, `devices/cepheus/`, `sm8150.config`.
- `panel-samsung-ea8076.c`.
- FTS521 over I²C uses the in-tree `stmfts5` driver and standard touchscreen
  binding. Its FIFO command and contact layout match the reference driver.
  Touch and resume still need a device test.

Still missing in this tree, so left out of the DTS for now:

- QDSP6/APR and the SM8150 sound card (`&sound`, `&q6asmdai`,
  `&q6afedai` are deleted from the tree, the reference version is
  attached to the record). `CONFIG_SND_SOC_MSM8996` exists but the
  labels do not.
- pm8150b charger and fuel gauge (`&pm8150b_charger`, `&pm8150b_fg`).
  This tree's pm8150b.dtsi has no such nodes and no driver or binding
  for them.
- idt,p9220 wireless charger.

## Step 2: boot (not started)

Use the matching Image and external DTB in a NixOS generation. Keep the
known-good generation bootable and verify a cold boot to Denial before
making this kernel the main flake input.
