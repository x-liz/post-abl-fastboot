# 小米（Xiaomi）设备适配速查

[返回 README](../../README.md) | [平台适配与底层补丁](../platform-adaptation.md) | [新设备适配完整指南](new-device-guide.md)

本文档汇总高通平台小米设备的 PABL-FB 适配要点，以及已建档机型 Xiaomi 15 Pro（`sm8750/xiaomi-haotian`）、Xiaomi 15（`sm8750/xiaomi-dada`）、Xiaomi 13（`sm8550/xiaomi-fuxi`）与 Xiaomi 12S（`sm8475/xiaomi-mayfly`）的硬件规格、内存窗口、Post-ABL DXE 兼容性补丁细节、OTA 映射与验证清单。

## 已建档机型

- `sm8750/xiaomi-haotian`（Xiaomi 15 Pro / `haotian` / 内部代号 `O2`，SM8750 / `PakalaPkg`）：基于 HyperOS `OS3.0.3.0.WOBCNXM`（Android 16）提取固件构建并在 HyperOS 4（`OS4.0.5.0.XOBCN`）真机上完成实测验证。已通过 PABL-FB 启动、NO_AVB 内核引导（集成 `OemPlatformLibXiaomi` 厂商扩展）、FBE 用户数据解密，以及在保留用户数据的前提下自由切换有 PABL 与无 PABL 状态。具备 `1440x3200` LTPO CMD 模式屏幕适配、`HWFence Shmem` 内存隔离、8 个 Post-ABL DXE 二进制补丁（含 `EXFG` 只读 I2C 外置电量计支持）与 BootImg v4 输出。
- `sm8750/xiaomi-dada`（Xiaomi 15 / `dada` / 内部代号 `O3`，SM8750 / `PakalaPkg`）：基于 HyperOS 4 `OS4.0.5.0.XOCCNXM`（Android 17）提取固件构建并通过编译与静态校验（待实机验证）。具备 `1200x2670` LTPO CMD 模式屏幕适配（`Panel_O3_*` 与 `sprconfig_o3_*`）、`HWFence Shmem` 内存隔离、针对 `OS4.0.5.0.XOCCNXM` 驱动重新定位的 8 个 Post-ABL DXE 补丁、`OemPlatformLibXiaomi`、`android_ota` `dada` 三洞预设与 BootImg v4 输出。
- `sm8550/xiaomi-fuxi`（Xiaomi 13 / `fuxi` / `M3` / `2211133C`，SM8550 / `KailuaPkg`）：基于当前手机匹配的 `V14.0.32.0.TMCCNXM`（Android 13）固件与只读分区转储完成静态建档，尚未获准构建或真机验证。已整理 98 个原厂 PE、fuxi 专属 RawFiles、Kalama v2 DTB、8 GB 内存窗口与 7 个 Post-ABL DXE 补丁，并加入 `android_ota` 单洞 `vbmeta_a` 预设。
- `sm8475/xiaomi-mayfly`（Xiaomi 12S / `mayfly` / 内部代号 `L3S`，SM8475 / Cape / `WaipioPkg`）：基于 `FACTORY-MAYFLY-22.06.22_12.0` 工厂固件提取构建并在 HyperOS `OS3.0.3.0.VLTCNXM` 真机上完成全功能实测验证（PABL-FB 菜单引导、Super 健康检查、PM8350B QBG 实时电池电压显示、非 NO_AVB RPMB 隐藏与拦截、以及 AVB2 透传尾随引导进入 Android 均已确认正常工作）。本机是项目首台非 NO_AVB 机型的参考实现（`PcdPablNoAvbSupported = FALSE`，通过补丁跳过 Post-ABL 下的 TZ/TA 加载并彻底关掉 RPMB 读写与信息展示），且无 `DATAEXT`、`init_boot`、`pvmfw`、`system_dlkm` 分区，用于引导无 AVB 签名的宽容内核及 DSU 测试。具备 `1080x2400` AMOLED CMD 模式屏幕适配、原生 `FontDxe`、可配置 `PcdPablSuperRequiredPartitions` 健康检查、无 `EXFG` / 免 `ProjectInfoDxe` 的原生只读 SPMI QBG 电量采样、8 个 Post-ABL DXE 二进制补丁与 BootImg v4 输出。

## Xiaomi 13（`sm8550/xiaomi-fuxi` / `M3`）专项说明

| 项目 | Xiaomi 13（`fuxi` / `M3`） |
| --- | --- |
| 机型 / 零售型号 | `fuxi` / `2211133C`（CN） |
| 固件基线 | `V14.0.32.0.TMCCNXM`（Android 13，安全补丁 `2023-08-01`） |
| SoC / 平台包 | Qualcomm SM8550（`kalama`）/ `KailuaPkg` |
| 运行内存 | 8 GB，`PcdSystemMemorySize = 0x200000000` |
| 显示面板 | `1080x2400` AMOLED CMD，原厂 `Panel_M3_38_0c_0a_dsc_cmd.xml` |
| 当前槽位 / 分区表 | A/B，当前 `_a`；LUN4 GPT 共 77 个分区，无 `pvmfw_a` / `pvmfw_b` |
| BootImg 与输出 | BootImg v4（`pagesize=4096`），`uefi_fuxi_nosb_v4.img` |

`/sys/devices/soc0/soc_id` 为 `519`（`0x207`）、revision 为 `2.0`，因此设备 DTB 选用 `vendor_boot.img` 中的 Kalama v2 FDT，落在 `DeviceTreeBlob/Linux/linux-fuxi.dtb`。有效的平台配置取自手机只读拉取的 `xbl_config_a`（其中 8342 字节 `uefiplat.cfg`），不采用 `uefi.elf` 内较旧的 8217 字节副本；Post-ABL 配置关闭多线程、显示线程、显示 ImageFV、多核 FV 解压与零售 `logfs` 同步。

PABL 将活动 `UEFI FD` 放在原厂 DXE 堆结束后的 `0xC7CC0000..0xC80BFFFF`，随后保留 `0xC80C0000..0xC84BFFFF`，并把 `0xC84C0000..0xC86BFFFF` 划为 `Kernel Log`。内存表在 `0xD4D00000` 之前停止普通 RAM 分区，按 DTB 单独保护 `MPSS DSM`、`TZ/QTEE`、`TZApps` 与 `HW Fence Shmem`，避免覆盖高地址共享区。

`xiaomi-fuxi` 以 `xiaomi-socrates` 的 INF/DEPEX 结构为骨架，但 PE、DEPEX、RawFiles 和配置均来自 fuxi 原厂镜像。`ScmDxeLA_Kailua` 替换 `ScmDxeCompat`；`GlinkDxe`、`DisplayDxe` 与会加载 `featenabler` TA 的 `FeatureEnablerDxe` 不进入 FV。以下补丁均基于 fuxi 原厂 PE，并在写入前检查过不覆盖 `.reloc` 重定位项：

设备档案绑定 `OemPlatformLibXiaomi.inf` 以复用小米快捷键与厂商启动逻辑。库内 HyperOS 4 的 `InjectMiProductMountEntries` 改写路径会在运行时先匹配特征字符串；已检查当前 MIUI 14 的 `init_boot` ramdisk 不含该标记，因此该改写不会生效。

fuxi 原厂 `vbmeta` 与 `vbmeta_system` 使用同一把 520 字节 OEM 公钥，SHA-256 为 `c5d3c71bc70d58e3e0409ca9d9b34c0dbac1d2f09a5de948a4b8f090f1926965`；原厂 AVB 属性记录 `boot.os_version=13` 与 `boot.security_patch=2023-08-01`。NO_AVB 的 KeyMint 兜底值已按该固件单独配置为 `0x34000` / `0x978`，避免在元数据缺失时误用较新机型的 Android 15 基线。原厂 boot 头中的 `os_version` 为 0，因此实际运行必须优先采用 AVB 属性，并对启动日志中的 `PkSrc`、`PkSha256`、`RotSha256`、`OsVer` 与 `SPL` 进行核对。该兼容路径不只改写 `ro.boot.*`，还会向 KeyMint、SPU 与 VerifyBoot 注入 `GREEN/LOCKED`、OEM Root of Trust、VBH、FRS 和启动里程碑；在硬件 keybox 有效且未被吊销、证明扩展及 OS/SPL 等字段全部一致时，可为 Play Integrity 的 Device/Strong 判定提供一致的硬件证明上下文。若误用占位 Root of Trust、旧补丁级别或出现 VBH/FRS 不一致，则可能仍只有 Basic 通过。

fuxi 原厂 FV 没有独立 DSDT；当前构建沿用 Kailua 上游的通用 DSDT 占位文件，ACPI 表尚未作为当前手机的硬件验证项。

- `ClockDxe.efi`：`@0x0C52C -> 1f2003d5`，跳过 Post-ABL 时钟依赖关闭路径。
- `SPMIDxe.efi`：`@0x02BA0 -> 00008052c0035fd6`、`@0x02EAC -> 00008052c0035fd6`，保留 SPMI 读取但拦截 Post-ABL 字节写路径，并跳过通道二次初始化。
- `QcomWDogDxe.efi`：`@0x02378 -> 00008052c0035fd6`。
- `UFSDxe.efi`：`@0x094F4 -> 210080d225050094`、`@0x09DB0 -> 00008052c0035fd6`。
- `UsbConfigDxe.efi`：`@0x017A4 -> 21008052`、`@0x03F64 -> 960000141f2003d5`、`@0x0536C -> 0d0000141f2003d5`。
- `PmicDxeLa.efi`：`@0x12514 -> 00008052c0035fd6`、`@0x03FFC -> 1f2003d5`、`@0x04004 -> 1f2003d5`。
- `QcomChargerDxeLA.efi`：`@0x0CE28 -> e0031faa`、`@0x0CE30 -> 22038052`，跳过 `BATT_THERM` ADC 查询并固定返回 `25` °C。
- `ButtonsDxe.efi`：保留原厂二进制，不覆盖 `@0x03B80` 的 `mov w8, #0x102`；该值对应当前项目的电源键扫描码 `SCAN_SUSPEND`。套用其他机型的 `@0x03B80 -> a8018052ecffff17` 改写会导致音量键正常但短按电源键无响应，长按硬件复位路径不受影响。

> **`QcomChargerDxeLA` 固定温度补丁会使 Post-ABL UEFI / Fastboot 阶段失去真实电池温度感知；严禁在高温、低温、散热不良或无人看管时长时间停留或充电。**

`android_ota` 为 fuxi 登记单洞预设：`vbmeta_a`（LBA `198374..198405`，32 扇区）。该固件没有 `pvmfw` 分区，不能复用其他小米机型的三洞 LBA。

## 硬件与固件基线对比

| 项目 | Xiaomi 15 Pro（`haotian` / `O2`） | Xiaomi 15（`dada` / `O3`） |
| --- | --- | --- |
| 机型 / 代号 / 型号 | `haotian` / `24101PNB7C` / `2410DPN6CC` | `dada` / `24129PN74C` / `24129PN74G` / `24129PN74I` |
| SoC / 平台 | Qualcomm SM8750（`Pakala`） | Qualcomm SM8750（`Pakala`） |
| 显示面板 | `1440x3200` LTPO Single-DSI CMD OLED（`Panel_O2_42_02_0a_ltpo_dsc_cmd.xml`、`sprconfig_o2_42_02_0a_dsc_cmd.xml`） | `1200x2670` LTPO Single-DSI CMD OLED（`Panel_O3_36_02_0b_ltpo_dsc_cmd.xml`、`Panel_O3_42_0d_0a_ltpo_dsc_cmd.xml`、`sprconfig_o3_*`） |
| 控制台列 / 行 | `180` 列 x `168` 行 | `150` 列 x `140` 行 |
| 引导与系统分区 | LUN4 `boot_a/b`（96 MiB）、`init_boot_a/b`（8 MiB）、`vendor_boot_a/b`（96 MiB）、`dtbo_a/b`（24 MiB）；LUN0 `logfs`（8 MiB）、`misc`（4 MiB） | 同左（LUN4 `boot_a/b` 96 MiB、`init_boot_a/b` 8 MiB、`vendor_boot_a/b` 96 MiB、`dtbo_a/b` 24 MiB、`recovery_a/b` 100 MiB；LUN0 `logfs` 8 MiB、`misc` 4 MiB） |
| BootImg 与厂商库 | BootImg v4（`pagesize=4096`，`uefi_haotian_nosb_v4.img`），绑定 `OemPlatformLibXiaomi.inf` | BootImg v4（`pagesize=4096`，`uefi_dada_nosb_v4.img`），绑定 `OemPlatformLibXiaomi.inf` |
| 字体驱动回退 | 原厂 `uefi.elf` 无 `FontDxe`，复用纯 HII 驱动 `FontDxe` | 同左，复用纯 HII 驱动 `FontDxe` |

## 内存映射与 `HWFence Shmem` 隔离（`haotian` / `dada` 通用）

`haotian` 与 `dada` 的原厂 `xbl_config.elf` 设备树布局及 `vendor_boot.img` 内核 DTB `/reserved-memory` 完全一致，`PlatformMemoryMapLib` 对两者采用同一保护性调整：

| 区域名称 | 起始地址 / 大小 | 说明 |
| --- | --- | --- |
| `Global SYNC` | `0x82600000`（`0x00100000`） | 全局同步保留区 |
| `Display Demura` | `0xA3500000`（`0x02C80000`） | 显示 Demura 保留区（同时覆盖原厂 DTB `ramoops-region` `0xA3500000..0xA3900000`） |
| `FD Reserved I` | `0xA7000000`（`0x00400000`） | 原厂 UEFI 固件描述符加载区（XBLCore TE 位于 `0xA7001F38`，`SecProtocolFinderLib` 解析 `SchedIntf`=`0xA703CE48`、`SecDtb`=`0xA703C0E8`） |
| `DBI Dump` | `0xB81C0000`（`0x05770000`） | DBI 异常转储保留区 |
| `DXE Heap` | `0xBD930000`（`0x174D0000`） | 截断在 `0xD4E00000` 之前，避开原厂 DTB `hwfence-shmem` 保留窗口 |
| `HWFence Shmem` | `0xD4E00000`（`0x00300000`） | 保护原厂 DTB `/reserved-memory/hwfence-shmem`（`0xD4E23000..0xD5100000`）免受 DXE 堆写入 |
| `Kernel Log` | `0xF3000000`（`0x00200000`） | 热重启 UEFI 环形日志与按需 Linux `ramoops` 窗口（位于原厂 `trust_ui_vm_region@f3800000` 下方空闲区间） |
| `Display Reserved` | `0xFC800000`（`0x02B00000`） | 显示帧缓冲保留区 |
| `UEFI FD` | `0xFF300000`（`0x00400000`） | PABL-FB UEFI 固件加载区 |

`PlatformConfigurationMapLib` 中的 `DloadCookieAddr`（`0x01FD9000`）与 `DRAM_CLK_PERIOD_ADDR`（`0x240BA050`）已分别与 `haotian` 及 `dada` 原厂 `xbl_config.elf` 核对一致，同时关闭了多线程 FV 解压与零售自动刷写 `logfs` 等 Post-ABL 不兼容开关。

## 小米厂商扩展（`OemPlatformLibXiaomi`）与 HyperOS 4 NO_AVB 适配

HyperOS 4（如 `haotian` `OS4.0.5.0.XOBCN` 与 `dada` `OS4.0.5.0.XOCCNXM`）一阶段 `/init`（或 KSU-LKM 下的 `/init.real`）在 `android::fs_mgr::ReadDefaultFstab()` 内联的 `InjectMiProductMountEntries` 中会对 `/mnt/vendor/mi_product` 动态注入 `ext4` 与 `erofs` 两个硬编码挂载项，并显式写入 `fs_mgr_flags |= 0x0004D401`（其中 bit 14 `0x4000` 为 `avb` 标志，且绑定 `vbmeta_partition = "vbmeta"`）。实测检查 `dada` `OS4.0.5.0.XOCCNXM` `init_boot.img` 的 `/init` ELF，`InjectMiProductMountEntries` 与 `0x0004D401` 装载指令对（`0x1530a8`，`w19`）均与 `OemPlatformLibXiaomi` 特征完全匹配。

`OemPlatformLibXiaomi` 在 `BootLinux` 触发 `ShouldStripFirstStageAvb()` 时，通过 `OemPlatformPatchFirstStageInit()` 对内存中的一阶段 `init` / `init.real` ELF 执行按需特征扫描与热补丁：

- 仅当 ELF 中存在 `"InjectMiProductMountEntries"` 符号特征串时才启用扫描（HyperOS 3 不触发，安全跳过）。
- 匹配装载 `0x0004D401` 的 AArch64 指令对（`MOVZ Wd, #0xD401` + `MOVK Wd, #0x4, LSL #16` 及其反序形式），将低 16 位立即数改写为 `0x9401`（即 `0x0004D401 -> 0x00049401`），精准清除 bit 14 `avb` 标志位并保留其余标志（`wait`、`first_stage_mount`、`slotselect`、`logical`、`nofail`）。

### PABL-FB 专用快捷键覆写（`Vol Up + Vol Down`）

小米设备原厂 ABL 将单按 `Vol Down` 固定分配给原厂 Fastboot、单按 `Vol Up` 分配给原厂 Recovery，若沿用通用 `SCAN_DOWN` 快捷键会在按键阶段直接与原厂 ABL 快捷键冲突。`OemPlatformLibXiaomi` 通过 `OemPlatformGetFastbootHotkey()` 将 `LinuxLoader` 判定进入 PABL-FB 菜单的快捷键覆写为 `SCAN_ESC`（`0x17`）：

- 依据原厂 `ButtonsDxe.efi` 键码映射（`haotian` 与 `dada` 二进制完全一致），同时按住音量上与音量下（`VOL+` + `VOL-`）时驱动输出 `ScanCode = 0x17`（`SCAN_ESC`）。
- 正常开机或重启过程中，在原厂 ABL 移交至 Post-ABL UEFI 后同时按住 `Vol Up + Vol Down`，即可拦截并进入 PABL-FB Fastboot 菜单（包括从 Recovery 接力或默认目标为 Android / UEFI ESP 时）。
- `MenuKeysDetection` 对 `SCAN_ESC` 不执行任何菜单移动或确认动作，同时 `GetKeyPress()` 在读取后立即重置按键缓冲，不会导致进入菜单后误触发操作。

## Post-ABL DXE 二进制兼容性补丁（共 8 个驱动）

两款机型均对各自原厂 `uefi.elf` 提取的以下 8 个驱动实施了 Post-ABL 兼容性补丁（均不加载 `GlinkDxe`）。其中 `dada` 的 `OS4.0.5.0.XOCCNXM` 固件中 `ClockDxe`、`SPMIDxe`、`QcomWDogDxe`、`UsbConfigDxe`、`EXFG` 与 `haotian` 原厂未打补丁字节完全一致，而 `UFSDxe`、`PmicDxe`、`QcomChargerDxeLA` 属于较新构建批次，内部偏移已重新逆向验证（且已核实 `PmicDxe` 补丁区间无 `.reloc` 重定位项）：

### Xiaomi 15 Pro（`haotian`）补丁偏移

- `ClockDxe.efi`（`@0x040E4 -> 13000014`）：跳过 `Clock_DriverInit` 末尾的 SM8750 CESTA 重初始化循环，保留原厂 ABL 建立的显示时钟与 DSI Auto-Refresh 状态。
- `SPMIDxe.efi`（`@0x0157C -> 00008052c0035fd6`、`@0x02DC0 -> 00008052c0035fd6`）：拦截 SPMI 写路径并跳过 Post-ABL 二次初始化。
- `QcomWDogDxe.efi`（`@0x02450 -> 00008052c0035fd6`）：跳过二次看门狗初始化。
- `UFSDxe.efi`（`@0x0AFA8 -> 210080d2fe050094`、`@0x1201C -> e00313aa0100805254fcff9703000014`、`@0x1BC94 -> 00008052c0035fd6`）：保留原厂 ABL 初始化好的 UFS 控制器状态并跳过二次 IOMMU 配置。
- `UsbConfigDxe.efi`（`@0x03FE4 -> 6e000014`、`@0x04BF8 -> 09000014`）：跳过二次 USB IOMMU 绑定并在 `ExitBootServices` 时保留 USB0 控制器状态。
- `EXFG.efi`（`@0x01828 -> 0b000014`）：在 `ExFg_Init` 中强制跳过 `cp_i2c_init` 电荷泵 I2C 写初始化序列，使小米外置电量计驱动仅执行只读 I2C 遥测查询（加载于 `APRIORI.inc` 中 `I2CDxe` 之后、`SPMIDxe` 之前）。
- `PmicDxe.efi`（`@0x15DAC -> 00008052c0035fd6`、`@0x1F894 -> 00008052c0035fd6`、`@0x17350` 176 字节 AArch64 跳板）：跳过 `pm_post_pmic_initialization` 并对 SPMI 长写包装函数实施写保护；同时将 `pm_chg_get_vbatt` 重定向为通过 `gBS->LocateProtocol` 获取只读 `EXFG` 协议（`0a6063f5-8fea-4c48-9143-911c2a8e7eb6`）并调用 `EFI_GetOneVbat` 读取真实电池电压。
- `QcomChargerDxeLA.efi`（`@0x0DDB8 -> e0031faa`、`@0x0DDC0 -> 22038052`）：跳过依赖 SPMI 写的 `BATT_THERM` ADC 温度查询并固定返回 `25` °C，使 `ChargerExDxe` 在只读 PMIC 环境下为 Fastboot UI 与低电量刷机阈值保护提供实时电池电压查询。

### Xiaomi 15（`dada` / `OS4.0.5.0.XOCCNXM`）补丁偏移

- `ClockDxe.efi`（`@0x040E4 -> 13000014`）：同 `haotian`。
- `SPMIDxe.efi`（`@0x0157C -> 00008052c0035fd6`、`@0x02DC0 -> 00008052c0035fd6`）：同 `haotian`。
- `QcomWDogDxe.efi`（`@0x02450 -> 00008052c0035fd6`）：同 `haotian`。
- `UsbConfigDxe.efi`（`@0x03FE4 -> 6e000014`、`@0x04BF8 -> 09000014`）：同 `haotian`。
- `EXFG.efi`（`@0x01828 -> 0b000014`）：同 `haotian`。
- `UFSDxe.efi`（`@0x0AFA8 -> 210080d2fe050094`、`@0x12050 -> e00313aa0100805254fcff9703000014`、`@0x1BCCC -> 00008052c0035fd6`）：适配 `OS4.0.5.0.XOCCNXM` 偏移（`bl` 相对目标 `0x111a8` 保持一致）。
- `PmicDxe.efi`（`@0x15DC8 -> 00008052c0035fd6`、`@0x1F9B4 -> 00008052c0035fd6`、`@0x1736C` 176 字节 AArch64 跳板）：适配 `OS4.0.5.0.XOCCNXM` 偏移，跳板绑定当前版本 `gBS`（`0x3CC18`）、`gEfiExFgProtocolGuid`（`0x35268`）与 `.data` 未引用缓存槽位（`0x3FE50`）。
- `QcomChargerDxeLA.efi`（`@0x0DDF8 -> e0031faa`、`@0x0DE00 -> 22038052`）：跳过 `BATT_THERM` ADC 查询并固定返回 `25` °C。

> [!CAUTION]
> **未经对目标版本原厂固件逆向验证前，严禁跨版本或跨机型直接套用 `SPMIDxe`、`PmicDxe`、`EXFG` 或 `QcomChargerDxeLA` 二进制补丁偏移；错误的 PMIC / SPMI 寄存器或 I2C 电荷泵写操作可能导致供电异常甚至永久损坏设备硬件。**
>
> 由于 `QcomChargerDxeLA.efi` 的 `BATT_THERM` 温度采样已被补丁替换为恒定返回 `25` °C，Post-ABL UEFI / Fastboot 运行期间软件层无法感知真实电池温度，UEFI 阶段的软件过温与低温充电保护处于失效状态。**严禁在高温、低温、散热不良或无人值守状态下长时间停留在 Post-ABL UEFI / Fastboot 界面连接电源或充电，否则可能因电池异常发热引发鼓包、热失控起火、永久损坏硬件甚至造成人身伤害事故**（引导进入操作系统内核或重启回原厂 ABL 后将恢复由各自驱动接管温控）。
>
> **在完成原厂完整分区备份、且确认已刷回目标系统版本对应的完整原厂签名镜像之前，严禁执行 Bootloader 回锁操作（如 `fastboot oem lock` / `flash_all_lock`），否则将导致不可逆的启动失败或设备变砖。**

## 试机验证与分区备份建议

1. 备份关键原厂分区：在任何刷写操作前，先通过 `adb`（root）或 9008 模式完整备份 `boot_a`/`boot_b`、`init_boot_a`/`init_boot_b`、`vendor_boot_a`/`vendor_boot_b`、`dtbo_a`/`dtbo_b`、`vbmeta_a`/`vbmeta_b`、`vbmeta_system_a`/`vbmeta_system_b`、`gpt_main4`、`persist`、`modemst1`、`modemst2`、`fsg`、`fsc` 与 `devinfo`。
2. 优先非破坏性内存引导：在已解锁 Bootloader 的设备上进入原厂 Fastboot 后，优先使用以下命令从内存试启动 PABL-FB（不改写物理 `boot` 分区）：

```powershell
# Xiaomi 15 Pro (haotian)
fastboot boot output/target/product/sm8750/xiaomi-haotian/nosb_debug/images/uefi_haotian_nosb_v4.img

# Xiaomi 15 (dada)
fastboot boot output/target/product/sm8750/xiaomi-dada/nosb_debug/images/uefi_dada_nosb_v4.img
```

3. Android OTA Bridge（`android_ota`）说明：当 `/data/adb/pabl_ota/config.conf` 保持 `gpt_holes=auto`（或显式设为 `gpt_holes=haotian` / `gpt_holes=dada`）时，`pabld` 会按 `ro.product.device` / `ro.product.model` 自动启用对应三洞 LUN4 影子预设（两者均为 `vbmeta_a`: LBA `164998..165029` / 32 sectors，`pvmfw_a`: LBA `244822..245077` / 256 sectors，`pvmfw_b`: LBA `482444..482699` / 256 sectors），解决 NO_AVB 去除 `vbmeta_a`/`pvmfw_a`/`pvmfw_b` 后 `update_engine` 报错缺少分区的问题，并动态解析 `/dev/block/bootdevice/by-name`；同时针对 HyperOS 4 的 `update_engine_lazy` 懒加载服务架构与 KernelSU `ksu` 域权限，模块自动识别 `update_engine_lazy` / `update_engine_resident` 并通过 `LazyServiceRegistrar::forcePersist(true)` 保持私有命名空间钩子常驻，避免无客户端自动退出导致丢失影子设备。若无需钉住无校验 `abl`/`xbl`，建议将 `pinned_partitions` 设为 `none`，仅保留 `TrailingBoot`、`flash-pabl` 与 `init_boot` 自动修补。

## 实机验证与待测记录

已实机验证项目（Xiaomi 15 Pro / `haotian` / HyperOS `OS4.0.5.0.XOBCN`）：

- PABL-FB 菜单引导与画面输出：`Panel_O2_42_02_0a_ltpo_dsc_cmd.xml` Command-Mode Auto-Refresh、`SimpleFbDxe` 显示刷新、`logfs` 日志留存与 `KeyMint` NO_AVB 4 步状态注入（`Color=0, Unlocked=0, PkSrc=vbmeta_system_a`）均正常工作。
- NO_AVB 内核引导通过：通过 `OemPlatformLibXiaomi` 清除 `InjectMiProductMountEntries` 的硬编码 `avb` 位（`0x0004D401 -> 0x00049401`），Android 一阶段与二阶段成功挂载并启动进入系统。
- FBE 用户数据解密通过：`NoAVB KeyMint` 与原厂 KeyMint 上下文对齐，用户空间 `/data` 解密正常。
- 有/无 PABL 无损自由切换：实机验证在刷入 PABL-FB（NO_AVB / TrailingBoot）与恢复原厂无 PABL 引导之间可自由往返切换，全程不丢失用户数据（操作前仍建议自行备份个人重要数据）。

待实机验证项目（Xiaomi 15 / `dada` 与双机型细测项）：

- Xiaomi 15（`dada`）真机 `fastboot boot` 内存引导与 `Panel_O3_36_02_0b_ltpo_dsc_cmd.xml` / `Panel_O3_42_0d_0a_ltpo_dsc_cmd.xml`（`1200x2670`）亮屏及菜单显示排版。
- Xiaomi 15（`dada`）在 `OS4.0.5.0.XOCCNXM` 下 `TrailingBoot` NO_AVB 引导、FBE `/data` 解密及 `android_ota` `dada` 三洞预设实机 OTA 迁移验证。
- `EXFG` 只读 `EFI_GetOneVbat` 经 `PmicDxe` 跳板在 Fastboot 菜单中上报的实时电池电压精度及 `UFS` / `USB` 在 Post-ABL 下的热插拔与高速传输稳定性。
- 按键驱动（`ButtonsDxe` 音量上下键与电源键）响应、`Vol Up + Vol Down`（`SCAN_ESC`）冷启动/重启进入 PABL-FB 快捷键实机触发时机，及 `PM_PON_SOFT_SPARE(0x7148)` 定向重启标志兼容性细节。

## 构建与校验命令

```bash
# Xiaomi 15 Pro (haotian)
bash scripts/build.sh --device sm8750/xiaomi-haotian

# Xiaomi 15 (dada)
bash scripts/build.sh --device sm8750/xiaomi-dada
```

```powershell
python scripts\verify_rebuilt_images.py --device-spec sm8750/xiaomi-haotian
python scripts\verify_rebuilt_images.py --device-spec sm8750/xiaomi-dada
python scripts\verify_rebuilt_images.py --device-spec sm8475/xiaomi-mayfly
```

## Xiaomi 12S（`sm8475/xiaomi-mayfly` / `L3S`）专项说明

`sm8475/xiaomi-mayfly` 基于 Qualcomm SM8475（Cape，复用 `WaipioPkg` / `Sm8450` 基座）与工厂固件 `FACTORY-MAYFLY-22.06.22_12.0` 适配，与 `PakalaPkg`（SM8750）机型存在以下关键差异：

### 硬件与分区差异

| 项目 | Xiaomi 12S（`mayfly` / `L3S`） |
| --- | --- |
| 机型 / 零售型号 | `mayfly` / `2206123SC`（CN） |
| SoC / 平台包 | Qualcomm SM8475（Cape）/ `WaipioPkg`（`Sm8450` 基座，`silicon_seed_from: "git_checkout"`） |
| 显示面板与控制台 | `1080x2400` AMOLED DSC CMD（`Panel_L3s_42_02_0a_amoled_dsc_cmd.xml`），`135` 列 x `126` 行 |
| 引导与系统分区 | LUN4 `boot_a/b`（192 MiB）、`vendor_boot_a/b`（96 MiB）、`recovery_a/b`（100 MiB）、`dtbo_a/b`（24 MiB）、`vbmeta_a/b`；LUN0 `misc`（4 MiB）、`logfs`（8 MiB）、`devinfo`（16 MiB）、`vbmeta_system_a/b` |
| 缺失分区 | 无 `dataext`、无 `init_boot_a/b`、无 `pvmfw_a/b`（Android 12 GKI 2.0 BootImg v4，ramdisk 位于 `boot.img` 内）；`super` 动态分区内无 `system_dlkm`（通过 `PcdPablSuperRequiredPartitions` 覆写为 `odm,product,system,system_ext,vendor,vendor_dlkm`） |
| 固件包结构 | `uefi.elf` 内层 FV 采用 GZIP 压缩（GUID `1d301fe9-be79-4353-91c2-d23bc959ae0c`），原生包含 `FontDxe` |
| 电量计与看门狗 | 无 `EXFG` 驱动，`PmicDxe` 原生通过只读 SPMI 读取电池电压；`QcomWDogDxe` 使用 SCM/SMC ID（非 Gunyah），故 `PcdBootHwWdogGuard = FALSE` |
| BootImg 与输出 | BootImg v4（`pagesize=4096`，`os_version=12.0.0`，`os_patch_level=2022-05-01`），`uefi_mayfly_nosb_v4.img` |

### 关键内存映射与栈地址覆写

上游 `Silicon/QC/Sm8450/QcomPkg/QcomPkg.dsc.inc` 默认将 `PcdPrePiStackBase` 设为 `0x80C00000`，该地址与 `mayfly` Cape SoC 设备树中的 `no-map` 区域 `cdsp_secure_heap_region@80c00000..0x85200000` 直接冲突。`WaipioPkg/Device/xiaomi-mayfly/PcdsFixedAtBuild.dsc.inc` 在引入 `QcomPkg.dsc.inc` 之后将栈覆写回原厂 `uefiplat.cfg` 布局：

- `PcdPrePiStackBase = 0xA760D000`，`PcdPrePiStackSize = 0x00040000`
- `UEFI Stack`：内存表标签必须严格命名为 `"UEFI Stack"`（`PrePi.c` 在初始化串口与帧缓冲日志前就会断言查找该标签，不可沿用上游 `qcom-mtp8450` 的 `"Reserv UEFI Stack"`）。
- `CDSP Secure Heap`：`0x80C00000`（`0x04600000`，`MEM_RES` / `Reserv`）
- `FD Reserved I`：`0xA7000000`（`0x00400000`，`XBLCore.te` 由 `WaipioSecFinder` 解析 `SchedIntf`=`0xA703B920`、`SecDtb`=`0xA703B0C8`）
- `Display Reserved`：`0xB8000000`（`0x02B00000`）
- `TZApps Reserved`：`0xEA000000`（`0x0A600000`，覆写原厂 `uefiplat.cfg` 静态下限 `0x07400000` 以覆盖实机 XBL `RAM Partitions` 排除的完整 `0xEA000000..0xF4600000` 166 MiB TZApps/XPU 空洞；同时将 `HYP`、`CDSP Secure Heap`、`VM PIL`、`TZ QTEE`、`HYP Reserved` 等 `no-map` 区域统一标记为 `UNCACHED_UNBUFFERED_XN` 避免推测预取）
- `Kernel Log`：`0xF7E00000`（`0x00200000`，位于实机 XBL 开放的 `0xF4600000..0x100000000` 可用 DDR 内，避免落入 `0xEA000000..0xF4600000` TZApps 空洞导致 `InitializeSharedUartBuffers()` 早期 Stage-2/XPU 异常）
- `DXE Heap`：`0xF8000000`（`0x07C00000`）
- `UEFI FD`：`0xFFC00000`（`0x00400000`）

同时在 `src_overlay/Silicon/QC/Sm8450/` 覆盖了上游两处不兼容 Post-ABL 的早期初始化代码：

- `PlatformPrePiLib`（`PlatformUtils.c` / `PlatformPrePiLib.inf`）：移除 `PlatformInitialize()` 中在 `PrePiMain()` 之前调用的 `MmuDetach()`（上游 `Sm8450` 未配置 `PcdSMMUSIDsToKeep`，会直接触发 APPS SMMU 异常或卸载显示/存储/USB 流），改为与 `Sm8750` 一致的空实现。
- `PlatformPeiLib.c`：将 `InstallPlatformHob()` 中硬编码的 `Data3 = 0xE3414000`（落入 `mayfly` 的 `no-map` `trust_ui_vm_region@e0b00000..0xe55f3000`）改为 `(UINTN)PcdGet64(PcdFvBaseAddress)`（`0xFFC00000`）。

### 非 NO_AVB 机型参考实现（TA 加载补丁、关闭 RPMB 读写与强制 AVB2 透传）

`sm8475/xiaomi-mayfly` 是本仓库首个不支持 NO_AVB（无法移除 `vbmeta_a`、原厂 ABL 移交前已完成 TZ 封锁）机型的标准参考实现，目标场景为在已解锁或宽容内核环境下通过 AVB2 透传引导无 AVB 签名内核与 DSU。后续移植同类非 NO_AVB 设备可直接对照以下三部分配置：

1. 补丁或省略 Post-ABL 下受 TZ 封锁限制的 TA 加载调用：
   - 原厂 ABL 在非 NO_AVB 流程下进入内核前已经向 TZ 发送 milestone 锁定安全世界，Post-ABL 阶段再通过 `QseeCom` 加载 TA 会直接返回失败（`QseeAppStartSyscall Failed 1` / `Status = 0x1`）并触发 `ASSERT QseeComDxe.c +212`。
   - `mayfly` 移除了仅服务 `DisplayDxe` Demura 且会尝试加载 `featenabler` TA 的 `FeatureEnablerDxe`（GUID `1c04f529-0612-4319-9315-b2e75c16810a`），并对 `TzDxeLA.efi`（`@0x03004 -> 11000014`）打补丁跳过 `cmnlib` / `uefisecapp` / `Keymaster` TA 自动加载分支，同时保留 `gQcomQseecomProtocolGuid` 注册与 `gQseeComInitialized = 1` 以便其他驱动正常初始化。
2. 彻底关闭全部 RPMB 相关读写操作与界面信息展示：
   - 在设备档案中设置 `oem_profile.supports_no_avb: false`，并在 `PcdsFixedAtBuild.dsc.inc` 设置 `PcdPablNoAvbSupported|FALSE`。
   - Fastboot UI 与按键层（`FastbootMenu.c`、`MenuKeysDetection.c`）：隐藏主菜单中的 `RPMB Operations >` 入口、隐藏 Device Info 面板中的 `Secure Boot` 与 `Device State` 行，并屏蔽全部 RPMB 子菜单与按键操作分支。
   - Fastboot 命令与变量层（`FastbootCmds.c`）：不发布 `rollback-index:*` 与 `allow-rpmb-operations` 变量，在 `oem devinfo` 中省略解锁状态与 RPMB 允许状态行，并对 `oem allow-rpmb-operations`、`oem clearindex`、`oem rpmb-info`、`oem unlock-go` 及 `flashing unlock/lock/unlock_critical/lock_critical/get_unlock_ability` 统一返回不支持错误（在编译期死代码消除 RPMB 读写与回滚清零路径）。
3. 强制锁定 AVB2 透传并按机型裁剪 `super` 健康检查：
   - AVB2 透传默认且强制锁定开启，`fastboot oem avb2-passthrough 0`、`fastboot oem noavb-orange 1` 会被拒绝；`LoadImageAndAuth()` 返回 `EFI_SECURITY_VIOLATION`，`ShouldStripFirstStageAvb()` 恒为 `FALSE`，`fastboot getvar noavb-supported` 返回 `no`。
   - `LoadImageAvb2Passthrough()` 通过 `LoadImageNoAuth()` 加载尾随或 `fastboot boot` 传入的无签名 `boot.img`、`vendor_boot` 与 `dtbo`，跳过 KeyMint/SPU/FRS/Milestone 二次注入，并原样合并透传原厂 ABL 的 FDT、cmdline 与 bootconfig，保留 `boot.img` cmdline 中的宽容参数以兼容 DSU 测试。
   - 针对本机 `super` 动态分区中不含 `system_dlkm` 的情况，通过 `gQcomTokenSpaceGuid.PcdPablSuperRequiredPartitions|"odm,product,system,system_ext,vendor,vendor_dlkm"` 按机型声明必检分区清单。

### Xiaomi 12S（`mayfly` / `FACTORY-MAYFLY-22.06.22_12.0`）DXE 补丁偏移（共 8 个驱动）

不加载 `GlinkDxe`、`DisplayDxe` 与 `FeatureEnablerDxe`（`FeatureEnablerDxe` 仅服务 `DisplayDxe` Demura 且会在 TZ 封锁后尝试加载 `featenabler` TA）；所有 17 处补丁已通过 `.reloc` 冲突校验（零冲突）：

- `ClockDxe.efi`（`@0x0BF08 -> 4b000014`）：跳过 `Clock_InitTarget` 中重复的 DCD 依赖开关序列（`ClockDCDEnableDependencies` -> `0xd53c` -> `ClockDCDDisableDependencies`），防止 Post-ABL 再次关闭 `disp_cc_mdss_rscc_ahb_clk`（`0x0AF0C00C`）导致原厂 ABL 维持的 MDSS RSCC / DSI Auto-Refresh 停止刷新。
- `SPMIDxe.efi`（`@0x01554 -> 00008052c0035fd6`、`@0x02E80 -> 00008052c0035fd6`）：拦截 `ReadModifyWriteLongByte` 写路径并跳过 SPMI 通道二次初始化循环。
- `QcomWDogDxe.efi`（`@0x02340 -> 00008052c0035fd6`）：跳过 Post-ABL 二次看门狗初始化。
- `UFSDxe.efi`（`@0x09970 -> 210080d20e050094`、`@0x0F8FC -> e00313aa01008052dbfcff9703000014`、`@0x0F914 -> e00313aad6f9ff97`、`@0x168EC -> 00008052c0035fd6`）：保留原厂 ABL UFS 控制器状态，并在尝试退出 Hibern8 后立即调用 `ufs_utp_clear_uic_err`（`0xe070`）清除已唤醒链路下残留的 `IS.UE` / `UECDME` 状态位，同时跳过 `ExitBootServices` 去初始化。
- `TzDxeLA.efi`（`@0x03004 -> 11000014`）：保留 `gQcomQseecomProtocolGuid` 注册与 `gQseeComInitialized = 1`，跳过 Post-ABL 下必然被 TZ 拒绝的 `cmnlib` / `uefisecapp` / `Keymaster` TA 自动加载及 `ASSERT QseeComDxe.c +212`。
- `UsbConfigDxe.efi`（`@0x03FDC -> 96000014`、`@0x05328 -> 0e000014`）：跳过二次 HAL IOMMU 配置及 `ExitBootServices` 时的 USB0 停止/分离。
- `PmicDxe.efi`（`@0x0E2D4 -> 00008052c0035fd6`、`@0x1AF34 -> 00008052c0035fd6`）：跳过 `pm_post_pmic_initialization` 并拦截 SPMI 长写包装函数（无需 `EXFG` 跳板，保留 PM8350B QBG `ACC0` 原生只读 SPMI 电压采样）。
- `QcomChargerDxeLA.efi`（`@0x0803C -> 88018052080000b9e0031faac0035fd6`、`@0x0D148 -> 096a9852090000b9f3031faa3d000014`、`@0x0D5B8 -> e0031faa`、`@0x0D5BC -> 22038052`）：在 `ChargerPlatform_GetProjectType`（`0x803c`）直接返回 `EFI_PROJECTINFO_TYPE_L3S`（`12`）以匹配 `QcomChargerCfg.cfg` 的 `[PlatformL3S]` 段而无需加载依赖 VADC/SMEM 的 `ProjectInfoDxe`；在 `ChargerLibTarget_GetBatteryID`（`0xD148`）跳过依赖 SPMI 写的 `BATT_ID_OHMS` VADC 转换并返回常规电池默认阻值 `50000` Ω，同时跳过 `BATT_THERM` ADC 读取并固定返回 `25` °C，使 `ChargerExDxe` 得以返回 `PmicFgProtocol` 通过只读 SPMI 读取的真实 PM8350B QBG `VBatt`。

> [!CAUTION]
> **由于 `QcomChargerDxeLA.efi` 的 `BATT_THERM` 温度采样已被补丁替换为恒定返回 `25` °C，Post-ABL UEFI / Fastboot 运行期间软件层无法感知真实电池温度，UEFI 阶段的软件过温与低温充电保护处于失效状态。严禁在高温、低温、散热不良或无人值守状态下长时间停留在 Post-ABL UEFI / Fastboot 界面连接电源或充电，否则可能因电池异常发热引发鼓包、热失控起火、永久损坏硬件甚至造成人身伤害事故。**

### 构建与验证状态

```bash
bash scripts/build.sh --device sm8475/xiaomi-mayfly --clean
```

```powershell
fastboot boot output/target/product/sm8475/xiaomi-mayfly/nosb_debug/images/uefi_mayfly_nosb_v4.img
```

已实机验证（HyperOS `OS3.0.3.0.VLTCNXM`，全部核心功能确认工作正常）：

- 真机 `fastboot boot` 引导进入 PABL-FB 菜单，已关闭冗余调试日志，画面显示与按键交互正常。
- `PcdPablSuperRequiredPartitions`（无 `system_dlkm`）下 `super` 健康检查与 `fastboot oem super-partition-state` 正常通过。
- 非 NO_AVB 模式下 `RPMB Operations >`、`Secure Boot`、`Device State` 已隐藏，全部 RPMB 读写与查询命令已禁用。
- 经 `QcomChargerDxeLA` `@0x0803C` / `@0x0D148` / `@0x0D5B8` 补丁后，PM8350B QBG 实时电池电压显示与 `fastboot getvar battery-voltage` 正常工作。
- USB Fastboot 通信、`logfs` 日志留存与 AVB2 透传尾随引导进入 Android 均确认正常工作。
