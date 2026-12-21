# Xiaomi Mi 9 (cepheus) bring-up record

Kept in this tree's branch, not in the device workspace: it holds no
serial numbers, addresses or backups. The full add-device record with
those belongs in the device's own workspace.

## Step 0: survey (2026-12-22)

- Device: Xiaomi Mi 9, codename `cepheus`, SoC SM8150 (Snapdragon 855),
  upstream dtsi `sm8150`.
- Boot chain on the test device: **Mu UEFI (Project Aloha 2412.74) →
  systemd-boot → Linux**, root on the internal UFS, ext4 or tmpfs.
  This is not the stock Android bootloader, so the `android-gki`
  adapter does not describe it. The device entry uses `android-gki` for
  now because `devices/boot` has no UEFI adapter; adding one is step 1
  work when the boot images are written.
- Bootloader tree: the Mu UEFI image ships
  `Platforms/SurfaceDuo1Pkg/Device/xiaomi-cepheus/DeviceTreeBlob/Linux/linux-cepheus.dtb`,
  whose root is model "Xiaomi Mi 9", compatible "xiaomi,cepheus",
  "qcom,sm8150", with simple-framebuffer and the board clocks in /chosen.
  **Reconstructed** from the UEFI image, not captured from a stock boot:
  the device has run Linux for a long time. The first boot of step 2
  proves the description.
- Reference kernel: Murkiness4095/cepheus-linux at `f3ef4c6`, based on
  qianxiao1234/cepheus-linux. It has the device tree, the EA8076 panel
  driver, the FTS521 touch driver (vendor style, `fts_lib` included), the
  wireless charger (idt,p9220) and a full defconfig-derived config.
- 5 GHz Wi-Fi authentication times out on the reference; RTC is wrong.

## Step 1: import (in progress)

Imported:

- `sm8150-xiaomi-cepheus.dts`, `devices/cepheus/`, `sm8150.config`.
- `panel-samsung-ea8076.c`.

Still missing in this tree, so left out of the DTS for now:

- QDSP6/APR and the SM8150 sound card (`&sound`, `&q6asmdai`,
  `&q6afedai` are deleted from the tree, the reference version is
  attached to the record). `CONFIG_SND_SOC_MSM8996` exists but the
  labels do not.
- pm8150b charger and fuel gauge (`&pm8150b_charger`, `&pm8150b_fg`).
  This tree's pm8150b.dtsi has no such nodes and no driver or binding
  for them.
- FTS521 touchscreen: the reference driver is a vendor stack and may
  not be imported as is (devices/README). A standard input driver has
  to be written, or an upstream one found.
- idt,p9220 wireless charger.

## Step 2: boot (not started)

Needs a built Image and a boot path that writes the UEFI ESP. Not done
yet: no bootloader write without a recovery path in the record.
