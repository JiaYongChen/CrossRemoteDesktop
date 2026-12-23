---
name: 应用与 RDCP 版本管理
description: 发布版本由用户指定，内部技术版本按批次评估，编译序号取 Git 提交计数。Major 升级需单独确认。
metadata:
  node_type: memory
  type: project
  originSessionId: ae67bb09-0bd1-4511-b115-c10f077d6e44
  modified: 2026-12-18
---

# 应用版本与通信协议版本

**任何后续应用 Major 升级，都必须事先取得用户针对该次升级的明确手动确认。** 用户同意实施功能、修改协议、提交或推送，均不能代替大版本升级确认。本批修复已确认将内部技术版本升至 `5.0.1`。

## 应用版本

根目录 [Version.cmake](../../Version.cmake) 是两种版本的唯一配置来源。`ULTRADESKTOP_RELEASE_VERSION` 为发布版本（本批 `1.0.1`），仅按用户明确指定修改。`ULTRADESKTOP_INTERNAL_VERSION` 为内部技术版本（本批 `5.0.1`），由 `project(VERSION ...)`、`PROJECT_VERSION` 和 `APP_VERSION_STR` 传入应用与服务。Qt 应用版本保留三段技术版本，供握手和服务健康检查使用。

构建时通过 `git rev-list --count HEAD` 计算编译序号，生成构建目录下的 `generated/BuildVersion.h`。相同提交使用同一序号，切换 HEAD 后增量构建自动重新计算。缺少完整历史或序号超出版本字段范围时明确报错。关于窗口、命令行和日志分别展示发布版本和含编译序号的完整内部版本。Windows 可执行文件的 `ProductVersion` 使用发布版本，`FileVersion` 使用四段内部版本。登录组件 DLL 独立维护，无需随序号变更。

AI 按以下规则自动评估内部技术版本的变更，执行前仍遵守仓库确认要求。纯文档、纯测试或只调整发布版本都不触发技术版本递增。

| 分段 | 适用范围 | 递增方式 |
|------|----------|----------|
| Patch | 修复 Bug、性能优化、细节调整 | 第三段加一 |
| Minor | 新增功能、界面、设置或命令行参数 | 第二段加一，Patch 归零 |
| Major | 仅在重大架构升级或重大不兼容变化时提出 | 说明原因、影响和拟用版本，收到本次明确确认后才可将第一段加一，其余归零 |

同一批未发布的改动以最近一次发布为基准，合并评估，只递增一次。新增设置和修复 Bug 同批发布时升 Minor，不按文件、提交次数或构建次数累加。更新后同步检查 README、AGENTS 和相关文档的当前版本引用，保留历史记录中的实际版本。

## RDCP 远程通信

- 在 `src/common/network/Rdcp.h` 独立维护通信版本、能力与最低安全版本。该安全下限与当前应用版本用途不同，常规应用升级无需跟随提高下限。
- 协议号按实际互通性决定。兼容扩展使用可选能力位。原有数据格式或认证语义无法安全互通时，独立递增 RDCP 版本。改动 `ProtocolConstants.h`、`Protocol.h`、`MessageCodec.cpp`、`ProtocolImpl.cpp` 等文件不会自动触发应用 Major 升级。
- 当前使用 RDCP 4。历史帧头协议曾使用编号 3，随后取消了帧头版本字段。新版在握手载荷中显式协商，沿用 24 字节帧头。4.x 应用缺少新版协商信息，不能回退到旧握手。
- 两端协议版本匹配、满足双方必要能力和最低安全要求时，允许应用 Minor、Patch 不同。可选能力取交集，仍须通过 TLS、身份核验和权限检查。协议调整后同步更新[架构说明](../../docs/ARCHITECTURE.md)并验证跨应用版本、缺失能力、畸形及旧握手、认证回归。

## Windows 本地服务

`src/unattended/windows/LocalProtocol.h` 中的 `Unattended::ProtocolVersion` 只管理本机 IPC。安装和更新读取服务文件版本的前三段来判断技术版本升降，兼容旧三段文件版本。组件摘要、登录组件兼容性、前端授权及服务健康状态继续单独核验。
