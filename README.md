# QcomIris

> [!CAUTION]
> **分发声明：请勿将本项目及其发布文件发布或转载至酷安，严禁使用任何中国的网盘进行分发。**

Qualcomm SM8550 Iris VPU Gen2 hardware video decode/encode kernel driver (`H.264`, `HEVC`, `VP9`, `AV1`, v2.3.0) and Media Foundation Transform (`WinQcomIrisMft.dll`, ARM64X + x86) for Windows 11 ARM64 on Xiaomi Pad 6S Pro (`sheng`).

## Highlights

- **Iris VPU Gen2 Kernel Driver** (`src/`, `include/`, `kits/ArmSmmu4K/`):
  - HFI Gen2 command/buffer protocol, 4 KiB ARM SMMU IOVA mapping (`ArmSmmu4K`), up to 24 output buffers, and Gen2 rate-control
  - Hardware decode across 7 D3D11VA profiles (`H.264`, `HEVC` 8-bit & 10-bit `P010`, `VP9`, `AV1`) and 10-bit `P010` HEVC Main10 hardware encode
- **Media Foundation & D3D11VA Interop**:
  - `MF_SA_D3D11_AWARE` MFT (`WinQcomIrisMft.dll`) pairing with [`SharkyWoA/Adreno740-D3D11-DXVK`](https://github.com/SharkyWoA/Adreno740-D3D11-DXVK) for zero-copy hardware playback and encoding

Part of [`SharkyWoA/SharkyWoA-sheng`](https://github.com/SharkyWoA/SharkyWoA-sheng).

## License

This project is free software: you can redistribute it and/or modify it under the terms of the **GNU Affero General Public License** as published by the Free Software Foundation, either **version 3** of the License, or (at your option) any later version (`AGPL-3.0-or-later`).

This program is distributed in the hope that it will be useful, but **WITHOUT ANY WARRANTY**; without even the implied warranty of **MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE**. See the [LICENSE](LICENSE) file for the full GNU Affero General Public License v3.0 text.
