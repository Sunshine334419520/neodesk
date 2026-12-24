# ADR-0013：设备身份（Phase 1：持久化随机 device_id）

- 日期：2026-12-24
- 状态：已接受

## 背景

v0 的 Host 身份（`host_id`）此前是临时值或命令行参数，每次启动可能变化；Controller/信令无法把“这台设备”当作稳定对象。需要稳定设备身份，同时保持无账号、自托管、隐私友好。

## 决策

1. **不使用硬件信息作为主身份**：硬件序列号、MAC、MachineGuid、IOPlatformUUID 等存在隐私、权限、可伪造以及虚拟机模板克隆冲突问题。
2. **本地 CSPRNG 生成 120-bit 随机 `device_id`**：首次启动生成 15 字节随机值，编码为 `nd1-` + 24 位 Crockford Base32（6 组 4 位，共 33 字符）。不依赖网络或服务器，不泄露硬件事实。
3. **独立身份文件**：由 hostd 拥有（实现位于 `src/hostd/identity.*` 并编入 `neodesk_hostd`）并持久化在 `identity.json`（macOS `~/Library/Application Support/NeoDesk/identity.json`，Windows `%APPDATA%\NeoDesk\identity.json`，Linux `$XDG_CONFIG_HOME/neodesk/identity.json`），支持 `NEODESK_IDENTITY_PATH` 与 `--identity` 覆盖；与 UI 可编辑的 `config.json` 分离。原子写入，POSIX `0600`。缺失时自动创建，非法内容报错不覆盖。
4. **设备名**：首次创建时默认取机器名；`--host-name` 仅作运行时调试覆盖，不写回身份文件。
5. **仅实现 Phase 1**：Phase 2（Ed25519 密钥对、公钥派生 ID、签名/指纹验证、OS 密钥链）后续再做；身份文件带 `schema_version` 便于演进。

## 影响

- hostd 启动时加载身份，默认以持久 `device_id`/`device_name` 作为 `host_id`/`host_name` 注册信令与展示；IPC 状态快照包含二者，Settings 诊断可见。
- 删除身份文件会生成新的设备身份（等同于新设备）；暂时没有自动迁移/重置 UI。
- 该 ID 目前只是稳定标识，不是可验证身份（可被本机/服务器侧伪造注册），安全性由 Phase 2 补足。

## 待办 / 未决

- Phase 2：密钥对与签名验证、设备 ID 从公钥派生、Controller 指纹确认。
- 设备名修改与“重置设备身份”的 UI/API。
