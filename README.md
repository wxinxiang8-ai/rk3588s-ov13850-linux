# RK3588S OV13850 Mainline Linux 6.18 Camera & RKISP v30 Bring-up

End-to-end camera bring-up for an **OmniVision OV13850** MIPI CSI-2 sensor on **Orange Pi 5 Pro (RK3588S)** running **mainline Linux v6.18.39**, covering both:

- **Stage 1 (RAW10 capture)**: `OV13850 → Samsung DCPHY RX → DW MIPI CSI-2 RX → RKCIF/VICAP`
- **Stage 2 (Hardware ISP + 3A)**: `OV13850 → DCPHY RX → CSI-2 RX → RKCIF → CIF→ISP Bridge (rkcif-sditf) → RKISP v30 → NV12 (2112×1568 @ 29.99 fps)` with vendor **RKAIQ 5.0** auto-exposure/AWB via a process-local `LD_PRELOAD` userspace adapter.

## Pipeline Architecture

```text
OV13850 (I2C 0x10, SBGGR10 2112x1568)
   │  MIPI CSI-2 (D-PHY RX)
   ▼
rk3588-mipi-dcphy  ──►  dw-mipi-csi2rx (fdd10000.csi)  ──►  rkcif-mipi0 (rockchip-cif)
                                                                 │
                                        ┌────────────────────────┴────────────────────────┐
                                        ▼ (Stage 1: RAW10)                                ▼ (Stage 2: Hardware ISP)
                                /dev/videoX (BG10)                           rkcif-isp0-0 (CIF→ISP bridge)
                                scripts/raw_mjpeg_server.py                               │
                                                                                          ▼
                                                                             rkisp-isp-subdev (RKISP v30)
                                                                                          │
                                                                    ┌─────────────────────┴─────────────────────┐
                                                                    ▼                                           ▼
                                                             rkisp_mainpath (NV12)                 RKAIQ 3A Server (userspace)
                                                             2112x1568 @ 29.99 fps                 + aiq-mainline-compat.so
```

## Repository Structure

```text
.
├── patches/
│   ├── 0001..0037-*.patch          # Mainline backports: RKCIF/VICAP, DW MIPI CSI-2 RX, Samsung DCPHY RX, Orange Pi 5 Pro DTS
│   ├── 0038..0044-*.patch          # OV13850 DT bindings, V4L2 subdev driver, DTS enablement, Runtime PM & HTS=2400 fixes
│   └── 0045-*.patch                # RKISP v30 driver, videobuf2-cma-sg, Rockchip IOMMU hooks, independent rkcif-sditf bridge, ISP DTS
├── configs/
│   └── rk3588s-ov13850-isp.config  # Kernel config fragment on top of arm64 defconfig
├── scripts/
│   ├── configure-ov13850-2112x1568.sh  # Stage 1 media-ctl/v4l2-ctl RAW10 (BG10) setup
│   ├── raw_mjpeg_server.py             # Stage 1 diagnostic software Bayer demosaic MJPEG preview
│   └── requirements-raw-preview.txt    # Python dependencies for raw_mjpeg_server.py
├── userspace/
│   ├── aiq-mainline-compat.c       # LD_PRELOAD ioctl adapter + topology checker for RKAIQ 5.0 on mainline media graphs
│   ├── Makefile                    # Builds aiq-mainline-compat.so and rkaiq-topology-check
│   ├── rkaiq-mainline-start        # Configures media links/formats and launches rkaiq_3A_server with LD_PRELOAD
│   ├── ov13850-capture             # Single-frame NV12 capture with size/timeout validation + PNG conversion
│   ├── ov13850-preview-start       # Continuous ISP NV12 MJPEG preview launcher
│   ├── isp_mjpeg_server.py         # HTTP MJPEG + snapshot preview server backed by v4l2-ctl + FFmpeg
│   └── systemd/
│       ├── rkaiq-mainline.conf     # systemd drop-in for rkaiq_3A.service
│       └── ov13850-preview.service # Optional systemd unit for continuous web preview
└── docs/
    └── rkaiq-mainline-compat.md    # GDB/ELF root-cause analysis and IQ 30 fps tuning notes
```

## Kernel Build & Reproduction

### 1. Apply the 45-Patch Series

Tested kernel base:
- **Tag**: `v6.18.39` (`linux-stable`)
- **Base commit**: `f89c296854b755a66657065c35b05406fc18264d`
- **Target board**: Orange Pi 5 Pro (RK3588S), OV13850 on I2C bus 3 (`0x10`)

```bash
git clone --branch v6.18.39 --depth 1 \
  https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git linux-6.18.39
cd linux-6.18.39
git am /path/to/rk3588s-ov13850-linux/patches/*.patch
```

### 2. Configure & Cross-Compile (ARM64)

```bash
export ARCH=arm64
export CROSS_COMPILE=aarch64-linux-gnu-
export O=../out-rk3588s-isp

make O="$O" defconfig
scripts/kconfig/merge_config.sh -m -O "$O" "$O/.config" \
  /path/to/rk3588s-ov13850-linux/configs/rk3588s-ov13850-isp.config
make O="$O" olddefconfig

make O="$O" -j"$(nproc)" Image modules rockchip/rk3588s-orangepi-5-pro.dtb
make O="$O" INSTALL_MOD_PATH=../staging modules_install
```

### 3. Deploy to Target Board

Deploy `Image`, `rk3588s-orangepi-5-pro.dtb`, and `lib/modules/<kernelrelease>/` to the board's `/boot` and `/lib/modules`, and ensure your kernel command line reserves CMA memory (tested with `cma=128M`).

> **Note (Orange Pi 5 Pro Ethernet)**: On boards equipped with the Motorcomm YT6801 PCIe NIC, remember to build and install the out-of-tree `yt6801.ko` module against this kernel tree if wired SSH is required.

## Stage 1: RAW10 Diagnostic Capture (Without ISP)

After booting the patched kernel, verify media nodes with `media-ctl -p` and run:

```bash
sudo apt install v4l-utils python3-numpy python3-opencv
chmod +x scripts/configure-ov13850-2112x1568.sh
./scripts/configure-ov13850-2112x1568.sh
```

Expected RAW10 capture geometry:
- Format: `BG10` (`2112×1568`, `field: none`)
- Stride: `bytesperline = 4224`, `sizeimage = 6623232`

Optional software diagnostic MJPEG stream on port `8080`:

```bash
python3 scripts/raw_mjpeg_server.py \
  --device /dev/video0 --width 2112 --height 1568 \
  --port 8080 --bayer bggr --fast --max-fps 10 \
  --gamma 0.55 --jpeg-encoder software
```

## Stage 2: RKISP v30 + RKAIQ 3A + NV12 (29.99 fps)

### Prerequisites on Target Board

- Vendor `camera-engine-rkaiq` package (tested with **RKAIQ 5.0x4.1**, providing `/usr/bin/rkaiq_3A_server`, `/usr/lib/librkaiq.so`, and `/etc/iqfiles/ov13850_CMK-CT0116_default.json`).
- Runtime tools: `v4l-utils`, `ffmpeg`, `python3`, `systemd`.

### 1. Build & Install Userspace Adapter and Scripts

On the board (with `/usr/include/rkaiq/common` installed, or point `RKAIQ_INC` to the patched kernel's `include/uapi/linux`):

```bash
cd userspace
make
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now rkaiq_3A.service
```

To cross-compile from the host against the patched kernel UAPI headers:

```bash
make -C userspace CC=aarch64-linux-gnu-gcc \
  KERNEL_UAPI=/path/to/linux-6.18.39/include/uapi
```

### 2. Configure Fixed 30 fps in IQ Profile

In `/etc/iqfiles/ov13850_CMK-CT0116_default.json`, update `AecFrameRateMode` so AE locks to 30 fps:

```json
"AecFrameRateMode": {
    "isFpsFix": 1,
    "FpsValue": 30
}
```

### 3. Capture NV12 Photo or Start Web Preview

Single validated NV12 + PNG capture:

```bash
sudo ov13850-capture
```

Continuous NV12 web preview on `http://<board-ip>:8080/`:

```bash
sudo /usr/local/sbin/ov13850-preview-start
```

## Verified Results

- **Resolution & format**: `2112×1568` `NV12` (`4,967,424` bytes/frame) via `rkisp_mainpath`.
- **Measured frame rate**: Steady **`29.99 fps`** across continuous journal capture logs (`pixel_rate=120000000`, `hblank=288`, `vblank=99`, `exposure=1500` → line time 20 μs, frame period 33.34 ms).
- **Boot integration**: Verified automatic `rkaiq_3A.service` startup after reboot and first-frame NV12 capture.
- **Technical notes**: See [docs/rkaiq-mainline-compat.md](docs/rkaiq-mainline-compat.md) for the GDB/ELF root-cause analysis and design boundaries.

## Known Limitations

- The userspace adapter (`aiq-mainline-compat.c`) targets the single tested `OV13850 → CSI → CIF/bridge → RKISP v30` topology and RKAIQ 5.0x4.1 ABI.
- Reusing a single RKAIQ daemon context across repeated `STREAMOFF`/`STREAMON` cycles can time out on subsequent captures; `ov13850-capture` and `ov13850-preview-start` restart `rkaiq_3A.service` cleanly before starting a new stream.
- `CMK-CT0116/default` is used as a compatible IQ profile preset; factory OTP and full colorimetric calibration were not performed.
