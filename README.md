# QcomIris

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Qualcomm SM7675 Iris v3 hardware video decode and encode driver for Windows 11 ARM64 on Xiaomi Pad 7 (`uke`). This branch tracks [SharkyWoA/QcomIris](https://github.com/SharkyWoA/QcomIris) and keeps the platform-specific power, SMMU and firmware paths for `vpu30_2v`.

## Pad 7 package

* `kmd/QcomIris.inf` installs version 2.6.1.11 for `ACPI\QCOM0733` and `ACPI\UKEV0001`. Extract the stock firmware separately to `%SystemRoot%\System32\drivers\WinUkeFw\fw_video\vpu30_2v.mbn`. It is not part of the driver catalog.
* `IOCTL_IRIS_GET_INFO` exposes the hardware codec mask. Expect `0x7` for H.264, HEVC and VP9 decode. H.264 and HEVC encode are available. This firmware rejects AV1 sessions with `-95`.
* The first two power records in `%PUBLIC%\winuke_iris.log` describe the latest D3 and D0 pair for this device start. Match their `cycle` values. The writer preserves these records when codec history rolls over. A failed D0 translation sync leaves initialization pending. Check `init_rc` before use.
* Compile both the ARM64X and x86 Media Foundation transforms with `QCOM_IRIS_NO_AV1`. Register each installed DLL using the matching System32 or SysWOW64 copy of regsvr32. The [D3D11VA bridge](https://github.com/Allenwdk/Adreno740-D3D11-DXVK) checks the same runtime mask before advertising profiles or creating a session.
* Build with [build_uke_vpu_pack.py](https://github.com/Allenwdk/SharkyWoA-uke/blob/main/scripts/build_uke_vpu_pack.py). After installation, run `iris_verify.exe` elevated. It registers the native MFT, checks its decoder and encoder CLSIDs, compares a decoded 128×128 NV12 frame against its reference hash, probes the other codec sessions and submits an H.264 and HEVC encode. Both `IRIS_HARDWARE=PASS` and `IRIS_MFT=PASS` are required. Repeat after S4 and check `winuke_iris.log` for successful D0 SMMU restoration.
* For a full NV12 comparison, run `iris_readback.exe` from the generated `tools` directory. The packer uses FFmpeg with libx264, libx265 and libvpx-vp9 to encode three keyframes and decode the matching software references. The test compares all 24,576 bytes per frame and reports `IRIS_READBACK=PASS` only if all three hardware outputs match. Keep the sample and reference files together.


## Modern Standby

The WDM driver registers one PoFx v3 component. An open or IOCTL activates it before hardware access. The last operation leaves one activation with the PM worker for 1.5 seconds. Closing the last handle shortens that delay to zero. An unused open handle cannot keep the VPU in D0.

* For runtime idle, a paused session can retain its HFI queues and buffers after firmware confirms power collapse. The next command resumes it after Windows returns the device to D0 and the SMMU translation sync succeeds. With no live sessions the worker unloads firmware before dropping the activation.
* If firmware refuses collapse, retries follow after 3, 6 and 12 seconds. A new command resets the budget. Exhaustion fails the stalled sessions and attempts full shutdown. A failed shutdown keeps the activation until recovery, new work or a forced transition.
* Directed power-down and system sleep prevent new work, drain admitted operations, and invalidate codec sessions. New opens and IOCTLs return `STATUS_DEVICE_NOT_READY` during the transition. Close invalidated sessions and create new ones after wake. A normal runtime wake cannot override directed idle.
* MVS0, MVS0C, AXI0, PLL0 and the four arbiter votes are the switchable resources. The five critical AHB, XO and sleep enables stay set. The driver rechecks the GCC parents before accessing VIDEO_CC after D3.

On a Pad 7, check the Windows device power trace for `ACPI\QCOM0733` after idle with an open handle and after the last close. Pause a decode and an encode across runtime idle, then resume each. Exercise directed idle and S4 separately, repeat the package checks with fresh sessions and verify the D3/D0 log pair. Use SleepStudy to check DRIPS residency and identify any remaining blockers.

## License

This project is free software: you can redistribute it and/or modify it under the terms of the **GNU Affero General Public License** as published by the Free Software Foundation, either **version 3** of the License, or (at your option) any later version (`AGPL-3.0-or-later`).

This program is distributed in the hope that it will be useful, but **WITHOUT ANY WARRANTY**; without even the implied warranty of **MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE**. See the [LICENSE](LICENSE) file for the full GNU Affero General Public License v3.0 text.
