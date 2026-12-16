---
name: 应用与 RDCP 版本管理
description: 应用按发布批次递增，升级 Major 前必须单独取得用户手动确认。RDCP 版本、Windows 本地 IPC 和更新校验独立管理。
metadata:
  node_type: memory
  type: project
  originSessionId: ae67bb09-0bd1-4511-b115-c10f077d6e44
  modified: 2026-12-16
---

# 应用版本与通信协议版本

**任何后续应用 Major 升级，都必须事先取得用户针对该次升级的明确手动确认。** 用户同意实施功能、修改协议、提交或推送，均不能代替大版本升级确认。当前这批改动保留已确认的 `5.0.0`。

## 应用版本

根目录 `CMakeLists.txt` 的 `project(CrossRemoteDesktop VERSION x.y.z ...)` 是唯一来源。构建时通过 `PROJECT_VERSION` 和 `APP_VERSION_STR` 传入应用与服务。界面、日志和握手读取同一个应用版本。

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

`windows/unattended/LocalProtocol.h` 中的 `Unattended::ProtocolVersion` 只管理本机 IPC。安装和更新另行核对本机构建版本、组件摘要及服务健康状态。不要用 RDCP 的远程互通规则放宽本机更新校验。
