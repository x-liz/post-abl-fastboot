# NO_AVB 场景下的 Android 引导实现与限制

[返回 README](../README.md)

本文档说明当当前活动槽位缺失 `vbmeta` 分区时，如何通过 Post-ABL Fastboot APP（`fastboot boot`）完整引导原厂 Android 15（ZUXOS），并在对齐 TEE KeyMint/SPU 与 Android `green` / `locked` 启动属性的同时正常挂载 `/dataext` 与全部 vendor 分区。

## 背景与阻塞链路

在目标槽位刻意移除 `vbmeta_a` / `pvmfw_a` 的分区布局下，原厂 ABL 与自编译 Post-ABL Fastboot 在启动 Linux 时均会判定 `GetAVBVersion() == NO_AVB`，进而走 `LoadImageNoAuthWrapper()` 无校验分支。此前在该模式下直接通过 `fastboot boot` 拉起原厂 `boot_a.img`，会依次触发四层阻塞：

1. 原厂 ABL 交接与 UEFI 退出异常：若沿用 EDK2 默认空设备树或退出 UEFI 时触发 AArch64 全缓存维护断言，会导致黑屏或死锁；若在 `ExitBootServices` 后误触栈内存，会在开启内核前崩溃。
2. 一阶段 `first_stage_ramdisk` 等待 `vbmeta` 超时：`vendor_boot` 内置的 `first_stage_ramdisk/fstab.qcom` 带有 `avb=vbmeta` 与 `avb=vbmeta_system` 标志，一阶段 `init` 轮询 10 秒找不到 `vbmeta_a` 后直接触发内核崩溃或重启进入 900E。
3. TEE KeyMint 与 StrongBox SPU 未初始化：`NO_AVB` 路径原本不会调用 `KeyMasterSetRotAndBootState()` 与 `SetVerifiedBootHash()`（及联动 `ShareKeyMintInfoWithSPU()`），同时也不向 `bootconfig` 写入 VerifiedBoot 参数，导致 `vold` 尝试初始化或解密 `/data` 时从 Keystore2 / KeyMint 收到 `-30`（`VERIFICATION_FAILED`）与 `-45`（`SECURE_HW_ACCESS_DENIED`），并伴随 `spss_utils` 30 秒事件等待超时，最终自动重启进入 recovery。
4. 二阶段 `mount_all --early` 在 `/dataext` 处中止：一阶段挂载 `/vendor` 之后，二阶段 `init` 会执行 `mount_all /vendor/etc/fstab.qcom --early` 读取只读分区中的 `/vendor/etc/fstab.qcom`。该文件第 75 行的 `/dataext` 带有 `avb=vbmeta`；在 `verifiedbootstate=green` 与 `vbmeta.device_state=locked` 锁定态下，`libfs_avb` 会因找不到 `vbmeta_a` 而拒绝挂载并中断后续条目，致使 `persist`、`/vendor/firmware_mnt`、`/vendor/dsp`、`/vendor/bt_firmware`、`qmcs` 与 `spunvm` 全部未挂载，进而导致 ADSP/CDSP/WLAN 固件加载失败、多个 vendor HAL 反复崩溃并卡死在开机动画。

## 实现机制

### 原厂 ABL 交接透传与安全退出 UEFI

- 设备树与配置透传：`PrePi.c` 捕获原厂 ABL 传入的 FDT 物理地址，由 `BootLinux.c`（`CaptureStockAblHandoff` / `ApplyStockAblFdt`）快照原厂 FDT、kernel cmdline 与 `bootconfig`，并维护 `pakala_ramoops@f3000000` 保留内存区域以保留内核崩溃现场。
- 缓存与寄存器跳转：`ShutdownServices.c` 移除在 AArch64 下会触发 `ASSERT(FALSE)` 的全缓存维护接口，改为针对栈区执行范围清刷与指令缓存无效化；`BootLinux.c` 将 `BS_BL_END` 时间戳记录移至 `ShutdownUefiBootServices()` 之前，并以纯寄存器传递参数执行 `JumpToKernel64`，避免关闭数据缓存后访问已分配栈内存。

### 一阶段 `fstab` 与二阶段预初始化（Pre-Init + EROFS）内存 CPIO 覆写

为了在不修改磁盘只读分区的前提下维持 `green` / `locked` 状态并使二阶段 `mount_all --early` 正常挂载 `/dataext` 与全部 vendor 分区，Post-ABL Fastboot 在内存中组合一阶段 CPIO 覆写与无依赖的二阶段预初始化钩子：

- 一阶段 `fstab` 去 `avb` 与最小 EROFS 构建：`ShouldStripFirstStageAvb()` 命中缺失 `vbmeta` 槽位（或与 `Is_VERIFIED_BOOT_2()` 对齐，在多槽设备上 `vbmeta_a` 与 `vbmeta` 均不存在、即便 GPT 上仍存在 `vbmeta_b` 的跨槽 NO_AVB 场景）时，`LoadAddrAndDTUpdate()` 在内存中解压 `vendor_boot` ramdisk 的 LZ4 legacy 块，解析 `newc` CPIO 提取 `first_stage_ramdisk/fstab.qcom`，剔除各分区的 `avb` / `avb_keys` 参数并注释带有 `avb` 的裸 `emmc` `first_stage_mount` 占位条目。随后调用 `BuildSingleFileErofsImage()` 在内存中构造仅包含 `/fstab` 的只读 EROFS v1 镜像（`pabl.erofs`），并写入内联扩展属性 `security.selinux = u:object_r:vendor_configs_file:s0`。使用 `erofs` 而非直接绑定 `tmpfs` 文件的原因在于：Linux 6.6 内核 SELinux 对 `tmpfs` 采用 `SECURITY_FS_USE_TRANS`，在 `selinux_setup` 加载策略后会忽略策略前写入的 `security.selinux` 扩展属性并回退为 `u:object_r:tmpfs:s0`；而内核内置的 `erofs` 采用 `fs_use_xattr`，可原生保留 `u:object_r:vendor_configs_file:s0` 安全上下文。
- 一阶段 `init` 入口改写与兼容布局：`DecompressInitRamdiskCpio()` 与 `ScanCpioLastFile()` 从 `init_boot` 解压扫描现有 `init` 与 `init.real`，`PatchFirstStageInitExecv()` 将二阶段入口字面量 `"/system/bin/init"` 替换为 `"/data/s2"`：
  - 原厂或 GKI 布局（`stock-or-gki`）：将原 `init` 改写后另存为 `init.pabl`，由静态编译的预初始化程序占据 `/init`。
  - KernelSU LKM 布局（`ksu-lkm`）：若 ramdisk 中同时存在 `init`（KernelSU 加载器）与 `init.real`（原厂一阶段 `init`），则保持 `init` 另存为 `init.pabl`、仅对 `init.real` 原地改写 `"/data/s2"`，保留 LKM 自身的一阶段接管逻辑。
- 两阶段预初始化助手机制：`scripts/no_avb_preinit.c` 通过 `scripts/build_pakala.sh` 以独立无库（`-nostdlib -static -fno-pie -no-pie`）方式编译为 AArch64 ELF 并嵌入 `NoAvbPreInitBlob.h`：
  - Stage 1（存在 `/init.pabl` 时作为 `/init` 执行）：在 `/data` 上挂载无 `MS_NOEXEC` 限制的 `tmpfs`（AOSP `FirstStageMain` 会主动将新 `tmpfs` 覆盖挂载到 `/mnt` 且带 `MS_NOEXEC`，而一阶段完全不挂载或触碰 `/data`，且 `system` 根目录已具备 `/data` 挂载点，可被 `SwitchRoot("/first_stage_ramdisk")` 与 `SwitchRoot("/system")` 的 `MS_MOVE` 完整保留），将 `/pabl.erofs` 复制到 `/data/fstab.erofs`（同时保留去 `avb` 后的 `/data/fstab.raw` 备份）、将自身复制到 `/data/s2`，移除 `/pabl.erofs` 并用 `/init.pabl` 替换还原 `/init` 后重新 `execve("/init")`。
  - Stage 2（以 `/data/s2 selinux_setup` 参数唤醒）：通过 `/dev/loop-control`（设备号 `10:237`）分配回环设备（优先 `loop29`，冲突时回退 `LOOP_CTL_GET_FREE`），以 `LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR` 配置并只读挂载 `/data/fstab.erofs` 到 `/data/emnt`，将 `/data/emnt/fstab` bind mount 至 `/vendor/etc/fstab.qcom`（若存在 `/vendor/etc/fstab.default` 亦同步处理；仅当 EROFS 挂载失败时回退至 `/data/fstab.raw`）。随后卸载 `/data/emnt`、删除临时文件并执行 `umount2("/data", MNT_DETACH)`，使 `/data` 在二阶段 FBE 挂载用户分区前恢复完全干净的未挂载状态，最后 `execve("/system/bin/init", ...)` 继续执行 `selinux_setup`。

### `NO_AVB` 路径下的 KeyMint、SPU 与锁定态 `bootconfig` 对齐

在 `VerifiedBoot.c` 的 `LoadImageNoAuthWrapper()` 中：

- 在调用 `LoadImageNoAuth()` 覆写 `Info->Images[0].ImageSize` 为纯内核大小之前，先保存原始启动镜像缓冲区指针与完整大小 `OrigBootBuf` / `OrigBootSize`。
- 在加载完成启动镜像后调用 `ProvisionKeyMintForNoAvb()`，优先调用 `ResolveNoAvbOemPublicKey()` 从活动槽位及同盘可用的 `vbmeta_system_<slot>` / `vbmeta_<slot>` 分区读取原厂 OEM `AVB0` 公钥作为 Root of Trust 公钥，不再直接绑定到 `boot` / `kernel_boot` 内核尾部自带的签名密钥。仅当全部 `vbmeta_system` / `vbmeta` 分区均缺失或无有效 `AVB0` 公钥时，才依次回退到 `OrigBootBuf` 尾部公钥（`boot-fallback`）与静态占位公钥（`static-fallback`）。
- 针对未携带 `com.android.build.boot.os_version` / `com.android.build.boot.security_patch` 属性、且签名密钥与 OEM 公钥不一致的第三方/GKI 内核，屏蔽其 `boot_img_hdr_v3.os_version` 对 `SystemVersion` / `SystemSecurityLevel` 的改写，防止第三方内核补丁日期推高 `BOOT_PATCHLEVEL` 或造成 KeyMint 上下文漂移。无可用元数据时的兜底值由 `PcdPablNoAvbFallbackOsVersion` / `PcdPablNoAvbFallbackSecurityPatch` 按机型配置，不再使用全局小米 15 基线；fuxi 固定为 Android 13 / `2023-08-01`（`0x34000` / `0x978`）。同时从 `OrigBootBuf` 提取 VBMeta SHA-256 摘要（或镜像头部摘要作为回退），通过 `GetNoAvbProvisionedVbmetaDigest()` 对外导出并在启动日志写入 `PkSrc`、`PkSha256` 与 `RotSha256`。
- 固定以 `Data.Color = GREEN` 与 `Data.IsUnlocked = FALSE` 调用 `KeyMasterSetRotAndBootState()` 与 `SetVerifiedBootHash()`，向 TEE Keymaster TA 注入 Root of Trust、BootState 与 VerifiedBootHash，并由 `KeymasterClient.c` 自动通过 `ShareKeyMintInfoWithSPU()`（`SPSSDxe_ShareKeyMintInfo()`）同步共享给 SPU 驱动。
- 紧接着调用加固版 `KeyMasterGetFRSAndUDS()`（发送 `KEYMINT_GENERATE_FRS_AND_UDS` / `0x219`，沿用并仅在 `FdrFlag` 或 `FrsSec` 实际变化时持久化回写 `devinfo` 偏移 `0xCA0..0xCC7` 中的 Factory Reset Secret 种子），使 TEE KeyMint 在 KeyMint 3.0+ 的 CBOR KDF 上下文（`km_create_kdf_context_common`）中注入与原厂 `AVB2` 一致的 32 字节 FRS，从而保证硬件 Key Wrapping Key（KWK）与原厂完全一致；并在 `KmStatus` 与 `FrsStatus` 均成功时调用 `VbIntf->VBSendMilestone()` 完成 VerifyBoot 里程碑通知。以上 OEM `vbmeta_system` Root of Trust、`GREEN/Locked` BootState、`0x219` 32 字节 FRS 与 `VBSendMilestone` 的联合对齐已在 TB522FU 真机上验证通过，可在 PABL-FB 与原厂 `GREEN/Locked/AVB2` 之间实现双向保 `/data` 解密与切换。
- `NO_AVB` 路径下的状态校验工具 `fastboot oem verify-oem-rot` 与 `fastboot getvar oem-rot-frs` 均会以严格只读方式展示当前 `devinfo` 中的 `FdrFlag` 与 `FrsSecLen` 状态（不回显任何种子字节），确保双端密钥状态可观测、无隐式回退。

> [!CAUTION]
> **在 `ProvisionKeyMintForNoAvb()` 中绝不可将 `Data.Color` 设为非 `GREEN` 值调用 `KeyMasterSetRotAndBootState()`；在 `efuse=1` 的安全设备上，`KeymasterClient.c` 在 `BootState->Color != GREEN` 分支会调用 `SetFuse(TZ_HLOS_IMG_TAMPER_FUSE)` 与 `SetFuse(TZ_HLOS_TAMPER_NOTIFY_FUSE)`，可能触发不可逆的硬件/安全状态篡改熔丝。**

在 `BootLinux.c` 构建合并 `bootconfig` 时，当 `ShouldStripFirstStageAvb()` 成立，除既有属性外同步写入以下锁定态属性与动态摘要，使内核 `bootconfig` 与 KeyMint / SPU 侧注入的 `GREEN` / `IsUnlocked=FALSE` / VBH 完全一致：

- `androidboot.verifiedbootstate=green`
- `androidboot.keymaster=1`
- `androidboot.vbmeta.device_state=locked`
- `androidboot.vbmeta.avb_version=1.2`
- `androidboot.vbmeta.hash_alg=sha256`
- `androidboot.vbmeta.size` 与 `androidboot.vbmeta.digest`（由 `GetNoAvbProvisionedVbmetaDigest()` 动态填充与 `SetVerifiedBootHash()` 相同的 32 字节 SHA-256）

在真机上，二阶段 `/vendor/etc/fstab.qcom` 会通过只读 EROFS bind mount 生效，保留 `u:object_r:vendor_configs_file:s0` 标签且已剥离 `/dataext` 上的 `avb=vbmeta`，因此 `/dataext`、`/mnt/vendor/persist`、`/vendor/firmware_mnt`、`/vendor/dsp`、`/vendor/bt_firmware`、`/mnt/vendor/qmcs`、`/mnt/vendor/spunvm` 以及 `/data` FBE 分区均可正常挂载并进入完整系统。

### `metadata` / `userdata` 清零与 `fastboot -w` 说明

此前 `LinuxLoaderLib.c` 中的 `ErasePartition()` 仅调用块擦除协议（`EraseBlocks()`），在当前 UFS 固件/驱动组合下不会真正清零 `metadata` / `userdata` 的超级块与加密元数据；同时 `GetPartitionSizeViaName()` 返回值前带前导空格、`userdata` 擦除触发 `VBDeviceResetState()` 在 Post-ABL 下失败以及大稀疏镜像分块与 USB 同步问题，会导致 `fastboot -w` 或 `fastboot erase` 失效。

当前固件已修复上述问题：`ErasePartition()` 会在块擦除之后额外清零目标分区头部 4 MiB 与尾部 1 MiB，`GetPartitionSizeViaName()` 移除了前导空格，且 `FastbootErasePartition()` 将 `ResetDeviceState()` 降级为非致命日志警告。因此可直接执行 `fastboot -w` 或 `fastboot erase metadata` / `fastboot erase userdata`，令系统在下次启动时按 `formattable` 规则安全重建 FBE 密钥与文件系统（若主机侧 `make_f2fs` 直接生成稀疏镜像回刷也已修复批量填零与同步应答）。

## 当前方案的已知限制与权衡

1. 失去只读系统分区的 dm-verity 完整性保护：一阶段内存 CPIO 移除了 `system`、`system_ext`、`product`、`vendor`、`vendor_dlkm`、`system_dlkm`、`odm` 的 `avb` 参数，二阶段通过绑定覆写的 `/vendor/etc/fstab.qcom` 剥离了 `/dataext` 的 `avb=vbmeta`，因此系统启动期间不再验证这些分区的块级完整性。
2. 依赖 `init_boot` 二进制字符串特征与特定挂载体：`PatchFirstStageInitExecv()` 需要在一阶段 `init`（或 `ksu-lkm` 模式下的 `init.real`）内匹配 `"/system/bin/init\0"` 以串接 Stage 2；若使用高度定制且不含该路径字面量的一阶段 `init`，则会自动退化为仅覆盖一阶段 `fstab`。此外 Stage 1/2 借用 `/data` 挂载临时 `tmpfs` 与只读 `erofs` 后备文件（挂载成功后对上层不可见，但 `loop29` 的 `backing_file` 内核属性仍会触发一次无害的 `vold` `getattr` SELinux 审计日志）。
3. 保护虚拟机（pVM / AVF）在 Post-ABL 阶段不可用：原厂前期 UEFI/ABL 在移交控制权之前已推进 Gunyah Resource Manager 里程碑，Post-ABL EDK2 阶段不再注册 `RmVmProtocol`，且当前分区布局无 `pvmfw` 分区。
4. 硬件密钥证明要求整套上下文一致：该路径通过改写 TEE KeyMint、SPU 与 VerifyBoot 看到的 Root of Trust、BootState、VBH 和 FRS，使硬件证明不再只受用户空间 `ro.boot.*` 影响；但要通过 Device/Strong，仍必须同时满足有效且未被吊销的硬件 keybox、正确的 OEM 公钥与 RoT 摘要、与当前固件匹配的 OS/SPL、一致的 Attestation Application ID 及挑战响应。任一字段漂移都可能表现为属性为 `green/locked`、证明却只拿到 Basic。
5. 早期旧版固件迁移仍需一次性重建加密数据：当前固件的 `vbmeta_system` OEM 公钥固定化与 FRS（`KEYMINT_GENERATE_FRS_AND_UDS` / `0x219`）对齐已打通原厂 `GREEN/Locked/AVB2` 与 `PABL-FB` 之间的双向保数据切换——在同系统版本与安全补丁级别的槽位上，无论是原厂系统直接刷入 `PABL-FB`，还是在 `PABL-FB` 下还原原厂 GPT4 + `boot` + `init_boot` 回到原厂 `AVB2`，均可直接解密既有 `/data` 而无需格式化 `userdata` 或 `metadata`。仅当现有 `/data` 是在 GKI 内核公钥、旧占位密钥或未启用 `KEYMINT_GENERATE_FRS_AND_UDS` 的旧版 `PABL-FB` 下首次初始化封装时，才需要清空重建一次 `metadata` 与 `userdata` 以迁入原厂兼容的密钥上下文；另外还原原厂 GPT4 时需注意当前活动槽位与目标槽位的 `osVersion` / `osPatchLevel` 补丁级别，避免切到较低补丁级别的槽位导致 KeyMint `check_patchlevels` 返回 `-38` 拒绝解封。

## OEM RoT 一致性验证方法

在 Post-ABL Fastboot 下可直接执行 `fastboot oem verify-oem-rot` 与 `fastboot getvar oem-rot-status` / `oem-rot-pk-sha256` / `oem-rot-digest-sha256` / `oem-rot-frs` 检查实际将送入 KeyMint 的公钥来源、SHA-256 指纹、RoT 摘要、`OsVer`/`SPL`、`frs_devinfo` 种子状态以及尾随内核公钥是否被正确覆写为 OEM 公钥；Fastboot 菜单 Device Info 中的 `Trailing Boot -` 行也会实时展示当前活动槽位尾随内核存在性与 OEM 公钥匹配状态（匹配为绿色、缺失内核为黄色告警、公钥不匹配或异常为红色告警）。

进入 Android 系统或连接调试环境后，可运行 `python scripts/verify_oem_rot.py`（支持 `--mode fastboot`、`--mode adb`、`--mode auto` 及可选 `--stock-vbmeta <img_path>`），离线与在线校验 `ro.boot.*` 属性、`oem-rot-frs` 状态、设备侧 `vbmeta_system_<slot>` 的 `AVB0` 公钥、`logfs` 内最新 `FBLOG*.TXT` 的 `NoAVB KeyMint:`（含 `KeyMasterGetFRSAndUDS -> Success` 与 `VBSendMilestone`）注入结果，并在具备 root 权限时解码 `/metadata/vold/metadata_encryption/key/keymaster_key_blob` 的 `KMKD` 版本标签。

## AVB2 透传模式与 NO_AVB 真实 ORANGE 模式

针对已解锁（`ORANGE`）设备希望在不丢失原厂用户数据的前提下使用 PABL-FB，固件额外提供两种持久化可选模式（均保存在 `misc + 0x1000` 的 `POST_ABL_MISC_CFG` 中，默认全部关闭，切换正反方向均需设备端两步按键确认）：

### AVB2 透传模式（`avb2-passthrough`，保留 `vbmeta_a`）

- 适用条件：设备保持 `vbmeta_a` / `vbmeta` 存在（`GetAVBVersion() == AVB_2`），原厂 ABL 在移交控制权给 PABL-FB 前已完整执行 `LoadImageAndAuthVB2()` 并推进 KeyMint、SPU、FRS、`VBSendMilestone` 与 Gunyah RM 里程碑。
- 开启后行为：PABL-FB 走 `LoadImageAvb2Passthrough()`，直接通过 `LoadImageNoAuth()` 加载尾随 `boot`、`vendor_boot`、`init_boot` 与 `dtbo`，跳过 `avb_slot_verify`、KeyMint/SPU/FRS/Milestone 二次注入、`DisplayVerifiedBootScreen` 与 `pvmfw` 注册，并原样透传原厂 ABL 注入的 `bootconfig`（`verifiedbootstate=orange`、`vbmeta.*` 等）；`ShouldStripFirstStageAvb()` 在 `AVB_2` 下保持 `FALSE`，不修改 `fstab`。
- 关闭时安全护栏：处于 `AVB_2` 但 `avb2-passthrough` 为关闭状态时，PABL-FB 拒绝启动 Android 并退回菜单（不调用 `LoadImageAndAuthVB2()`，也不会将槽位标记为不可启动），防止误用原厂 `ORANGE` 状态影响基于 `GREEN / NO_AVB` 加密的用户数据。
- `DeviceInfo` 只读校正：`AVB_2` 下因原厂 ABL 已发 Milestone 导致 RPMB 不可读写，当回退为 `DEVICE_INFO_SOURCE_DEFAULTS` 且 `IsStockAblUnlockedHandoff()` 检测到 `androidboot.vbmeta.device_state=unlocked` 或 `androidboot.verifiedbootstate=orange` 时，将内存 `is_unlocked` 校正为 `TRUE` 以如实展示解锁态，同时保持 `is_unlock_critical` 为 `FALSE`。
- 实机注意事项：
  - 由于原厂 ABL 已锁定 RPMB，透传模式下 `oem clearindex`、`oem toggle-region` 与 `RPMB Operations` 写操作不可用。
  - 若原厂 `vbmeta_a` 通过链式分区引用 `boot` 且未附带 `com.android.build.boot.os_version`，原厂 ABL 会回退读取 PABL-FB 镜像头的 `os_version` / `os_patch_level`（目前设备配置默认值低于 Android 15/16/17 正式版本），以及在 `libavb` 中可能受物理 `boot` 末尾缺失 `AVBf` 影响；真机使用前需先核验 `StockABL bootconfig` 日志与目标机型的镜像头版本基线。

### 仅 AVB2 透传机型（`PcdPablNoAvbSupported = FALSE`）

对于无法移除 `vbmeta_a` 的机型（如 `sm8475/xiaomi-mayfly`），可在设备 `PcdsFixedAtBuild.dsc.inc` 中设置 `gQcomTokenSpaceGuid.PcdPablNoAvbSupported|FALSE`（对应设备 JSON 中 `oem_profile.supports_no_avb: false`）：

- `fastboot getvar noavb-supported` 返回 `no`；`IsAvb2PassthroughEnabled()` 恒返回 `TRUE`，主菜单隐藏 AVB2 透传与 NO_AVB ORANGE 切换项，`fastboot oem avb2-passthrough 0` 与 `fastboot oem noavb-orange 1` 均会被拒绝。
- `NO_AVB` 引导路径被硬阻断（返回 `EFI_SECURITY_VIOLATION`，`vb-mode` 报告 `noavb-unsupported`），`ShouldStripFirstStageAvb()` 恒返回 `FALSE`。
- 透传模式下仍会通过 `LoadImageNoAuth()` 加载无 AVB 签名的宽容内核并合并透传 `StockABL` 的 FDT、cmdline 与 `bootconfig`，可用于 DSU 测试；且 LTO 会自动裁剪未引用的 NO_AVB KeyMint 与一阶段 `avb` 剥离代码。

### NO_AVB 真实 ORANGE 模式（`noavb-orange`，缺失 `vbmeta_a` 且已解锁）

- 适用条件与双重硬门控：仅当同时满足 `GetAVBVersion() == NO_AVB`、`IsUnlocked() == TRUE` 且 `DevInfoSource` 为 `rpmb` 或 `devinfo-part` 时，主菜单和 `oem noavb-orange 1` 才允许开启。`ProvisionKeyMintForNoAvb()` 与 `BootLinux.c` 在启动注入点再次校验 `IsUnlocked()`；已锁定（`GREEN`）设备始终强制走 `GREEN / Locked` 路径，绝不传入非 `GREEN` 颜色。
- 开启后行为：
  - KeyMint 注入使用 `Data.Color = ORANGE`、`Data.IsUnlocked = TRUE`、`Data.PublicKey = NULL`、`Data.PublicKeyLength = 0`（对应 `RotDigest = SHA256(0x01)` 与全零 `BootStateDigest`），仍提取尾随 `boot` 的 `OsVer`/`SPL` 与 VBH，并继续调用 `SetVerifiedBootHash()`（联动 SPU）、`KeyMasterGetFRSAndUDS()`（`kDiceModeDebug`）与 `VBSendMilestone()`。
  - `bootconfig` 同步写入 `androidboot.verifiedbootstate=orange` 与 `androidboot.vbmeta.device_state=unlocked`（其余 `keymaster=1`、`vbmeta.*`、`digest` 保持一致）。
  - 一阶段 `fstab` 去 `avb` 与二阶段只读 EROFS `/vendor/etc/fstab.qcom` 剥离保持现有方案不变，以确保 `/dataext` 与全部 vendor 分区正常挂载。
- 关于 `SetFuse` 的说明：`KeymasterClient.c` 在 `Color != GREEN` 时调用的 `TZ_BLOW_SW_FUSE_ID`（`TZ_HLOS_IMG_TAMPER_FUSE` / `TZ_HLOS_TAMPER_NOTIFY_FUSE`）为当次启动有效的 QSEE 软件状态位，与原厂 ABL 在已解锁设备上的每次开机行为一致；锁定设备上仍严禁传入非 `GREEN` 状态。
