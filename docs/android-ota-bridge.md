# Android 层 OTA 兼容与自动迁移方案（KernelSU 免 MetaMount 桥接）

[返回 README](../README.md)

本文档说明如何在保留 NO_AVB 分区布局、PABL-FB 引导程序及可用 `abl` / `xbl` 启动链部件的前提下，使联想官方增量与全量 A/B OTA 在 Android 15/17（ZUXOS）上正常完成块级 diff 与写入，并在切槽生效前自动完成 PABL-FB 无损迁移与启动链回填。由于 PABL-FB 已将 KeyMint OEM RoT 与 FRS 上下文与原厂 `AVB2` 完全对齐，即便某次 OTA 意外覆盖或清除了 PABL-FB，在同系统版本/补丁级别的目标槽位还原原厂引导镜像与 GPT4 后仍可正常解密 `/data` 而不丢失用户数据；本桥接模块主要承担 OTA 流程留存与免手动回刷的增强职责，而非数据存亡的单一风险点。

## 背景与可配置 LUN4 洞分区表（默认仅针对已建档机型启用）

早期 TB522FU 方案为进入 `NO_AVB` 需要按当前活动槽位切换两套 LUN4 分区表（分别保留非活动槽的 `pvmfw`）。实测表明，TB522FU 原厂 ABL 仅检查当前活动槽位的 `pvmfw_<active>`；当在 LUN4 GPT（参见仓库预置的 `partition_table/Both_GPT_main4_A.bin`、`partition_table/Both_GPT_main4_B.bin`，或使用 `scripts/gpt_tool.py` 基于本机原厂备份现场生成）中同时移除 `vbmeta_a`（`idx 14`，LBA `137946..137961`）、`pvmfw_a`（`idx 29`，LBA `217754..218009`）与 `pvmfw_b`（`idx 62`，LBA `428308..428563`）且保持 `bak_lba=1048575`、`last_lba=1048570` 时，A/B 双槽均可直接稳定启动，且具备以下优势：

- OTA 全程无需改写磁盘上的 LUN4 GPT 分区表，消除改表掉电变砖风险。
- 当新槽启动失败时，XBL / ABL 可直接按原生 A/B 重试机制自动回滚至旧槽，不会因旧槽残留 `pvmfw` 导致回滚死锁。

从多设备重构后，上述三洞参数不再无条件全局硬编码，而是由 `/data/adb/pabl_ota/config.conf` 中的 `device_id` 与 `gpt_holes`（默认 `auto`）控制：

- 当 `gpt_holes=auto` 时，`pabld` 会按内置预设为已建档 NO_AVB 机型自动启用对应 LUN4 影子洞：
  - `tb522`（`mojito` / `TB522FU` / `lenovo-tb522`）：`vbmeta_a`（LBA `137946..137961`）、`pvmfw_a`（LBA `217754..218009`）、`pvmfw_b`（LBA `428308..428563`）。
  - `haotian`（`Xiaomi 15 Pro` / `haotian` / `2410DPN6CC` / `xiaomi-haotian`）：`vbmeta_a`（LBA `164998..165029`）、`pvmfw_a`（LBA `244822..245077`）、`pvmfw_b`（LBA `482444..482699`）。
  - `dada`（`Xiaomi 15` / `dada` / `24129PN74C` / `24129PN74G` / `24129PN74I` / `xiaomi-dada`）：`vbmeta_a`（LBA `164998..165029`）、`pvmfw_a`（LBA `244822..245077`）、`pvmfw_b`（LBA `482444..482699`）。
  - `fuxi`（`Xiaomi 13` / `fuxi` / `2211133C` / `xiaomi-fuxi`）：单洞 `vbmeta_a`（LBA `198374..198405`）。该 Android 13 固件没有 `pvmfw_a` / `pvmfw_b`，因此不能套用其他机型的三洞参数。
  - 其他未建档机型在 `gpt_holes=auto` 下自动设为空洞表（`gpt_holes=0`），跳过 LUN4 整盘校验与洞 loop 创建。
- 也支持显式指定 `gpt_holes=tb522`、`gpt_holes=haotian`、`gpt_holes=dada`、`gpt_holes=fuxi`、自定义 `gpt_holes=name:first_lba:num_lbas[:selinux_ctx],...` 或 `gpt_holes=none`；语法校验失败时守护进程保持 fail-closed，禁止放行 `MIGRATE`。
- 平台 `by-name` 路径亦不再假定 `1d84000.ufshc`，而是运行时优先解析 `/dev/block/bootdevice/by-name` 及 `/dev/block/platform/soc/*.ufshc/by-name`。
- 若设备无需钉住无校验启动链分区，支持配置 `pinned_partitions=none`，此时跳过 `pinned/` 与 `stock/slot_*/abl,xbl` 的基线检查及写回。

## 系统侧架构与零残留瞬态注入机制

本方案以独立 KernelSU 模块运行（无需 `hybrid_mount` 等任何 MetaMount 元模块，模块安装包不包含 `system/` 目录），源码位于仓库 `android_ota/` 目录，由三个原生 AArch64 组件组成：

- `pabld`（根权限后台守护进程、事件总线与 CLI 工具，监听 `/dev/pabl_ota/pabld.sock`）
- `pabl_ue_shim`（暂存于 `/dev/pabl_ota/pabl_ue_shim` 的轻量入口包装器）
- `libpabl_ue_hook.so`（暂存于 `/dev/pabl_ota/lib64_layer/libpabl_ue_hook.so`、仅在 `update_engine` 私有命名空间内通过只读 OverlayFS 暴露并经 `LD_PRELOAD` 注入的 `IBootControl::setSlotAsUnbootable` 与 `IBootControl::setActiveBootSlot` 拦截钩子）
- 内置及用户事件插件（`$MODDIR/plugins/` 与 `/data/adb/pabl_ota/plugins/`，短生命周期按事件拉起，详见 [OTA Bridge 事件总线与插件架构规范](ota-plugin-architecture.md)）

### 1. 免元模块瞬态注入、私有命名空间与影子块设备

1. 在 `post-fs-data.sh` 阶段，脚本创建权限收紧为 `0700` 的纯内存运行目录 `/dev/pabl_ota`（普通应用无法探测），将 `pabl_ue_shim`、`libpabl_ue_hook.so`（放入 `/dev/pabl_ota/lib64_layer` 并设置对应 SELinux 标签）与 `pabld` 复制至 `tmpfs` 后启动守护进程；此阶段不执行任何全局挂载，守护进程启动即切换到 `/` 工作目录且不保留常驻 `/data` 文件描述符。
2. `pabld` 启动后准备本地影子设备（基于 `/dev/loop-control`，4096 字节块大小、匹配原厂 SELinux 标签）：
   - GPT 洞可读写 loop 设备（仅在 `gpt_holes > 0` 时启用，例如 TB522 的 `vbmeta_a`、`pvmfw_a`、`pvmfw_b`）：通过活动槽锚点分区（`vbmeta_b`、`boot_a`、`boot_b`、`abl_a`、`abl_b`）在 sysfs 中动态解析共同所属的 LUN4 整盘块设备，并在校验 GPT 头、可用 LBA 范围与配置的洞不与现有分区重叠后，从对应物理 LBA 预读内容做初始种子并记录初始 SHA-256；其余未配置洞表的机型自动跳过此步。
   - 当前活动槽只读影子 loop 设备：`boot_<active>` 首次启动由物理分区内的无损 `TrailingBoot` 字节级重建至 `/data/adb/pabl_ota/work/src_boot.img` 并保存元数据缓存 `/data/adb/pabl_ota/work/src_boot.meta`（包含活动槽位、`pabl_read_phys_boot_meta_fast()` 计算的物理头/尾紧凑指纹、payload CRC32 与缓存文件 inode/mtime），后续开机只要物理 `boot_<active>` 与缓存文件未变化即直接复用 `src_boot.img`，避免重复读写 96 MiB 分区与全盘哈希（旧版有损镜像可回退使用 `stock/slot_<active>/boot.img`）；当配置了 `pinned_partitions`（默认 `abl,xbl`，可自选加入 `recovery` 等 A/B 分区）时，逐分区独立校验对应基线并仅对通过校验的分区挂出只读影子（自动继承物理分区 SELinux 上下文，导入或回填小于分区尺寸的第三方镜像时自动补零对齐）；当 `/data/adb/pabl_ota/stock/slot_<active>/init_boot.img` 已归档时，同步挂出 `init_boot_<active>` 只读影子（缺失且启用 `ksud_restore_init_boot=1` 时自动通过 `ksud boot-restore` 无损导出至影子文件而不触碰物理分区），避免已修补 KernelSU LKM 的活动槽影响下一次增量 OTA diff。
3. 零冲突关机卸载与 `pabl` 重启拦截：由于 Android 15/17 的 `init` 在 `PropertySet()` 中跳过将 `sys.powerctl` 写入 `/dev/__properties__`、`__system_property_wait()` 无法感知 `sys.powerctl` 变更，`pabld` 同时启动 `/dev/kmsg` 监听线程（实时解析 `init: Received sys.powerctl='...' from pid: ...` 内核日志）与属性监听线程（`__system_property_wait()` 监听 `sys.shutdown.requested` 与 `init.svc.vold` 由 `running` 离开至 `stopping`/`stopped`）；当检测到 `sys.powerctl` 匹配 `reboot,pabl`（可选逗号附带子原因）或 `sys.shutdown.requested` 匹配 `1pabl`（即 `adb reboot pabl`、`adb shell reboot pabl`、`adb shell svc power reboot pabl` 等）时，在校验当前活动槽位包含有效 PABL-FB 后不触碰 `/data`、立即向 `misc+0x1000` 写入一次性 PABL-FB 停留标志（`OneShotAction = 1`）并输出 `<3>` 优先级日志至 `/dev/kmsg`；随后在系统重启或关机初期（先于 `sysrq: Terminate All Tasks` 与 `init` 首次尝试卸载 `/data`）立即置位退出状态、确保全局 `/system/bin/update_engine` 无任何残留挂载、关闭监听套接字并按 `g_mig_lock` 同步卸载全部已挂载影子 loop 设备后退出。
4. 零残留瞬态热切与私有命名空间接管：独立线程按 `update_engine` -> `update_engine_resident` -> `update_engine_lazy` 顺序探测系统实际注册的服务名（兼容 HyperOS 4 等机型的懒加载 / 常驻双服务模式），等待服务就绪或 `sys.boot_completed=1` 且确认 `zygote`（含 `zygote_secondary`）已完成 `CLONE_NEWNS` 命名空间隔离后，执行一次毫秒级瞬态注入：`ctl.stop <svc>` -> 将 `/dev/pabl_ota/pabl_ue_shim` 临时 bind-mount 至 `/system/bin/update_engine` -> `ctl.start <svc>`（`sepolicy.rule` 同时放行 `su` 与 `ksu` 守护进程域的 Unix socket 连接）。`pabl_ue_shim` 启动即调用 `unshare(CLONE_NEWNS)` 并发起 `PREPARE_NS <pid>`；`pabld` 通过 `setns()` 进入该私有命名空间，先调用 `umount2("/system/bin/update_engine", MNT_DETACH)` 揭掉顶层 shim 以露出底层原厂二进制，再以只读多 `lowerdir` OverlayFS（`lowerdir=/dev/pabl_ota/lib64_layer:/system/lib64`）将 `libpabl_ue_hook.so` 仅暴露给该私有命名空间，并用 `tmpfs` 接管 `/dev/block/by-name` 与动态探测到的平台 `*.ufshc/by-name`（如 `/dev/block/bootdevice/by-name` 目标目录）指向影子 loop（其余目标分区全部直通真实物理分区）。对于使用 `LazyServiceRegistrar` 的 `update_engine_lazy` 服务，`libpabl_ue_hook.so` 会在初次获取单例时自动调用 `LazyServiceRegistrar::forcePersist(true)` 防止无客户端时自动退出导致失去钩子或与系统更新触发产生竞态。`PREPARE_NS` 返回或超时后，`pabld` 立即在全局命名空间无条件卸载 `/system/bin/update_engine` 临时挂载，从而做到全局 `/proc/self/mountinfo` 零残留（不依赖 `try_umount` 或 SUSFS，也不牵连 `modules.img` 与 `/data` 卸载耗时）；同时通过 `pidfd_open` 监控 `update_engine` 进程存活，运行期意外退出时自动重注。
5. 整个下载、校验与写入期间，磁盘上当前活动槽的 `boot`、`abl`、`xbl` 与 LUN4 GPT 保持一字节未动；OTA 中途任意时刻断电或取消，设备均可无损回到当前系统。

### 2. Fail-Closed 切槽拦截、事件插件与自动迁移流水线

OTA 开始解析 manifest、读写分区之前，`libpabl_ue_hook.so` 会同步拦截 `BpBootControl::setSlotAsUnbootable(target_slot)` 并发起 `PRE_OTA <target_slot>`，触发 `ota_pre_start` 同步门禁插件（供需要前置复原物理分区的下游插件使用；推荐使用只读影子注册替代物理复原）。

`update_engine` 完成全部目标分区写入与 SHA-256 校验后，在发布“已更新，需要重启”状态前会调用 AIDL 接口 `BpBootControl::setActiveBootSlot(target_slot)`。`libpabl_ue_hook.so` 同步拦截该调用并向 `pabld` 发起 `MIGRATE <target_slot>`：

1. 预检 `/data/adb/pabl_ota/pinned/` 下全部固定启动链镜像（`abl.img`、`xbl.img`）的完整性、`.sha256` 校验与目标分区尺寸匹配性，并调度 `ota_pre_migrate` 同步门禁插件（由内置 `ksud_init_boot` 插件执行 `ksud` 路径与 KMI 预检）。
2. 检查每个已配置 GPT 洞的实时内容；若内容被本次 OTA 修改，则重新按锚点分区解析并校验 LUN4 整盘设备（且要求与启动时一致）后写回对应 LBA 并回读校验 SHA-256。
3. 从新写入的目标分区原子备份纯净原厂 `abl_<target>`、`xbl_<target>` 到 `/data/adb/pabl_ota/stock/slot_<target>/`（连同 `.sha256`），供下一次增量 OTA diff 使用。
4. 将新槽原厂 `boot_<target>` 暂存后校验其 1032 字节 OEM AVB 公钥与当前活动槽一致（防止不同签名密钥导致 `/data` FBE 解密失败），连同当前活动槽（或 `pinned/pabl_fb.img`）的 PABL-FB 前端封装为无损 `TrailingBoot` 格式写回 `boot_<target>`，并完成 CRC32 与重建 SHA-256 双重回读验证。
5. 动态解析 `readlink -f /dev/block/by-name/<part>_<target>`（自动清理并恢复 `force_ro` 与 `BLKROSET` 只读标志），回填 `/data/adb/pabl_ota/pinned/` 中经验证可用的镜像（如 `abl.img`、`xbl.img` 以及用户自选的 `recovery.img`，小于分区尺寸时末尾补零并校验全盘写回），写后回读校验 SHA-256。
6. 调度 `ota_post_migrate` 同步门禁插件：内置 `ksud_init_boot` 插件先备份目标槽原厂 `init_boot_<target>` 至 `/data/adb/pabl_ota/stock/slot_<target>/init_boot.img`，再通过 `pabld block-exec-rw` 在受保护的可写窗口中执行 `ksud boot-patch --ota --kmi <kmi> --flash`；其余下游或用户插件（如 `dtbo` 动态修补插件）按优先级顺序依次执行，任一 `fail_closed` 插件报错即中止切槽并触发 `ota_migrate_failed` 供前置插件回滚。
7. 仅当以上步骤全部成功时，钩子才放行真正的 `setActiveBootSlot(target_slot)`，并在原厂切槽成功后异步发送 `POST_SWITCH` 触发 `ota_slot_switched`；在迁移结束或失败时，系统更新界面停留在完成阶段或直接报错中止切槽，不暴露重启入口且活动槽保持为旧槽。

> [!CAUTION]
> **切勿在未准备完整原厂基线与可用 NO_AVB `abl`/`xbl` 镜像的情况下强制修改槽位或跳过迁移校验；在未还原全套原厂签名镜像与原厂 GPT 前也严禁回锁 Bootloader，否则新旧槽均可能失去 NO_AVB 引导能力并触发无法启动。**

## `init_boot` 与 KernelSU 强绑定自动修补流程

由于 PABL-FB 占据 `boot` 分区前端并改写了原厂镜像头部结构，KernelSU App 的图形界面无法从 `boot` 自动识别 KMI，因此无法直接靠图形向导完成“安装到另一个槽位”。模块默认启用强制绑定步骤 `ksud_patch_ota=1`：

1. 自动识别目标 KMI（配置项 `ksud_kmi=auto` 时优先调用 `ksud boot-info current-kmi`，回退解析 `uname -r`，如 `android15-6.6`；也可在 `config.conf` 中手动指定）。
2. 在迁移末尾（切槽前）先将新写入的纯净原厂 `init_boot_<target>` 归档至 `/data/adb/pabl_ota/stock/slot_<target>/init_boot.img`（供后续增量 OTA 挂出只读影子参与块级 diff），再清除 `BLKROSET` 只读锁并切换到可写工作目录执行 `ksud boot-patch --ota --kmi <kmi> --flash`，并将完整日志记录到 `/data/adb/pabl_ota/logs/ksud_patch.log`。
3. 该步骤同样遵循 fail-closed：若 `ksud` 缺失、KMI 无法判定或修补刷写任一环节失败，迁移会立即中止并拦截切槽。迁移全部成功后即可直接点击系统更新重启，无需再手动进 KernelSU App 选槽修补。

若某次升级暂不希望自动注入 KernelSU，可在 `/data/adb/pabl_ota/config.conf`、CLI（`pabld config-set --ksud-patch-ota 0`）或 WebUI 中关闭 `ksud_patch_ota`。

针对首次安装前已用 KernelSU 修补过当前槽 `init_boot`、尚未保存原厂 `init_boot` 的情况，模块默认开启 `ksud_restore_init_boot=1`：

1. 守护进程启动或执行 `pabld restore-init-boot` 时，先把当前物理 `init_boot_<active>` 拷贝至临时工作文件，再调用 `ksud boot-restore` 从内嵌备份还原出纯净原厂 `init_boot` 镜像（全程不改写物理 `init_boot` 分区、不丢失当前 Root）。
2. 将校验通过的原厂镜像按分区尺寸补零对齐后保存至 `/data/adb/pabl_ota/stock/slot_<active>/init_boot.img` 并挂出只读影子，直接满足下一次增量 OTA diff 条件。

## 第三方 Recovery 等可选分区固定与还原

模块默认仅固定 `abl,xbl`（`pinned_partitions=abl,xbl`）；若设备具备独立 `recovery_a` / `recovery_b` 分区（如 TB522FU）且希望在增量或全量 OTA 后自动保留 TWRP / OrangeFox 等第三方 Recovery，可通过 CLI 或 WebUI 将 `recovery` 加入 `pinned_partitions`：

```sh
/data/adb/modules/pabl_ota_bridge/bin/pabld config-set --pinned-partitions abl,xbl,recovery
```

- 生效前提与空间占用：启用 `recovery` 固定前需先刷入第三方 Recovery 并确认设备存在 `recovery_a` / `recovery_b`；`pinned/recovery.img` 与双槽 `stock/slot_*/recovery.img` 合计约占用 200~300 MiB `/data` 空间。
- 增量基线导入：若当前已刷入第三方 Recovery 并需要立即接收增量 OTA，可使用 `pabld init-baseline --stock-recovery <stock_recovery.img>`（或通用参数 `--stock-part <name> <path>`、`--pinned-part <name> <path>`）导入对应系统版本的原厂 `recovery.img`（自动按分区大小补零对齐并热重载影子）；若后续先执行一次全量 OTA，系统亦会自动归档目标槽原厂 `recovery` 并回填 `pinned/recovery.img`。
- 不再需要保留第三方 Recovery 时，可随时通过 `pabld config-set --pinned-partitions abl,xbl`（或 WebUI 取消勾选并保存重载）移出列表。

## 构建模块与 Day-0 基线导入

### 1. 在 WSL2 中编译打包模块

需准备 Android NDK r29（默认路径 `/home/user/ndk/android-ndk-r29`），在仓库执行：

```bash
bash android_ota/build_module.sh
```

构建产物输出至 `android_ota/output/pabl_ota_bridge.zip`，可通过 KernelSU 管理器直接刷入。安装阶段采用两层判定：

- OTA 忙碌门禁（拒绝一切安装）：`customize.sh` 在创建目录或运行 `capture-pinned` 前首先调用 `pabld ota-check`，当检测到正在执行 `MIGRATE`、本次开机已完成 OTA 等待重启（`/data/misc/update_engine/prefs/update-completed-on-boot-id` 等于 `/proc/sys/kernel/random/boot_id`）、存在未刷回的脏 GPT 洞，或 `update_engine` 正打开 `/dev/block/*` 设备 / 存在活跃子进程时，直接通过 `abort` 拒绝安装（不依赖可能跨重启残留的断点文件，避免 OTA 失败或取消后锁死升级）。
- 条件热安装（免重启生效）：模块使用递增整数 `archVer`（位于 `module.prop` 与运行态 `/dev/pabl_ota/arch_ver`）标记架构兼容性。当管理器支持热安装（`KSU_HAS_HOT_INSTALL=true`）、非首次安装且模块未处于禁用/待卸载/待更新状态、当前开机 `/dev/pabl_ota/pabld.sock` 活跃、`archVer` 在运行态/已安装版/新包三者完全一致，且 `sepolicy.rule` 与已安装版本字节一致时，`customize.sh` 会请求 KernelSU 热安装并执行 `hotinstall.sh`：先停止旧 `pabld`（`stop-daemon`）并停止当前 `update_engine*` 服务以卸载旧私有 OverlayFS 与 `by-name` tmpfs，再原子替换 `/dev/pabl_ota/` 下的二进制与 `arch_ver`，后台拉起新 `pabld daemon --force-reinject` 并等待 `wait-ready --require-hook` 就绪后补跑 `update-prop` 与 `sync-rtc-anchor`；其余情况（首次安装、`archVer` 变更、`sepolicy.rule` 变更或管理器不支持热安装）自动回退为冷安装重启生效。

### 2. Day-0 部署顺序与基线管理

按真实装机顺序，用户通常已经刷入 PABL-FB 与可用 NO_AVB `abl`/`xbl` 并开机进入 Android，随后安装 `pabl_ota_bridge.zip`：

1. 安装模块时，`customize.sh` 会自动执行 `pabld capture-pinned`（守护进程启动时亦会兜底执行），直接从当前已成功启动的活动槽位抓取可工作的 NO_AVB `abl`/`xbl` 存入 `/data/adb/pabl_ota/pinned/`（带 `.sha256` 与 `pinned.meta`）。此步骤不会触碰 `stock/` 目录，因此绝不会污染基线。
2. 此时全量 OTA 已立即就绪；针对增量 OTA，请根据手头是否保留当前系统版本的纯净原厂镜像选择对应路径：

路径 A：手头保留当前系统版本未修改的原厂 `abl`/`xbl`（可立即支持增量 OTA）

通过 `init-baseline` 导入纯净原厂基线（`--slot` 省略时自动识别当前活动槽；`pinned/` 已有时无需重复传入 `--pinned-*`；若当前槽位仍为旧版 `LEGACY_V1` 尾随容器，可先刷入新版 PABL-FB 并重刷一次 `kernel_boot`，或附带 `--stock-boot`）：

```sh
/data/adb/modules/pabl_ota_bridge/bin/pabld init-baseline \
  --stock-abl /data/local/tmp/stock_abl_b.img \
  --stock-xbl /data/local/tmp/stock_xbl_b.img \
  --stock-boot /data/local/tmp/stock_boot_b.img
```

路径 B：当前版本已预先替换 `abl`/`xbl` 且未留存当前版本的纯净原厂备份（先全量自愈）

无需执行 `init-baseline`，切勿将已替换的现役 `/dev/block/by-name/abl_<active>` 或 `xbl_<active>` 导入 `stock/`（`pabld` 内置脏基线拦截会主动拒绝任何与 `pinned/` 或现役已替换分区哈希一致的输入以及 `/dev/block/` 设备路径；仅当确认旧版系统原厂 `abl`/`xbl` 原生支持 NO_AVB 时才可显式附加 `--stock-is-native-noavb`）。直接执行一次全量 OTA，`pabld` 会在迁移期间自动归档新槽纯净原厂 `abl`/`xbl` 并写入 `baseline.meta`（`state=CLEAN`）及无损 `LOSSLESS_V2` 尾随 `boot`，自此后续全部增量 OTA 即可全自动正常进行。

可通过以下命令随时检查基线纯净状态、当前活动槽 `boot` 容器状态以及全量/增量 OTA 就绪度：

```sh
/data/adb/modules/pabl_ota_bridge/bin/pabld status
/data/adb/modules/pabl_ota_bridge/bin/pabld verify-boot /dev/block/by-name/boot_b
```

常用运行日志、状态反馈与 CLI 管理：

- 动态模块描述：`pabld` 会在安装、启动、基线变更以及 OTA 迁移成功/失败时自动原子更新 `/data/adb/modules/pabl_ota_bridge/module.prop` 的 `description=` 行，在 KernelSU 管理器模块列表直接展示实时状态（如 `[Status: Baseline ✅ | Pinned ✅]`、`[Status: Baseline ❌ | Pinned ✅, apply full OTA or init-baseline first]` 或 `[Status: ERROR ❌, boot signature mismatch!]`）。
- 手动刷新与错误清理：可执行 `pabld update-prop` 立即重新计算描述状态；若需清除持久化错误提示（`/data/adb/pabl_ota/last_error.txt`），可执行 `pabld clear-error`。
- 启动与守护进程日志：`/data/adb/pabl_ota/logs/pabld.log`、`/data/adb/pabl_ota/logs/service.log`、`/data/adb/pabl_ota/logs/ksud_patch.log`、`/data/adb/pabl_ota/logs/ksud_restore.log`
- 最近一次迁移与错误摘要：`/data/adb/pabl_ota/last_migration.txt`、`/data/adb/pabl_ota/last_error.txt`
- 策略配置文件：`/data/adb/pabl_ota/config.conf`（支持调整 `pinned_partitions`、`check_oem_pubkey`、`use_pinned_pabl_fb`、`ksud_restore_init_boot`、`ksud_patch_ota`、`ksud_kmi`、`update_manifest_url`、`device_id` 与 `gpt_holes`）

## 模块自更新、极简 WebUI 与 `misc+0x2000` 更新联动

模块通过 `module.prop` 中的 `updateJson` 对接 KernelSU 原生更新检查，并内置极简单页 WebUI（`webroot/index.html`，无 `action.sh`），通过 `ksu.exec()` 调用 `pabld` 管理模块与 PABL-FB 的版本检测及状态同步：

- 统一多设备清单 `update.json`（`schemaVersion: 2`）：仓库根目录 `update.json` 保留 KernelSU 标准字段（`version`、`versionCode`、`zipUrl`、`changelog`）及向后兼容的顶层 `pabl_fb` 对象，同时支持 `"devices"` 映射表（按 `<soc>/<device>` 键名存放各机型 `version`、`versionCode`、`imgUrl`、`sha256`、`changelog` 与 `"aliases"` 别名列表）。模块与 PABL-FB 的整数版本号（`versionCode`）均由 `git rev-list --count HEAD` 生成，版本名读取根目录 `VERSION`（格式 `vx.y.z[-rc1|-rc2|-dev|-beta]`）；`scripts/generate_update_json.py` 支持 `--device-spec` 与可重复 `--device-entry` 生成多设备清单。
- WebUI 功能（KernelSU 管理器内打开）：
  - 设备识别与防跨机型误刷：启动时通过单次 `pabld webui-init --json` 合并获取状态与策略配置（减少 `ksu.exec()` 串行排队，并对 mtime 有效的 `.sha256` 侧车缓存免重算；若旧版守护进程尚未支持则自动回退至分步读取），从 `effective_device`、`device_model` 与 `gpt_hole_count` 识别机型；当远端 `update.json` 携带 `"devices"` 映射时，WebUI 按设备标识与 `aliases` 精确匹配对应机型条目，若无匹配项则主动拦截在线刷入按钮并提示不匹配。
  - 支持多语言国际化与实时语言切换：由 `webroot/i18n.js` 按需加载拆分在 `webroot/locales/` 下的独立语言包（`en.js`、`zh-CN.js`），启动时按 `?lang=`、已保存偏好与浏览器语言自动选择默认语言，并支持通过页面右上角语言选择器实时切换及 `localStorage` 持久化。
  - 读取并展示当前模块版本、正在运行的 PABL-FB 版本（来自 `ro.boot.pabl_fb.ver_code` / `ro.boot.pabl_fb.ver_name`，或 `/proc/bootconfig` / `/proc/cmdline`）、当前 `Primary Boot OS`（`misc+0x1000`）以及 `misc` 分区偏移 `0x2000` 处保存的更新提示状态。
  - 提供一键 `Reboot to PABL-FB` 按钮（当活动槽位宿主有效 PABL-FB 时可用）：向 `misc+0x1000` 写入一次性停留菜单标志（`OneShotAction = 1`），保留用户原有的 `Primary Boot OS`、屏幕日志与早期内核日志设置不变，并立即重启进入 PABL-FB 菜单。
  - 支持在界面编辑并保存 `update_manifest_url`（默认指向仓库 `main` 分支 `update.json`），优先通过 WebView `fetch()` 拉取远端清单并在失败时自动回退至 `pabld fetch-url --stdout`（绕过自定义更新源的 CORS 限制），比对模块与 PABL-FB 更新并将结果写入 `misc+0x2000`（`PABL_UPDATE_HINT`）。
  - 支持在系统内直接就地刷入 PABL-FB 前段（自动探测并刷入所有包含有效 PABL-FB 魔数的 `boot_a`/`boot_b` 槽位，先写非活动槽再写活动槽，严格保留 `0x7FF000` `PABT` 元数据与尾随 Android 内核，并在完成后自动更新 `/data/adb/pabl_ota/pinned/pabl_fb.img` 及 `.sha256`）：
    - 在线下载更新（`update.json`）：强制要求 `pabl_fb.sha256` 为有效 64 位 SHA-256 十六进制串；由根权限 `pabld fetch-url` 直接流式下载至暂存区（彻底绕过 Android WebView 对 GitHub Release 重定向到 `release-assets.githubusercontent.com` 的 CORS 拦截），并在用户配置了 GitHub 反代前缀的 `update_manifest_url`（如 `https://gh-proxy.com/https://raw.githubusercontent.com/...`）时自动继承该前缀优先尝试代理地址、失败后回退至原始地址。仅在检测到旧版 `pabld` 不支持 `fetch-url` 或存在 WebView 专属网络环境时才回退至浏览器 `fetch()`。
    - 统一本地镜像选择与快速上传：将内置本机文件浏览弹窗、SAF 文件选择与设备路径输入框整合为统一控件；点击「浏览本机」直接调用 `pabld list-dir` 单层读取 `/data/media/0`（绕过 Android FUSE，默认仅显示目录与 `.img` 文件且零全盘搜索），点选后获得精确路径并秒级零拷贝直读；另保留「SAF 文件」入口用于网盘或跨应用文件，直接通过 `stage-b64 --begin-stdin/--append-stdin` 大块流式上传（兼容旧版 `pabld` 的 argv 分片回退）。对输入镜像执行 BootImg v3/v4 头、`PurePayloadEnd <= 0x7FF000`、零填充尾部、BootShim `ARMd`（`+0x38`）、UEFI `_FVH`（`+0x98`）及完整 gzip 流校验后刷入。
  - 支持在界面配置 OTA 策略与 Root / Recovery 选项（保存后自动通知守护进程热重载并重新接管 `update_engine` 私有命名空间，免重启生效）：
    - 分区还原 / 固定列表（`pinned_partitions`）：默认仅勾选 `abl`、`xbl`，提供 `recovery` 快捷复选框（显示设备探测状态）与附加自定义分区输入栏，展示各分区 `pinned/` 与 `stock/` 就绪状态，并支持一键从当前活动槽抓取固定分区。
    - `ksud` 还原 `init_boot`（`ksud_restore_init_boot`）：控制缺失时是否自动导出原厂 `init_boot` 到只读影子基线，并提供“立即导出原厂 `init_boot` 到影子基线”按钮（纯影子导出，不刷写物理分区、不移除 Root）。
    - 自动修补目标插槽保留 Root（`ksud_patch_ota` 与 `ksud_kmi`）：控制切槽前是否自动调用 `ksud` 修补目标槽位及可选 KMI 覆盖。
    - 镜像导入面板：与 PABL-FB 刷入复用同一套统一文件选择控件（内置本机文件浏览秒级导入、手动输入路径以及最大 128 MiB 的 SAF stdin 流式上传），直接导入纯净原厂 `init_boot`（写入 `stock/slot_<active>/init_boot.img`）、第三方 Recovery（写入 `pinned/recovery.img`，无需活动槽已刷入第三方 Recovery）以及原厂 `recovery`/`abl`/`xbl` 基线；导入过程自动附加 `--no-capture` 防止误抓现役分区覆盖 `pinned/`。
  - 首次打开软件声明弹窗：首次打开 WebUI 时自动弹出带 10 秒倒计时的软件与非商业许可声明弹窗（支持弹窗内中/英实时切换，倒计时结束前禁止关闭或点击遮罩/ESC 跳过），明确向用户提示 `LICENSE` 中的反付费获取、反二次打包分发与反付费代刷/商业预装条款；确认关闭后将确认状态持久化至 `localStorage`，后续可随时通过页面底部的“查看软件声明”按钮重新查阅。
  - 页面顶部提供可关闭（状态持久化至 `localStorage`）的提示横幅：提醒用户无需在 KernelSU 管理器内点击“恢复原厂镜像 / 卸载”（即使点击也不会破坏功能）；该横幅受 `ksud_restore_init_boot` 配置门控，仅在配置已加载且开启 `ksud` 还原功能时展示，关闭时自动隐藏。
  - 支持刷新 `pabld status`（原手动 `misc+0x2000` 提示控制板块已从 WebUI 移除，调试与脚本场景仍保留 `pabld update-hint-*` CLI 子命令），并提供“插件与事件钩子”管理卡片：支持通过统一文件选择器一键安装 `.zip` 插件包（自动校验 `pabl-fb-ota-plugin.prop`、设权、非交互执行 `customize.sh` 并热重载）、卸载或还原用户覆盖插件、查看来源/订阅事件/运行态、一键启停，以及通过声明式表单（`settings.schema.json`）或沙箱 `<iframe srcdoc>` 自定义页（`web/index.html` + `PablPluginBridge`）管理各插件配置。
- 新增 `pabld` 策略管理、更新联动与刷入子命令：
  - `pabld webui-init [--json] [--config-file <path>] [--misc-file <path>]`：在单次调用中合并输出 WebUI 所需的 `state` 与 `config` JSON 对象。
  - `pabld list-dir [--json] [--all] [path]`：单层高速列目录（在 `/data/media/0` 存在时绕过 Android FUSE 直读底层文件系统并映射回 `/storage/emulated/0/...`），默认仅返回非隐藏目录与 `.img` 文件（利用 `d_type` 在 `stat()` 前过滤无关文件），供 WebUI 内置文件浏览弹窗使用。
  - `pabld config-get [--json] [--config-file <path>]`：读取当前策略配置、`pinned/` 与 `stock/` 状态、设备可用预设分区及 `init_boot` 只读影子状态。
  - `pabld config-set [--pinned-partitions <csv|none>] [--ksud-restore-init-boot <0|1>] [--ksud-patch-ota <0|1>] [--ksud-kmi <auto|kmi>] [--manifest-url <url>] [--no-reload] [--skip-part-check]`：校验并原子写入 `config.conf`，默认自动抓取新增固定分区并向守护进程发送热重载指令。
  - `pabld restore-init-boot [--force] [--no-reload]`：将当前活动槽物理 `init_boot` 复制至临时文件并调用 `ksud boot-restore` 无损导出纯净原厂镜像至 `stock/slot_<active>/init_boot.img`，随后热重载只读影子。
  - `pabld reload`：向运行中的 `pabld` 守护进程发送 `RELOAD` 指令，重新加载配置、刷新影子 loop 设备并重新接管 `update_engine` 私有命名空间。
  - `pabld update-hint-get [--json] [--misc-file <path>]`：读取当前运行版本、模块版本、双槽 PABL-FB 状态、`pinned/pabl_fb.img` 哈希、`misc+0x1000` 的 `Primary Boot OS` / 一次性标志状态与 `misc+0x2000` 提示状态。
  - `pabld reboot-pabl [--no-reboot] [--force] [--misc-file <path>]`：校验当前活动槽位包含有效 PABL-FB（可通过 `--force` 跳过）后，向 `misc+0x1000` 写入一次性 `PABL-FB` 停留标志（保留原有 `Primary Boot OS` 与日志开关），并触发系统重启进入 PABL-FB；传入 `--no-reboot` 时仅写入标志而不立即重启。运行中的 `pabld` 守护进程同时会自动拦截 `adb reboot pabl` / `adb shell reboot pabl` / `adb shell svc power reboot pabl` 属性触发同一一次性标志。
  - `pabld update-hint-set --pabl-code <u32> --pabl-name <str> [--mod-code <u32>] [--mod-name <str>] [--module-upd <0|1>] [--enabled <0|1>] [--reset-dismiss] [--misc-file <path>]`：在 `misc+0x2000` 写入带 IEEE CRC32 校验的更新提示并回读验证，不触碰 `0x0000` BCB、`0x1000` 启动配置及 `0x8000` Virtual A/B 区域。
  - `pabld update-hint-dismiss [--pabl-code <u32>] [--misc-file <path>]`：记录已忽略版本号，抑制 PABL-FB 重复提示直到出现更高版本。
  - `pabld update-hint-clear [--misc-file <path>]`：清零 `misc+0x2000` 更新提示结构体并回读验证。
  - `pabld config-set-url <url>`：校验并原子更新 `config.conf` 中的 `update_manifest_url`。
  - `pabld init-baseline [--slot a|b] [--stock-init-boot <path>] [--stock-recovery <path>] [--pinned-recovery <path>] [--stock-part <name> <path>] [--pinned-part <name> <path>] [--no-capture] [--no-reload]`：导入纯净原厂基线或第三方 `recovery` 镜像（校验 `ANDROID!` 头并按分区大小补零对齐，导入后自动触发热重载）。
  - `pabld stage-b64 [--target pabl|import|plugin] <--begin b64|--append b64|--begin-stdin|--append-stdin|--commit|--abort>`：供 WebUI 将浏览器下载或选取的 PABL-FB 镜像（`pabl`，上限 `0x7FF000`）、通用导入镜像（`import`，上限 128 MiB）或插件安装包（`plugin`，上限 32 MiB）分片暂存至 `/data/adb/pabl_ota/work/`（支持 stdin 通道传入 192 KiB 原始分片对应的 Base64，单次上限 4 MiB）。
  - `pabld flash-pabl <img_path> [--sha256 <64hex>] [--slot auto|a|b|ab]`：校验并就地更新存在 PABL-FB 的槽位前段（刷前备份旧前段、写后全量回读 SHA-256 校验、校验 `PABT` 完整性，异常自动回滚），完成后自动更新 `/data/adb/pabl_ota/pinned/pabl_fb.img` 并清理过期 `src_boot.meta`。
  - `pabld fetch-url <url> <--out <path>|--stdout> [--sha256 <64hex>] [--min-size <bytes>] [--max-size <bytes>] [--timeout <sec>] [--ca-file <path>] [--ca-dir <dir>] [--no-curl] [--json]`：通过系统 `curl`（优先）或内置 HTTP/1.1 + `dlopen` TLS（Android BoringSSL / Linux OpenSSL）引擎执行无 CORS 限制的 HTTP/HTTPS 下载，支持重定向、代理环境变量及 Android 全局代理读取、流式大小上限控制、可选 64 位 SHA-256 校验与临时文件原子落盘。
  - `pabld sync-rtc-anchor [--force] [--misc-file <path>]`：读取当前硬件 RTC 原始计数（`/sys/class/rtc/rtc0/since_epoch` 或 `/dev/rtc0`）、系统 UTC 时间与本地时区偏移，将其写入 `misc+0x2100`（`PABL_RTC_ANCHOR`，与 `+0x2000` 更新提示互不干扰）。该操作会在 `service.sh` 检测到 `sys.boot_completed=1` 以及 `pabld` 收到关机/重启触发退出前自动执行；当未传 `--force` 且已有有效锚点的推算偏差不超过 60 秒且时区未变时自动跳过写入，以减少对 `misc` 闪存的无效擦写。
  - `pabld ota-check [--sock <path>] [--ue-pid <pid>] [--proc-root <dir>] [--boot-id-file <path>] [--completed-boot-id-file <path>] [--no-daemon]`：检测当前是否存在进行中或待重启的 OTA（空闲返回 `0` 与 `OK idle`，忙碌返回 `2` 与 `BUSY <reason>`），供 `customize.sh` 安装门禁与排障使用。
  - `pabld stop-daemon [--sock <path>] [--pid-file <path>] [--timeout-ms <ms>]`：向运行中的 `pabld` 发送 `SHUTDOWN`（不置位 `misc+0x1000` 一次性重启标志）并校验 PID 退出，供 `hotinstall.sh` 热切换使用。
  - `pabld wait-ready [--sock <path>] [--timeout-ms <ms>] [--require-hook]`：轮询 `UE_STATUS` 直至影子设备（以及可选的 `update_engine` 钩子）就绪。
  - `pabld daemon [--force-reinject] [--ue-service <svc>]`：启动守护进程；热安装时传入 `--force-reinject` 强制重新注入 `update_engine` 私有命名空间，并通过 `--ue-service` 指定已探测到的服务名（`update_engine` / `update_engine_resident` / `update_engine_lazy`）。
  - 插件、配置、通知与块设备辅助原语：`pabld plugins <list [--json]|install <zip_path>|remove <id>|enable <id>|disable <id>|config-get <id> [--json]|config-set <id> ...|web-read <id>|trigger <event>>`、`pabld notify`、`pabld report`、`pabld heartbeat`、`pabld shadow-add`、`pabld plugin-meta`、`pabld block-backup`、`pabld block-write`、`pabld block-exec-rw` 与 `pabld notify-boot-completed`，详见 [OTA Bridge 事件总线与插件架构规范](ota-plugin-architecture.md)。
