# Linux for the Onyx Boox Go Color 7 Gen 2

Mainline Linux 7.4 with support for the Onyx Boox Go Color 7 Gen 2
(Qualcomm SM6350, colour e-ink). This is the kernel of the postmarketOS port.

This is an unofficial community port. It is not affiliated with Onyx.

## Layout

The first commit is an unmodified snapshot of
[torvalds/linux](https://github.com/torvalds/linux) at
`64d0b2eb8742862beb59c400a33fafcf924f1165`, without its history.
Every later commit is part of the port:

| Area | Change |
|---|---|
| `arch/arm64/boot/dts/qcom/sm6350-onyx-gocolor7-gen2.dts` | Board device tree |
| `arch/arm64/boot/dts/qcom/gc7g2-battery.dtsi` | Battery OCV/resistance tables |
| `arch/arm64/configs/gc7g2_defconfig` | Full kernel configuration |
| `drivers/gpu/drm/panel/panel-onyx-eink-tcon.c` | E-ink TCON (MachXO3) DSI link |
| `drivers/gpu/drm/tiny/onyx-epd.c` | KMS display that hands frames to the `epdd` panel daemon |
| `drivers/power/supply/qcom_pm7250b_chg_lite.c` | PM7250B charger status and battery reporting |
| `drivers/soc/qcom/onyx-root-compat.c` | Undoes the root compatible that Onyx's bootloader overwrites |
| `drivers/pinctrl/qcom/pinctrl-sm6350.c` | eGPIO support for GPIOs 127–155 |
| `drivers/video/backlight/lm3630a_bl.c` | Colour-temperature frontlight and boost setting |
| `drivers/regulator/fp9931.c` | E-ink PMIC register cache fixes |
| `drivers/firmware/qcom/qcom_scm.c` | `reboot edl` |
| `drivers/usb/typec/tcpm/tcpm.c` | USB-C hubs that use Power Delivery stay powered in host mode |
| `drivers/gpu/drm/msm/` | DSI RGB swap property, `msm.kms_client=0` |
| `drivers/clk/qcom/gcc-sm6350.c`, `drivers/iio/adc/qcom-spmi-adc5.c` | Small SoC fixes |

## Building

```sh
make ARCH=arm64 LLVM=1 gc7g2_defconfig
make ARCH=arm64 LLVM=1 -j"$(nproc)"
```

This produces `arch/arm64/boot/Image.gz` and
`arch/arm64/boot/dts/qcom/sm6350-onyx-gocolor7-gen2.dtb`.

### The DTB needs your device's dtbo

Onyx's bootloader always applies an overlay from the device's `dtbo` partition
to the boot DTB. If that overlay fails to apply, the bootloader refuses to boot.
`tools/onyx/add_overlay_sink.py` gives the overlay's labels harmless targets.
It needs [python-fdt](https://pypi.org/project/fdt/) and a copy of the `dtbo`
partition from your own tablet:

```sh
python3 tools/onyx/add_overlay_sink.py \
    arch/arm64/boot/dts/qcom/sm6350-onyx-gocolor7-gen2.dtb dtbo.img gc7g2.dtb
```

The `dtbo` image is Onyx's and is **not** included in this repository.

### Firmware

The GPU needs a signed `a615_zap` file. It is proprietary, so it is kept apart from
the kernel source, on the [`firmware`](../../tree/firmware) branch. All other
firmware from the device is **not** included.

## Before you boot it: VCOM

The e-ink panel's VCOM is set in the DTS (`vcom` regulator, 1.941 V). That value
matches one tablet: Onyx's bootloader passes the panel's own value on the stock
command line as `fp9931:vcom=-<microvolts>`. Your panel may need a different VCOM.
Check the stock command line of your tablet and change the `vcom` regulator to
match before booting. A wrong VCOM can damage the panel over time.

## License

GPL-2.0, like the rest of the Linux kernel (see `COPYING`).
