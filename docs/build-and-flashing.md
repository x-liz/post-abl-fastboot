# 构建、校验、目录结构与刷入指南

[返回 README](../README.md)

本文档提供仓库目录说明、WSL2 Ubuntu 22.04 编译与自动化校验步骤，以及将构建产物刷入设备的具体方式。

## 1. 目录结构

```text
.
├── .github/workflows/
│   └── build.yml         # GitHub Actions Ubuntu 24.04 + LLVM-14 自动构建与 Draft Release 工作流
├── config/devices/
│   └── <soc>/<device>.json       # 声明式设备构建、OEM 能力与自动化校验配置
├── docs/                 # 分类技术文档
├── src_overlay/          # 覆盖至 mu_aloha_platforms 的平台配置、源码修改、补丁与设备 DXE
│   ├── Platforms/
│   │   ├── AndromedaPkg/ # FB 3x 字体、SimpleFbDxe D-Cache flush、BDS 直通 LinuxLoade
│   │   ├── PakalaPkg/    # SM8750 平台包与 Device/<vendor>-<model>/ 设备目录
│   │   └── QcomModulePkg/# Core（LinuxLoader / Fastboot UI / TrailingBoot）与 OemPlatformLib
│   ├── Silicon/QC/Sm8750/
│   ├── build_cfg/        # 上游 PostBuild.py 使用的 SoC 打包参数
│   └── patches/          # 自动导出的 QcomModulePkg git diff 补丁
├── scripts/
│   ├── setup_wsl_env.sh          # 初始化并校验锁定上游提交、NuGet 与 Python 3.11 依赖
│   ├── requirements.lock.txt     # 锁定的 Python 3.11 依赖版本清单
│   ├── device_config.py          # 解析并导出 config/devices/<soc>/<device>.json 配置
│   ├── build.sh                  # 统一多硅片/多机型构建入口（同步 src_overlay、BootShim、镜像打包、模块与 update.json）
│   ├── build_pakala.sh           # 向后兼容包装脚本（调用 build.sh，支持 BUILD_RM10=1）
│   ├── generate_update_json.py   # 读取 VERSION、提交计数与镜像 SHA-256 生成 update.json
│   ├── package_release.py        # 按设备配置整理 dist 发布目录并打包 _intermediates.zip
│   ├── gpt_tool.py               # LUN4 GPT4 解析、CRC32 校验修复、差异比对与统一三洞修补工具
│   ├── no_avb_preinit.c          # 独立 AArch64 预初始化助手（用于 NO_AVB 场景二阶段 fstab 绑定）
│   ├── verify_rebuilt_images.py  # 按设备配置驱动的多维度校验脚本（Core + OEM 能力矩阵 + 硬件补丁）
│   ├── verify_oem_rot.py         # 在线/离线校验 OEM RoT、FRS devinfo 状态与 KMKD 密钥链
│   ├── extract_logfs.py          # 从导出的 logfs 镜像提取启动与内核崩溃日志
│   ├── unpack_and_extract.py     # 参考/固件解包与 DXE 提取工具
│   └── sahara_900e_dump.py       # 900E Sahara 内存转储脚本
└── README.md
```

## 2. 构建与校验（WSL2 Ubuntu 22.04）

完整 EDK2 源码树与编译中间产物保留在 WSL2 ext4 工作区，构建脚本会自动同步 `src_overlay/` 并按 AOSP 风格的产品/目标层级回写至 `output/`：

```text
output/
├── target/
│   ├── common/
│   │   └── pabl_ota_bridge.zip
│   └── product/
│       └── <soc>/<device>/<variant>/        # 默认 sm8750/lenovo-tb522/nosb_debug/
│           ├── images/
│           │   └── uefi_tb522_nosb_v4.img
│           ├── intermediates/
│           │   ├── SM8750_EFI_TB522_NOSB.fd
│           │   ├── tb522_sm8750_mojito.dtb
│           │   └── verification_report.json
│           └── update.json
└── dist/
    └── <soc>/<device>/                      # 执行 package_release.py 后生成的精简发布包
```

可通过 `scripts/build.sh --device <soc>/<device>` 指定 `config/devices/<soc>/<device>.json` 中的任意设备配置（兼容包装脚本 `scripts/build_pakala.sh` 以及 `BUILD_SOC`、`TARGET_DEVICE`、`BUILD_TARGET`、`BUILD_FLAVOR`、`BUILD_VARIANT`、`BUILD_MODULE`、`GENERATE_UPDATE_JSON`、`BUILD_RM10` 等原有环境变量）：

```bash
# 1. 首次初始化 WSL2 构建环境（克隆 mu_aloha_platforms、安装 Python 3.11 依赖与 nuget）
bash scripts/setup_wsl_env.sh

# 2. 查看已配置的设备清单
bash scripts/build.sh --list-devices

# 3. 全量干净构建指定设备（默认 sm8750/lenovo-tb522）
bash scripts/build.sh --device sm8750/lenovo-tb522 --clean
# 或继续使用兼容包装脚本：
bash scripts/build_pakala.sh

# 日常增量开发编译可使用（切换同包下的不同设备时会自动清理 Build/<Pkg> 缓存）：
bash scripts/build.sh --device sm8750/lenovo-tb522 --incremental

# 4. 校验生成的镜像、OEM 能力边界与硬件补丁（需确认输出 ALL VERIFICATION CHECKS PASSED.）
python3 scripts/verify_rebuilt_images.py
python3 scripts/verify_rebuilt_images.py --device-spec sm8750/nubia-rm10
python3 scripts/verify_rebuilt_images.py --all-built

# 5. 可选：按设备配置归档产物到 output/dist/<soc>/<device>/
python3 scripts/package_release.py --device-spec sm8750/lenovo-tb522 --generate-update-json
```

在 Windows 侧亦可直接调用 WSL2 触发构建、校验与打包：

```powershell
wsl -d Ubuntu-22.04 -e bash /mnt/f/AgentTempWorkzone/self_compiled_edkii_bootloader/scripts/build.sh --device sm8750/lenovo-tb522 --clean
python scripts/verify_rebuilt_images.py --all-built
python scripts/package_release.py --device-spec sm8750/lenovo-tb522 --generate-update-json
```

## 3. 刷入与测试

> [!IMPORTANT]
> 操作前必须先备份原厂 `boot` 分区与 LUN4 `gpt_main4` 分区表。如有可能，进行全分区备份。
>
> 本设备原厂 Bootloader 不支持 `fastboot boot` 临时引导命令，且在常规 Fastboot 模式下屏蔽了 `fastboot flash` 写入。因此必须通过 `fastbootd` 或 EDL 刷入 `output/target/product/sm8750/lenovo-tb522/nosb_debug/images/uefi_tb522_nosb_v4.img`（Release 资产中为 `PABL-FB_TB522_<YYYYMMDD>.img`）。
>
> 若已启用尾随内核共存布局并希望在不覆盖内核的情况下更新 Post-ABL Fastboot，请使用 `fastboot flash pabl_fb`；在 PABL-FB 内 `fastboot flash boot` 与 `fastboot erase boot` 会自动保护前段固件并重定向至尾随内核区，如需整分区覆盖或恢复完整原厂镜像，请使用 `fastboot flash raw_boot`。
>
> 在相同系统版本与安全补丁级别的槽位上，原厂 Android 与当前版 PABL-FB 之间的双向切换与回退均已支持保留 `/data` 用户数据（还原原厂 LUN4 GPT 时请确认活动槽位与目标系统一致；改动引导分区前仍建议提前备份个人数据）。

> [!CAUTION]
> **在 EDL（9008）模式下操作时，务必确认只写入当前活动槽位的 `boot_a` 或 `boot_b` 分区；误刷或误擦除 XBL、ABL、GPT 等关键引导分区，或在未备份的情况下破坏设备唯一出厂分区，可能导致设备永久变砖或不可逆损坏。**

### 方式一：通过 fastbootd 刷入

```powershell
adb reboot fastboot
fastboot flash boot output/target/product/sm8750/lenovo-tb522/nosb_debug/images/uefi_tb522_nosb_v4.img
```

### 方式二：通过 EDL（9008）刷入

进入高通 9008 下载模式后，使用联想官方支持的 EDL 刷机工具将 `output/target/product/sm8750/lenovo-tb522/nosb_debug/images/uefi_tb522_nosb_v4.img` 写入当前活动槽位的 `boot_a` 或 `boot_b` 分区即可。

### 方式三：在本 Fastboot 内直接更新

若设备当前已经运行本项目的 Post-ABL Fastboot 界面，且槽位尾随区已刷入 Android/Linux 内核（`kernel_boot`），请使用 `pabl_fb` 仅就地更新前段固件并保留尾随内核：

```powershell
fastboot flash pabl_fb output/target/product/sm8750/lenovo-tb522/nosb_debug/images/uefi_tb522_nosb_v4.img
```

如需覆盖整个 `boot` 分区（例如彻底还原原厂完整 `boot.img` 或覆盖未安装 PABL-FB 的槽位）：

```powershell
fastboot flash raw_boot <stock_boot.img>
```

## 4. LUN4 GPT4 解析、修复与统一三洞生成（`gpt_tool.py`）

仓库与 Release 均随附零外部依赖的 `gpt_tool.py`（位于 `scripts/gpt_tool.py`），用于校验、比对、修复损坏的 Header/Array CRC32，并基于用户从本机导出的原厂 `gpt_main4.bin` 现场生成适配自身硬件 LBA 布局的统一三洞 GPT4（移除 `vbmeta_a`、`pvmfw_a`、`pvmfw_b`，保留 `vbmeta_b`）；同时也支持直接解析未展开 `last_parti` 的产线原厂 `gpt_main4.bin` 模板：

- 通过 `--fastboot-both` 可直接生成小米/高通原厂 Fastboot（`fastboot flash partition:4`）原生接受的 45,056 字节紧缩版 `Fastboot_GPT_both4_<A|B>.bin`（消除中段全零空洞，避免原厂 `abl.elf` `PatchGpt` 提前截断破坏 `qupfw_a`，并由 Fastboot 在不擦除 LUN 数据的前提下自动展开 `last_parti`）。
- 通过 `--patch-xml` 可传入高通 `patch4.xml` 或回读 `rawprogram4.xml`（若 XML 含具体数值则自动检测并填充 LUN4 总扇区数；若为带 `NUM_DISK_SECTORS` 符号占位符的产线 `patch4.xml` 且输入尚未展开，工具会自动校验偏移与 CRC 规则兼容性，并一并生成配套 `Both_GPT_backup4_*.bin`、仅含主备表写入项的 `rawprogram4_gpt_<A|B>.xml` 以及仅含 `DISK` 修补项的 `patch4_disk.xml` 供 9008 使用）。

```powershell
# 查看分区表概览、CRC 状态、当前活动槽位与关键分区 LBA（支持 main、backup 与 45056B gpt_both）
python scripts/gpt_tool.py inspect stock_gpt_main4.bin

# 校验签名、双端 CRC32、LBA 边界、无重叠以及 A/B TypeGUID 一致性
python scripts/gpt_tool.py verify stock_gpt_main4.bin

# 推荐（Xiaomi/Qualcomm 原厂 Fastboot 免 9008 刷写）：生成 45056B 紧缩双端 gpt_both4（按当前活动槽刷入对应 A 或 B）
python scripts/gpt_tool.py patch gpt_main4_original.bin --both --fastboot-both --out-dir patched_gpt
fastboot flash partition:4 patched_gpt/Fastboot_GPT_both4_B.bin

# 9008/EDL 刷写：传入符号版 patch4.xml 时自动生成成对 main/backup 分区表、rawprogram4_gpt_*.xml 与 patch4_disk.xml
python scripts/gpt_tool.py patch gpt_main4_original.bin --both --patch-xml patch4.xml --out-dir patched_gpt

# 若输入为真机已展开的 gpt_main4.bin（或附带 --disk-sectors / 回读 rawprogram4.xml），生成可直接单刷的 main/backup
python scripts/gpt_tool.py patch stock_gpt_main4.bin --both --with-backup --out-dir patched_gpt

# 仅修复手改分区表后的 CRC32（若为未展开 last_parti 的产线模板可附加 --disk-sectors）
python scripts/gpt_tool.py patch broken_gpt_main4.bin --mode fix-crc -o fixed_gpt_main4.bin
```

> [!CAUTION]
> **刷入通过 `gpt_tool.py` 或模板生成的 GPT 前，务必先使用 `verify` 确认无重叠或越界错误并完整备份原厂 GPT；严禁将未展开 `last_parti` 的产线 `gpt_main4` 脱离配套 `gpt_backup4` 与 `patch4_disk.xml` 单独强刷进 9008，也严禁在 EDL 模式下刷入与当前 UFS Boot LUN（Slot A 对应 LUN 1 / `xbl_a`，Slot B 对应 LUN 2 / `xbl_b`）不匹配的槽位分区表，否则会导致设备无法启动或需要完整 9008 线刷救援甚至造成不可逆损坏。**

## 5. GitHub Actions 自动构建与 Draft Release

工作流会缓存固定版本的上游 Git 对象、必需子模块与已编译 BaseTools、Python 虚拟环境、NuGet/pip 下载，以及内容寻址的 `ccache` 编译结果。每次构建仍使用 `--clean` 清空目标 `Build/`，避免复用陈旧目标文件；`ccache` 命中时直接复用未改动源码的编译对象，未命中时正常调用 LLVM-14。`ccache` 缓存键按设备与提交隔离，并通过前缀回退读取该设备最近一次提交的编译缓存，因此首次冷构建仍需完整编译，后续同机型小改动构建会明显缩短。

仓库在 `.github/workflows/build.yml` 提供了基于 `ubuntu-24.04` 的多设备自动构建与模块打包工作流：

- 工具链与版本锁定：显式安装 Ubuntu 24.04 官方源中的 LLVM-14（`clang-14`、`lld-14`、`llvm-14`）、Python 3.11，以及 `gen_pabl_i18n.py` 生成中文菜单点阵字库所需的 `fonts-droid-fallback` 和 `libfreetype6`；并通过 `setup_wsl_env.sh` 与 `build.sh` 锁定 `mu_aloha_platforms` 提交、`clo_abl_edk2` 标签与提交、NuGet CLI 版本及 SHA-256，以及 `scripts/requirements.lock.txt` 中的全部 Python 依赖。
- 触发与多设备矩阵：通过 `workflow_dispatch` 手动触发，支持 `devices`（逗号分隔 `<soc>/<device>`）、`include_all_devices`（是否包含非发布验证档案如 `sm8750/nubia-rm10`）、`create_draft_release`、自定义 `tag_name` 与 `sync_update_json`（默认开启，发布 Draft Release 后自动把生成的 `update.json` 推回 `main` 分支）。默认空 `devices` 时，`prepare` 任务会从 `config/devices/` 自动解析所有启用 `release.generate_update_json=true` 的机型进入并行矩阵，逐台执行 `scripts/build.sh --device <soc>/<device> --clean` 与 `scripts/verify_rebuilt_images.py --device-spec <soc>/<device>`，并按 `output/target/product/<soc>/<device>/<variant>/` 与 `output/dist/<soc>/<device>/` 分层归档。
- Android OTA Bridge 模块构建：并行的 `build-module` 任务固定使用 Android NDK r29（修订号 `29.0.14206865`，优先复用运行器预装的同版本目录，否则经 `actions/cache` 缓存并校验官方压缩包 SHA-256 解压），通过 `NDK_BIN` 与 `EXPECTED_NDK_REVISION` 约束执行 `android_ota/build_module.sh`，编译 `pabl_ue_shim`、`libpabl_ue_hook.so` 与 `pabld`，运行宿主单元测试与 WebUI 双语键校验，校验 ELF BTI/PAC 与关键符号，并将 `pabl_ota_bridge.zip` 同步放置于 `output/target/common/pabl_ota_bridge.zip` 上传。
- 自动 Tag、Draft Release 与 `update.json` 回写：开启发布选项时，在 `prepare`、多设备 `build` 矩阵与 `build-module` 全部通过后，`draft-release` 会基于作业级 `permissions: contents: write` 创建带注释 Git Tag（默认格式 `vYYYY.MM.DD-<short_sha>`，或使用输入的 `tag_name`），汇总所有机型的 `PABL-FB_<TAG>_<yyyyMMdd>.img`、`PABL-FB_<TAG>_<yyyyMMdd>_intermediates.zip`、`pabl_ota_bridge.zip`、随附 `gpt_tool.py`，并调用 `scripts/generate_update_json.py --device-entry ...` 生成带各机型真实 SHA-256 与 `devices` 映射的多设备 `update.json`（schemaVersion 2）及统一 `SHA256SUMS.txt`；若工作流在 `main` 分支触发且启用 `sync_update_json`，创建 Draft Release 后会自动仅提交并推送 `update.json` 至 `main`（带 `[skip ci]`，需确保仓库 Settings -> Actions -> General 中允许工作流创建 Tag、Release 并写入分支，且 `main` 分支保护未拦截 `github-actions[bot]`）。
