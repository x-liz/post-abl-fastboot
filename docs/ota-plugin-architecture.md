# OTA Bridge 事件总线与插件架构规范

[返回 README](../README.md) | [Android 层 OTA 兼容与自动迁移方案](android-ota-bridge.md)

本文档定义 `pabld` 的事件驱动短生命周期插件与钩子架构，说明插件目录布局、叠加覆盖规则、全生命周期事件、双向控制通道协议（`PABL_CTL_FD` 与 `pabld.sock`）、内置插件自举实现以及下游动态修补插件（如 `dtbo` 解除电池锁容）的开发方法。

## 架构定位与安全边界

`pabld` 负责监听全部系统与 OTA 生命周期事件，维护 `update_engine` 私有命名空间、核心只读影子及 fail-closed 切槽保护。用户或下游维护者无需修改 `pabld` 源码，只需在本模块目录或用户数据目录中放入遵循规范的脚本或原生 AArch64 二进制，即可接入自定义逻辑：

- 短生命周期执行模型：所有插件仅在对应事件发生时由 `pabld` 按序 `fork+exec` 拉起，执行完毕立即退出；进程组隔离（`setpgid`）确保超时回收不遗留后台进程，不长期占用内存或 `/data` / `modules.img` 文件句柄，保持零 `system/`、零全局挂载残留与无冲突关机卸载特性。
- 核心保护边界不可绕过：`boot` 无损 `TrailingBoot` 迁移、OEM AVB 公钥一致性校验、LUN4 GPT 洞校验与回写、`pinned_partitions` 核心分区校验由 `pabld` 内置执行；插件注册只读影子时无法覆盖 `boot`、`abl`、`xbl`、`xbl_config` 或已配置的固定分区与 GPT 洞。
- 权限校验门禁：插件目录及入口文件不可为越出插件目录的符号链接，必须具备可执行权限且禁止组/其他用户写权限（`(mode & 0022) == 0`）；Android 运行态强制要求属主为 `root`（`uid=0`）。

> [!CAUTION]
> **切勿在自定义插件中盲目使用 `--allow-active-slot` 覆盖当前活动槽的引导关键分区（如 `boot`、`abl`、`xbl`），或在未验证镜像完整性的情况下放行 `fail_open` 策略；错误的物理分区写入可能导致设备无法启动。**

## 目录布局与双目录叠加规则

系统从以下两个插件根目录按 `<plugin_id>` 合并发现插件，并结合独立覆写目录与数据目录隔离代码与状态：

- 模块内置目录：`/data/adb/modules/pabl_ota_bridge/plugins/<plugin_id>/`（随模块 ZIP 分发，下游打包可直接内置插件，不含 `system/`）。
- 用户持久化插件目录：`/data/adb/pabl_ota/plugins/<plugin_id>/`（模块升级不丢失；若与模块内置插件同名，整目录覆盖内置实现，来源标记为 `user_override`）。
- 轻量级策略覆写目录：`/data/adb/pabl_ota/plugin_overrides/<plugin_id>.conf`（始终最后叠加，仅保存 `enabled`、`failure_policy`、`allow_degrade`、`timeout_sec`、`priority` 等覆写项，避免用户仅为禁用内置插件而复制整个代码目录）。
- 插件持久化数据目录：`/data/adb/pabl_ota/plugin_data/<plugin_id>/`（每个插件专属工作与备份目录，模块升级保留）。
- 插件日志目录：`/data/adb/pabl_ota/logs/plugins/<plugin_id>.log`（`pabld` 自动归档插件 `stdout`/`stderr`，超过 512 KiB 自动轮转至 `.old`）。
- 纯内存运行态快照：`/dev/pabl_ota/plugin_state/<plugin_id>.state`（本次开机记录最近状态、事件名、错误码、提示语与自定义键值元数据）。

## `plugin.conf` 清单规范

`<plugin_id>` 必须匹配 `^[a-z0-9][a-z0-9_-]{0,47}$`。插件目录根目录需提供纯 LF 换行的 `plugin.conf`（`key=value` 格式）：

```ini
api_version=1
name=KernelSU init_boot Auto-Patch
version=1.0.0
description=Auto-export stock init_boot RO shadow and patch target slot via ksud before slot switch
enabled=1
priority=100
events=shadow_prepare,ota_pre_migrate,ota_post_migrate
entry=hook.sh
timeout_sec=60
failure_policy=fail_closed
allow_degrade=0
managed_partitions=init_boot
```

字段说明：

- `api_version`（必填）：协议版本，当前固定为 `1`。
- `name` / `version` / `description`（可选）：展示元数据。
- `enabled`（可选，默认 `1`）：启用开关，可被 `plugin_overrides/<id>.conf` 覆盖。
- `priority`（可选，默认 `500`）：范围 `0..999`，数值越小越先执行；相同优先级按 `plugin_id` 字典序执行。
- `events`（必填）：逗号分隔的订阅事件名列表。
- `entry`（可选，默认 `hook.sh`）：插件目录内相对路径，可为 `#!/system/bin/sh` 脚本或原生 AArch64 二进制，禁止 `..` 与绝对路径。
- `timeout_sec`（可选，默认 `30`）：单步超时（`1..90` 秒），受事件总预算上限裁剪。
- `failure_policy`（可选，默认 `fail_closed`）：同步门禁事件失败时 `fail_closed` 阻断流程，`fail_open` 仅记录告警并放行。
- `allow_degrade`（可选，默认 `1`）：是否允许插件通过 `warn + continue` 主动降级放行；设为 `0` 时任何降级请求均升格为阻断。
- `managed_partitions`（可选）：逗号分隔的分区基名（不含 `_a`/`_b`），用于阻止与 `pinned_partitions` 重复接管同一分区。

## 全生命周期事件与拦截机制

`libpabl_ue_hook.so` 除拦截 `BpBootControl::setActiveBootSlot`（OTA 结束切槽前，socket 超时 240 秒）外，同时拦截 `BpBootControl::setSlotAsUnbootable`（OTA 解析完 manifest、读取源分区和写入目标槽之前，socket 超时 180 秒），并在原厂 `setActiveBootSlot` 返回成功后发送短超时 `POST_SWITCH` 通知。

| 事件名 | 触发来源 | 模式 | 说明 |
| --- | --- | --- | --- |
| `shadow_prepare` | `pabld` 启动与 `RELOAD` 挂载影子阶段 | 同步有序 | 插件通过 `SHADOW_ADD` 注册额外只读影子分区 |
| `boot_completed` | `service.sh` / `hotinstall.sh` 触发 `BOOT_COMPLETED` | 异步有序 | 开机完成后执行检查或状态同步 |
| `config_reload` | `pabld reload` 完成后 | 异步有序 | 响应策略或插件开关热重载 |
| `ue_hook_ready` | `PREPARE_NS` 成功接管 `update_engine` | 异步有序 | 私有命名空间与钩子就绪通知 |
| `ota_pre_start` | 拦截 `setSlotAsUnbootable(target_slot)` -> `PRE_OTA` | 同步门禁 | OTA 开始前执行物理分区复原或前置校验（总预算 120 秒） |
| `ota_pre_migrate` | `MIGRATE` 入口、核心迁移之前 | 同步门禁 | 迁移前统一预检（如 `ksud` 与 KMI 预检） |
| `ota_post_migrate` | 核心迁移完成后、放行原厂切槽之前 | 同步门禁 | 备份新版目标槽分区并执行动态修补与刷写（总预算 150 秒） |
| `ota_slot_switched` | 原厂 `setActiveBootSlot` 成功返回后 -> `POST_SWITCH` | 异步有序 | 切槽成功后的收尾通知 |
| `ota_migrate_failed` | `MIGRATE` 任一步骤失败中止 | 有界同步（12 秒） | 传入失败阶段/插件/错误码，供前置插件执行清理或回滚 |
| `ota_reset` | `setActiveBootSlot(active_slot)`（OTA 取消或重置） | 异步有序 | 供在 `ota_pre_start` 改过物理分区的插件恢复状态 |
| `shutdown` | 关机/重启退出路径 | 短超时同步（2 秒） | 仅在存在订阅插件时执行快速落盘清理 |

## 双向控制通道协议与环境变量

`pabld` 在启动插件时创建专用匿名管道并绑定至写端文件描述符（默认 `PABL_CTL_FD=3`），与 `stdout`/`stderr` 日志完全隔离，防止脚本命令输出污染协议。每行一条指令（上限 1024 字节，单次事件最多 128 条，自动剥离控制字符防注入）：

- `REPORT level=<info|warn|error> action=<continue|abort> code=<CODE> msg=<TEXT>`：向 `pabld` 上报结构化日志、告警或失败原因；`abort` 在 `fail_closed` 同步门禁下阻断 OTA，并将 `[plugin:<id>] <code>: <msg>` 同步写入 `last_error.txt`、`module.prop` 与 `update_engine` Binder 错误返回。
- `HEARTBEAT stage=<TEXT>`：刷新当前插件看门狗超时（受事件总预算硬上限约束），避免耗时修补被误判卡死。
- `SHADOW_ADD part=<base> ctx=<ctx|auto> path=<abs_path>`：仅在 `shadow_prepare` 阶段有效，请求为 `<base>_<active>` 挂载只读 loop；镜像必须位于 `/data/adb/pabl_ota/` 内且不可覆盖核心保留分区。
- `META key=<k> val=<TEXT>`：记录运行态元数据至 `/dev/pabl_ota/plugin_state/<id>.state`，供 `pabld status` 与 WebUI 展示。
- `NOTIFY [tag=<tag>] title_b64=<b64>|title=<token> msg=<TEXT>`：请求 `pabld` 异步以 `shell`（`uid=2000`，失败时自动回退 `uid=0`）身份执行 `/system/bin/cmd notification post -t <title> -S messaging --conversation <MM-DD HH:MM> --message <sender>:<text> <tag> <title>` 发送低优先度系统通知（每事件最多 4 条、单次 3 秒进程组超时保护、`shutdown` 阶段与未完成开机前自动跳过，绝不阻塞 OTA 关键路径）。

若插件未发送 `REPORT` 就以非 `0` 退出，`pabld` 自动提取插件日志末行与退出码合成默认错误；若插件超时，`pabld` 向进程组发送 `SIGTERM`，2 秒后发送 `SIGKILL` 强制回收。

执行插件时自动注入以下环境变量：

- `PABL_API_VERSION`、`PABL_EVENT`、`PABL_TX_ID`、`PABL_CTL_FD`、`PABL_BIN`
- `PABL_MOD_DIR`、`PABL_DATA_DIR`、`PABL_RUN_DIR`
- `PABL_PLUGIN_ID`、`PABL_PLUGIN_DIR`、`PABL_PLUGIN_DATA_DIR`
- `PABL_ACTIVE_SLOT`（`a`/`b`）、`PABL_ACTIVE_SUFFIX`（`_a`/`_b`）、`PABL_TARGET_SLOT`、`PABL_TARGET_SUFFIX`
- `PABL_BYNAME_DIR`（始终指向真实物理分区目录）、`PABL_DEVICE_KEY`
- 失败事件附加：`PABL_FAIL_STAGE`、`PABL_FAIL_PLUGIN`、`PABL_FAIL_CODE`、`PABL_FAIL_MSG`

## 辅助 CLI 原语与本地调试

插件脚本可直接调用 `$PABL_BIN` 提供的原子工具子命令，无需重复编写块设备只读锁、校验或 socket 代码：

- `pabld report --level <info|warn|error> [--action <continue|abort>] [--code <CODE>] [--plugin <id>] [--event <ev>] <msg>`：优先写入 `PABL_CTL_FD`，在钩子外调用时自动通过 `pabld.sock` 发送 `PLUGIN_REPORT`。
- `pabld heartbeat [stage]`：通过 `PABL_CTL_FD` 发送进度心跳。
- `pabld shadow-add --part <base> --file <path> [--ctx <selinux_ctx>]`：在 `shadow_prepare` 阶段注册只读影子分区。
- `pabld plugin-meta --key <k> --val <v>`：写入插件运行态元数据。
- `pabld block-backup --part <base> --slot <a|b|active|target> --out <path>`：原子读取真实物理分区并生成 `.sha256` 侧车。
- `pabld block-write --part <base> --slot <a|b|active|target> --in <path> [--sha256 <64hex>] [--pad-zero] [--allow-active-slot]`：自动解锁与恢复 `force_ro` / `BLKROSET`、按分区尺寸补零对齐并完成全量回读 SHA-256 校验（默认拒绝写入活动槽，仅在明确指定 `--allow-active-slot` 时放行）。
- `pabld block-exec-rw --part <base> --slot <a|b|active|target> [--allow-active-slot] -- <cmd> [args...]`：在受保护的可写窗口内运行外部工具（如 `ksud boot-patch`），无论成败均恢复分区只读保护。
- `pabld plugins list [--json]`、`pabld plugins enable|disable <id> [--no-reload]`、`pabld plugins trigger <event> [--plugin <id>] [--slot <a|b>] [--target-slot <a|b>]`：查看、启停或脱机触发单次事件调试插件。
- `pabld plugins install <zip_path> [--no-reload]`：校验插件 ZIP 中的 `pabl-fb-ota-plugin.prop` 标志文件与 `plugin.conf`，安全解压至 `/data/adb/pabl_ota/plugins/<id>/`（自动为 `customize.sh`、`entry`、`*.sh`、`exec_files` 与 ELF 二进制设置 `0755` 并规范化脚本换行），非交互执行 `customize.sh`（失败自动回滚）后触发热重载。
- `pabld plugins remove <id> [--purge-data] [--no-reload]`：移除用户安装的插件（若覆盖了内置插件则自动还原内置版本），可选清理对应插件数据并触发热重载。
- `pabld plugins config-get <id> [--json]`、`pabld plugins config-set <id> [--set KEY=VAL]... [--unset KEY]... [--no-reload]`：原子读写 `/data/adb/pabl_ota/plugin_data/<id>/settings.conf`（严格校验合法键名 `[A-Za-z_][A-Za-z0-9_]*` 并按 POSIX 单引号安全转义，供脚本 `. "$PDATA/settings.conf"` 直接加载而无命令注入风险）。
- `pabld plugins web-read <id> [--raw]`：安全校验并读取 `<plugin_dir>/web/index.html`（拒绝越出插件目录的符号链接，上限 256 KiB，默认输出 Base64 供 WebUI 无损加载）。
- `pabld notify [--title <title>] [--tag <tag>] [--uid <2000>] [--force] [--sync] <message...>`：在钩子内优先走 Control FD 异步发通知，在钩子外直接以 `shell`（`uid=2000`）身份通过 `execv("/system/bin/cmd", ...)` 发送低优先度 `MessagingStyle` 通知。

## 插件 ZIP 打包与一键安装规范

用户可通过 WebUI 插件卡片的统一安装入口（本机文件浏览 `.zip` 或系统文件选择器流式上传，上限 32 MiB）或 CLI 命令 `pabld plugins install <zip_path>` 一键安装插件包。安装流程按阶段实时输出英文进度日志（读取压缩包 → 校验 `pabl-fb-ota-plugin.prop` → 解压模块 → 复制内容到用户插件目录 → 非交互运行 `customize.sh` 并实时转发脚本输出 → 重载守护进程插件列表）；WebUI 优先通过 `ksu.spawn` 实时流式展示输出（若运行环境不支持 `ksu.spawn`，则自动回退至 `ksu.exec`）。

- 目录结构兼容：支持扁平根目录布局（`pabl-fb-ota-plugin.prop` 直接在 ZIP 根目录）或单层公共文件夹布局（如 `<plugin_id>/pabl-fb-ota-plugin.prop`，安装器自动剥离该公共前缀）；拒绝路径穿越（`..`、绝对路径、反斜杠）、符号链接条目、加密包与超限压缩包（单包上限 32 MiB、解压总上限 48 MiB、文件数上限 256）。
- `pabl-fb-ota-plugin.prop` 标志文件（必填，纯 `key=value`）：
  - `id=<plugin_id>`（必填，合法字符 `^[a-z0-9][a-z0-9_-]{0,47}$`）
  - `api_version=1`（必填，须等于 `1`）
  - `name` / `version` / `description`（可选）
  - `exec_files=<csv>`（可选，附加需要标记为 `0755` 的相对路径二进制列表；安装器同时会自动识别 `customize.sh`、`plugin.conf` 的 `entry`、`*.sh`、ELF 魔数与 `#!` 脚本头并赋予 `0755`，即使在 Windows 上打包丢失 UNIX 权限位也能正常执行）
  - `customize_timeout_sec=<5..120>`（可选，默认 90 秒）
- 安装期自举脚本 `customize.sh`（可选，位于插件根目录）：
  - 安装器强制赋予 `0755` 权限（`root:root`），自动规范化 CRLF 为 LF，并注入 `PABL_NONINTERACTIVE=1`、`PABL_INSTALL_MODE=1`、`PABL_PLUGIN_ID`、`PABL_PLUGIN_DIR`、`PABL_PLUGIN_DATA_DIR`、`PABL_DATA_DIR`、`PABL_BIN`、`PABL_ACTIVE_SLOT`、`PABL_BYNAME_DIR`、`PABL_DEVICE_KEY` 等环境变量。
  - 严禁任何交互操作：`stdin` 强制重定向至 `/dev/null`，禁止监听音量键或阻塞等待用户输入；全部可调选项应通过 `settings.schema.json` 或 `web/index.html` 在 WebUI 中提供。
  - 失败自动回滚：若 `customize.sh` 返回非 0 退出码或超时（进程组 `SIGTERM` -> `SIGKILL` 回收），首次安装将清理已解压目录，升级覆盖将自动还原旧版插件目录。

## 插件配置管理（声明式表单与沙箱自定义页）

为同时兼容 `$MODDIR/plugins/` 与 `/data/adb/pabl_ota/plugins/`（绕开 KernelSU `WebViewAssetLoader` 对外部目录及符号链接的路径沙箱限制），WebUI 提供双层插件配置承载能力：

- 声明式表单（`<plugin_dir>/settings.schema.json`，上限 64 KiB）：定义 `title`、`description` 与 `fields`（支持 `bool`、`select`、`text`、`number`、`file_path`），主 WebUI 点击「配置」即可自动渲染表单并复用本机文件浏览器，保存至插件专属 `settings.conf`。
- 沙箱自定义页面（`<plugin_dir>/web/index.html`，自包含单文件 HTML，上限 256 KiB）：主 WebUI 通过 `pabld plugins web-read <id>` 读取后载入 `<iframe sandbox="allow-scripts allow-forms allow-modals" srcdoc="...">` 弹层，并自动注入基于随机 nonce 的 `window.PablPluginBridge` 桥接对象（支持 `getInfo()`、`getConfig()`、`setConfig(kv)`、`trigger(event)`、`notify(title, body)`、`pickFile(showAll)`、`close()`），所有操作严格限定在当前 `plugin_id` 范围内。

## 内置插件自举与下游示例

- 官方内置插件 `ksud_init_boot`（位于模块 `plugins/ksud_init_boot/`）：接管 `init_boot` 只读影子导出（`shadow_prepare`）、`ksud` 与 KMI 预检（`ota_pre_migrate`）及目标槽备份与 `ksud boot-patch --ota --flash`（`ota_post_migrate`），完全兼容 `config.conf` 中既有的 `ksud_restore_init_boot`、`ksud_patch_ota` 与 `ksud_kmi` 配置项。
- 下游参考模板 `dtbo_battery_unlock`（位于仓库 `android_ota/examples/dtbo_battery_unlock/`）：完整示范两种 `dtbo` 兼容模式——只读影子无损模式（`DTBO_MODE=shadow`，推荐，不改动物理活动槽 `dtbo`）与物理复原模式（`DTBO_MODE=physical_restore`，在 `ota_pre_start` 复原物理 `dtbo_<active>`、在 `ota_post_migrate` 备份新版原厂 `dtbo_<target>` 并刷入解除电池锁容镜像，若 OTA 失败或取消则在 `ota_migrate_failed`/`ota_reset` 自动回滚）。
