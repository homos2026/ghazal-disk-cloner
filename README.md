# GHAZAL AUTO Disk Cloner Pro v1.0

Fast, dependency-free native C++20 disk imaging, cloning, and Dual-Boot (`Legacy MBR` + `UEFI GPT`) Rescue USB builder for **Windows 7 SP1 – Windows 11** and **WinPE**.

## Features
- **High-Speed `.gzimg` Disk Imaging:** Multi-threaded `Zstandard` compression (`None`, `Fast L1`, `Balanced L3`, `Max L9`), allocated-cluster smart copy (`FSCTL_GET_VOLUME_BITMAP`), optional `AES-256-GCM` encryption (`Windows CNG`), `CRC32` + `SHA-256` verification.
- **Live Windows VSS Snapshots:** Hot backup & cloning of running `Windows 7 / 8 / 10 / 11` OS drives without rebooting, with automatic fallback in `WinPE`.
- **Legacy MBR & UEFI GPT Auto-Fix:** Rebuilds partition geometry cleanly (`Auto-Resize` larger or smaller SSDs), extends `NTFS`, and runs `bcdboot` / `bootsect` for both `BIOS` and `UEFI`.
- **Dual-Boot Rescue USB Builder:** Formats USB drives with `2 GB FAT32 Boot (Legacy + UEFI)` + `NTFS Data` (>4 GB `.gzimg` support) and injects `GhazalAuto_Cloner.exe` into `boot.wim` via `DISM`.
- **VHD / VHDX Migration Tab (`Acronis` / `Macrium` Bridge):** Mounts `.vhd` or `.vhdx` virtual disks read-only via Windows `virtdisk.dll` and converts them to `.gzimg` or clones directly onto physical SSDs with automatic Legacy/UEFI boot repair.
- **CLI & GUI Modes:** Full Dark Pro Win32 UI or automated `--cli` flags (`--list`, `--backup`, `--verify`, `--restore`, `--clone`, `--make-usb`, `--vhd-to-gzimg`, `--vhd-to-disk`).
