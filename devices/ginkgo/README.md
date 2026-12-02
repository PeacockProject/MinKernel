# ginkgo (Xiaomi Redmi Note 8 / SM6125)

Build the Qualcomm chainloader boot image:

```sh
make SOC=qcom DEVICE=ginkgo bootimg-nokernel
# -> out/bootimg/mk-ginkgo-boot.img
```

`sm6125-xiaomi-ginkgo.dtb` is checked in as a flattened mainline device tree
(64,063 bytes, sha256
`477f45eeaa534b8d700e4a13943585e06d0642a62aa2b2c9b21247d42800e7ab`). MinKernel
stays self-contained: the ginkgo DTS uses `#include`s that only resolve inside
the kernel tree, so building it here would require vendoring kernel headers.

To refresh it, build the DTB from the mainline ginkgo tree and replace the file:

```sh
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- qcom/sm6125-xiaomi-ginkgo.dtb
cp arch/arm64/boot/dts/qcom/sm6125-xiaomi-ginkgo.dtb \
   devices/ginkgo/sm6125-xiaomi-ginkgo.dtb
```

`devices/layouts/ginkgo.env` records the stock boot-image geometry (4 KiB pages,
header v2, DTB at `0x01f00000`). The Makefile picks `out/stage0/mk-stage0.bin`
as the boot kernel for `SOC=qcom`; MediaTek continues to pack the gzipped
kernel payload.
