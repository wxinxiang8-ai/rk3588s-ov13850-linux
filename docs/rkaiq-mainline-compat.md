# RKAIQ 5.0 Mainline Media Topology Adapter Notes

## Root Cause Analysis (GDB & ELF Disassembly)

On mainline Linux 6.18 with `rockchip-cif` + `rkisp0`, running the vendor `rkaiq_3A_server` (RKAIQ 5.0x4.1, ISP HW 30) directly crashes with `SIGSEGV` inside `rk_aiq_uapi_sysctl_init+1872` after receiving `FakeCamera0`:

1. Disassembly of `rkaiq_3A_server` and `librkaiq.so` showed that the server queries `getBindedSnsEntNmByVd(mainpath)`, which enumerates media devices to discover the sensor bound to `rkisp_mainpath`.
2. Vendor `librkaiq.so` expects vendor CIF media model names rather than mainline `rockchip-cif`, and requires vendor sensor entity naming (`m00_b_<sensor>`).
3. In this mainline architecture, the physical `ov13850` subdev resides in the `rockchip-cif` media graph, while the `rkisp0` media graph exposes the internal `rkcif-isp0-0` bridge entity. Consequently, `librkaiq.so` fails to resolve the real sensor and falls back to `FakeCamera0`, triggering a null-object dereference during initialization.
4. Additionally, the stock `rkaiq_3A.service` used `Type=forking` with a background shell pipeline to `logger`, preventing `systemd` from properly tracking and restarting the daemon.

## Process-Local Compatibility Layer (`aiq-mainline-compat.c`)

To preserve a clean kernel media graph without intrusive vendor hacks:

- **Strict topology discovery (`__attribute__((constructor))`)**: Scans `/dev/media0..15` and activates only when the exact single `ov13850 → dw-mipi-csi2rx → rkcif-mipi0` and `rkcif-isp0-0 → rkisp-isp-subdev` enabled links exist.
- **`MEDIA_IOC_ENUM_ENTITIES` projection (`LD_PRELOAD` on `ioctl`)**: Only inside the RKAIQ process on the `rkisp0` media fd, projects the `rkcif-isp0-0` bridge entity as `MEDIA_ENT_T_V4L2_SUBDEV_SENSOR` with the physical `ov13850` `dev_t` (`major:minor`) and `m00_b_` prefix.
- **`RKMODULE_GET_MODULE_INFO` shim**: On `ENOTTY` from the mainline sensor subdev, returns minimal `rkmodule_base_inf` (`ov13850` / `CMK-CT0116` / `default`) to match the installed IQ profile without fabricating OTP data.
- **`VIDIOC_SUBDEV_G_FRAME_INTERVAL` fallback**: Computes the exact reduced fraction from active `VIDIOC_SUBDEV_G_FMT` dimensions plus `V4L2_CID_PIXEL_RATE`, `V4L2_CID_HBLANK`, and `V4L2_CID_VBLANK`.
- **Same-source topology checker**: Compiling with `-DAIQ_TOPOLOGY_PROBE` produces `rkaiq-topology-check`, used by startup scripts to dynamically resolve `/dev/mediaX` paths instead of hardcoding node numbers.

## Timing & 30 fps Verification

With `/etc/iqfiles/ov13850_CMK-CT0116_default.json` set to `AecFrameRateMode = { "isFpsFix": 1, "FpsValue": 30 }`:

- Active sensor controls read back: `pixel_rate=120000000`, `horizontal_blanking=288`, `vertical_blanking=99`, `exposure=1500`, `analogue_gain=134`.
- Line time: `(2112 + 288) / 120,000,000 = 20 μs`.
- Frame length: `1568 + 99 = 1667` lines → frame period `33.34 ms` → theoretical `29.994 fps`.
- Continuous `ov13850-preview.service` capture logs confirmed steady **`29.99 fps`** on `2112×1568` `NV12` output.
