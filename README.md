# GPU zap firmware, Onyx Boox Go Color 7 Gen 2

`a615_zap` takes the Adreno 619 GPU out of secure mode when the driver starts.
Without it the GPU does not work. The device tree on the `main` branch loads it from:

    /lib/firmware/qcom/sm6350/onyx/gc7g2/a615_zap.{mdt,b00,b01,b02}

```sh
sudo mkdir -p /lib/firmware/qcom/sm6350/onyx/gc7g2
sudo cp qcom/sm6350/onyx/gc7g2/a615_zap.* /lib/firmware/qcom/sm6350/onyx/gc7g2/
```

## Not open source

These files are proprietary firmware, taken unchanged from the vendor partition of the
tablet. They belong to Qualcomm and/or Onyx. They are not covered by the kernel's license,
no license for them is known, and none is granted here. They are on a branch of their own
so they stay apart from the kernel source. Rights holders who want them removed can open
an issue.

## Other GPU firmware

The GPU also needs `qcom/a630_sqe.fw`, from
[linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware), and
`qcom/a619_gmu.bin`, which is not in this repository.
