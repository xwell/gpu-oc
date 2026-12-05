# gpu-oc

English · [简体中文](README.zh-CN.md)

A command-line tool for tuning and monitoring NVIDIA GPUs on Windows x64 and Linux x86-64. Set core and memory clock offsets, lock each clock to a target frequency, set the power limit, configure fixed or target-temperature fan speed, and inspect live GPU telemetry. On supported GPUs, you can lock memory to **405 MHz** while keeping the core at a higher frequency under load.

The tool loads NVML from the installed NVIDIA driver. It runs without the CUDA Toolkit or a .NET runtime.

## Usage

Download and extract the archive for your platform from [GitHub Releases](https://github.com/xwell/gpu-oc/releases). Applying or resetting settings requires an elevated PowerShell on Windows or root privileges on Linux. For a workload running in WSL2, you can apply settings to the same GPU from the Windows host.

The following RTX 3080 example sets a +150 MHz core offset, locks the core to 1800 MHz and memory to 405 MHz, sets a 260 W power limit, and sets a target-temperature fan policy (`t:60[25-75]`). Choose values appropriate for your GPU. Preview the settings first, then remove `--dry-run` to apply them.

```powershell
.\gpu-oc.exe --gpu-id 0 --core-clock-offset 150 --core-clock-lock 1800 --mem-clock-lock 405 --power-limit 260 --fan-speed t:60[25-75] --dry-run
```

On Linux, run these commands to apply settings (including multi-GPU comma-separated lists), inspect GPU info, check clocks under load, and restore defaults when finished.

```sh
# Single or multi-GPU tuning (comma-separated)
sudo ./gpu-oc --gpu-id 0,1 --core-clock-offset 150,150 --core-clock-lock 1410,1410 --mem-clock-offset 500,-100 --mem-clock-lock 5001,405 --power-limit 220,260 --fan-speed 60,t:60[25-75]

# Omit --gpu-id: 1 value applies to all GPUs; n values apply to GPU 0..n-1
sudo ./gpu-oc --core-clock-offset 150 --power-limit 230

# Show GPU telemetry (once, or loop every N seconds with -l)
./gpu-oc --gpu-info
./gpu-oc --gpu-info -l 2

# Check clocks and reset defaults
./gpu-oc --gpu-id 0 --check-memory-clock 405
sudo ./gpu-oc --oc-reset
```

| Option | Description |
| --- | --- |
| `--gpu-id INDEX[,INDEX...]` | Select one or more GPUs by comma-separated NVML index. When omitted: a single parameter value applies to all GPUs, and `n` comma-separated values apply to GPU `0..n-1`. When specified, each tuning parameter may provide either `1` value (broadcast to all selected GPUs) or `N` values matching `--gpu-id`. Use `x`/`X` or an empty slot (e.g. `5001,x` or `,150`) to skip a parameter on a specific GPU. |
| `--core-clock-offset MHz,...`, `--mem-clock-offset MHz,...` | Set signed frequency offsets for core or memory clocks (comma-separated for multiple GPUs). |
| `--core-clock-lock MHz,...`, `--mem-clock-lock MHz,...` | Set absolute target frequencies for core or memory clocks (comma-separated for multiple GPUs). |
| `--power-limit W,...` | Set board power limits in watts (comma-separated for multiple GPUs). |
| `--fan-speed SPEC,...` | Set fan speed per GPU: fixed percentage `0..100` (e.g. `50`), `auto`, or target core temperature `t:TEMP[MIN-MAX]` (e.g. `t:60[25-75]` targets 60 °C core within 25%–75% fan speed via a background controller). |
| `--gpu-info` | Display a table of GPUs with `ID`, `Name`, `Free` (GB), `Total` (GB), `Core (MHz)` (with active offset), `Mem (MHz)` (with active offset), `Fan`, `Power`, and `Temps` (`hot`, `core`, `mem`). |
| `-l [SECONDS]` | Used with `--gpu-info` to refresh periodically until Ctrl+C (defaults to 5 seconds when `SECONDS` is omitted). |
| `--dry-run` | Preview a tuning or reset operation without modifying GPU state. |
| `--check-memory-clock MHz[,MHz...]` | Check live memory clock(s) and print the core clock measured in the same sample. Standalone, read-only command. |
| `--oc-reset` | Stop any background fan controller, restore default fan control, unlock both clocks, restore any saved memory performance-state entry, clear managed offsets, and restore default power limits. |

Exit code `0` indicates success. Code `1` indicates an argument, driver, or recovery error. Code `2` means the requested frequency was not observed during sampling. If a command fails after applying some settings, review its output and use `--oc-reset` to restore defaults.

### 405 MHz memory and recovery

An idle GPU can report 405 MHz memory while its core is also running at a low frequency. To verify a high-core, low-memory configuration, check **both** clock readings while a compute workload is running.

The 405 MHz path checks the driver's performance-state table and, when needed, adjusts the memory entry for a state that supports higher core clocks. It uses internal NVIDIA driver interfaces, so support depends on the GPU and driver version. Users have tested this mode on physical GPUs under Windows and native Linux.

Before changing the entry, gpu-oc saves its original values in a `.state` file identified by GPU UUID. Windows stores the file in `%ProgramData%\GpuOc` and Linux uses `/var/lib/GpuOc`. Keep the file until `--oc-reset` completes.

## Build from source

Run the build script from the repository root.

- **Windows x64** — Install Visual Studio 2022 or Build Tools with the x64 C/C++ toolchain. Run `cmd /c scripts\build-windows.cmd`.
- **Linux x86-64** — Install GCC or a compatible C11 compiler. Run `sh scripts/build-linux.sh`. Linux release binaries are built on Ubuntu 22.04.

The executable is written to `build/`. You can run it with `--help` on a machine without an NVIDIA GPU.

## Releases

GitHub Actions builds both platforms and checks the CLI on branch pushes, pull requests, and manual runs. To publish a release, push a version tag.

```sh
git tag v1.0.0
git push origin v1.0.0
```

After both builds pass, the release job publishes the Windows ZIP, Linux tar.gz, and `SHA256SUMS.txt`. Tags containing a hyphen, such as `v1.0.0-rc.1`, are marked as prereleases. The repository must have GitHub Actions enabled and allow the release job to use `contents: write`.

To verify a download on Linux, place the archive and checksum file in the same directory and run `sha256sum --ignore-missing -c SHA256SUMS.txt`.

## License

[MIT](LICENSE)
