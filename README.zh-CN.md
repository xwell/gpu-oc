# gpu-oc

[English](README.md) · 简体中文

用于 Windows x64 和 Linux x86-64 的 NVIDIA GPU 超频与监控命令行工具。支持单卡及多卡独立设置核心和显存的频率偏移、锁频、功耗上限、固定或目标温度风扇转速，以及查看显卡实时状态，也支持在兼容的显卡上锁定 405 MHz 显存并保留高核心频率。工具动态加载 NVIDIA 驱动自带的 NVML 库，无需安装 .NET 或 CUDA Toolkit。

## 使用

从仓库的 **Releases** 下载对应平台的压缩包并解压。Linux 发行包在 Ubuntu 22.04 x86-64 上构建。写入设置需要 Windows 管理员或 Linux root 权限。通过 WSL2 运行计算任务时，可以从 Windows 宿主机设置同一张物理显卡。

以下数值来自 RTX 3080 的使用示例，请根据自己的显卡选择参数。在 Windows 管理员 PowerShell 中，先用 `--dry-run` 查看计划：

```powershell
.\gpu-oc.exe --gpu-id 0 --core-clock-offset 150 --core-clock-lock 1800 --mem-clock-lock 405 --power-limit 260 --fan-speed t:60[25-75] --dry-run
```

去掉 `--dry-run` 应用设置。Linux 示例：

```sh
# 单卡或多卡逗号分隔超频
sudo ./gpu-oc --gpu-id 0,1 --core-clock-offset 150,150 --core-clock-lock 1410,1410 --mem-clock-offset 500,-100 --mem-clock-lock 5001,405 --power-limit 220,260 --fan-speed 60,t:60[25-75]

# 不指定 --gpu-id：单元素应用到所有显卡；n 个元素依次应用到 GPU 0..n-1
sudo ./gpu-oc --core-clock-offset 150 --power-limit 230

# 显示显卡信息（单次或配合 -l 定时刷新）
./gpu-oc --gpu-info
./gpu-oc --gpu-info -l 2

# 检查频率与恢复默认
./gpu-oc --gpu-id 0 --check-memory-clock 405
sudo ./gpu-oc --oc-reset
```

| 参数 | 作用 |
| --- | --- |
| `--gpu-id INDEX[,INDEX...]` | NVML 显卡索引，支持英文逗号分隔多张显卡。不指定时：单值应用到所有显卡，`n` 个值依次应用到 `GPU 0..n-1`。指定时，各超频参数可传 `1` 个值（广播应用）或与 `--gpu-id` 数量一致的 `N` 个值；任意参数可用 `x`/`X` 或空位（如 `5001,x`、`,150`）按位跳过单卡 |
| `--core-clock-offset MHz,...`、`--mem-clock-offset MHz,...` | 设置有符号频率偏移，多卡以英文逗号分隔 |
| `--core-clock-lock MHz,...`、`--mem-clock-lock MHz,...` | 指定核心或显存的绝对目标频率，多卡以英文逗号分隔 |
| `--power-limit W,...` | 设置功耗上限，单位为瓦，多卡以英文逗号分隔 |
| `--fan-speed SPEC,...` | 设置风扇转速：固定百分比 `0..100`（如 `50`）、`auto`，或目标温度 `t:TEMP[MIN-MAX]`（如 `t:60[25-75]` 表示核心 60℃ 目标，转速范围 25%–75%，通过后台控制器自动调节） |
| `--gpu-info` | 列出显卡信息：ID、名称、空闲显存（GB）、总显存（GB）、核心频率（含偏移标注）、显存频率（含偏移标注）、风扇转速、功耗、温度（热点/核心/显存） |
| `-l [SECONDS]` | 与 `--gpu-info` 组合定时刷新（类似 `nvidia-smi -l`），省略秒数时默认 5 秒 |
| `--dry-run` | 读取驱动能力并预览设置或恢复操作 |
| `--check-memory-clock MHz[,MHz...]` | 独立的只读命令，检查实时显存频率，同时打印实时核心频率 |
| `--oc-reset` | 停止后台温控风扇进程、恢复自动风扇、解除锁频、恢复本工具保存的显存档位、将受管理的偏移归零，并恢复驱动默认功耗上限 |

退出码 0 表示命令成功，1 表示参数、驱动或恢复错误，2 表示采样期间没有观察到请求的频率。部分设置成功后遇到错误，先查看输出，需要恢复时执行 `--oc-reset`。

### 405 MHz 与恢复记录

405 MHz 模式会检查驱动的性能档位，核对频率布局，并在需要时改写支持高核心频率的档位。该路径依赖 NVIDIA 驱动的内部接口，兼容性取决于显卡和驱动版本。在 Windows 和原生 Linux 上均有用户真机测试。验证 405 MHz 时应在有计算负载的情况下同时查看核心频率，空闲显卡也可能显示 405 MHz。

改写前，工具按 GPU UUID 保存原值，Windows 路径为 `%ProgramData%\GpuOc`，Linux 路径为 `/var/lib/GpuOc`。恢复完成前请保留对应的 `.state` 文件。

## 从源码构建

- **Windows**：安装带 x64 C/C++ 工具的 Visual Studio 2022 或 Build Tools，在仓库根目录运行 `cmd /c scripts\build-windows.cmd`。
- **Linux x86-64**：安装 GCC 或兼容的 C11 编译器，运行 `sh scripts/build-linux.sh`。

生成文件位于 `build/`，运行 `--help` 可以在没有 NVIDIA GPU 的机器上检查命令行入口。

## 发布

分支推送、Pull Request 和手动触发会构建两个平台并检查命令行入口。将版本标签推送到 GitHub 后，工作流会在两个构建都成功时创建 Release，附上 Windows ZIP、Linux tar.gz 和 `SHA256SUMS.txt`。例如：

```sh
git tag v1.0.0
git push origin v1.0.0
```

带连字符的版本标签（例如 `v1.0.0-rc.1`）会标记为预发布。仓库需启用 GitHub Actions，并允许发布作业使用 `contents: write`。Linux 下可把校验文件与下载的压缩包放在同一目录，运行 `sha256sum --ignore-missing -c SHA256SUMS.txt`。

采用 [MIT 许可证](LICENSE)。
