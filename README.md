# gpu-oc

English · [简体中文](README.zh-CN.md)

A command-line tool for tuning NVIDIA GPUs on Windows x64 and Linux x86-64. Set core and memory clock offsets, lock each clock to a target frequency, and set the power limit. On supported GPUs, you can lock memory to **405 MHz** while keeping the core at a higher frequency under load.

The tool loads NVML from the installed NVIDIA driver. It runs without the CUDA Toolkit or a .NET runtime.

## Usage

Download and extract the archive for your platform from [GitHub Releases](https://github.com/xwell/gpu-oc/releases). Applying or resetting settings requires an elevated PowerShell on Windows or root privileges on Linux. For a workload running in WSL2, you can apply settings to the same GPU from the Windows host.

The following RTX 3080 example sets a +150 MHz core offset, locks the core to 1800 MHz and memory to 405 MHz, and sets a 260 W power limit. Choose values appropriate for your GPU. Preview the settings first, then remove `--dry-run` to apply them.

```powershell
.\gpu-oc.exe --gpu 0 --core-clock-offset 150 --core-clock-lock 1800 --mem-clock-lock 405 --power-limit 260 --dry-run
```

On Linux, run these commands to apply the settings, check the clocks under load, and restore defaults when finished.

```sh
sudo ./gpu-oc --gpu 0 --core-clock-offset 150 --core-clock-lock 1800 --mem-clock-lock 405 --power-limit 260
./gpu-oc --gpu 0 --check-memory-clock 405
sudo ./gpu-oc --gpu 0 --oc-reset
```

| Option | Description |
| --- | --- |
| `--gpu INDEX` | Select a GPU by NVML index. Defaults to 0. Use `nvidia-smi -L` to list GPUs. |
| `--core-clock-offset MHz`, `--mem-clock-offset MHz` | Set a signed offset for the core or memory clock. |
| `--core-clock-lock MHz`, `--mem-clock-lock MHz` | Set an absolute target frequency for the core or memory clock. |
| `--power-limit W` | Set the board power limit in watts. |
| `--dry-run` | Preview a tuning or reset operation. |
| `--check-memory-clock MHz` | Check the live memory clock and print the core clock measured in the same sample. Use as a standalone, read-only command. |
| `--oc-reset` | Unlock both clocks, restore any saved memory performance-state entry, clear the offsets managed by the tool, and restore the driver's default power limit. |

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
