# Changelog

## v0.30 (2026-12-14) — fast-v30
- 修复 keepalive 清零竞态（清零移到完成回调，worker 不再覆盖下一次动作的 keepalive）
- v0.29：identify 双帧 best-of-two + 60–69 模糊重试；修复 identify keepalive 计数重置 bug；成功后探测优先排空；keepalive 防泄漏到 enroll
- v0.28：d4 洪泛救援（首等失败→深排→重发）；周期结束排空安静阈值 120→200ms
- v0.27：取消路径排空；入口排空探测先行（干净时 ~60ms）
- v0.26：入口深度排空（64 包×200ms）修复 d4 被重放淹没
- v0.25：采集结束/keepalive 返回前排空 EC 重放积压
- v0.24：抬手门控预算 1.5s/4 轮；resume 后清零帧时间；fast→stable 回退前门控
- v0.23：门控触发改为"上次成功取帧 <2s"；移到 handshake 后
- v0.22：门控后排空 EC 重放 ACK
- v0.21：抬手门控（避免手指未抬起时的无效第二次）
- v0.20：修复单帧路径丢失 -5（identify keepalive 误报错误，导致第三次不启动）
- v0.19：identify 启用 keepalive/finger-status
- v0.18：恢复 dev_verify keepalive/finger-status
- v0.16–v0.17：息屏/唤醒修复（BOOTTIME 检测、dev_suspend/dev_resume、会话重建）

## v0.15 (2026-12-11) — fast-v15
- 息屏/唤醒修复：BOOTTIME 睡眠检测，resume 后自动失效会话并重新 health/TLS 握手
- 实现 `dev_suspend` / `dev_resume`，唤醒后首次验证可自动重建 EC 会话

## v0.14 (2026-12-05) — fast-v14
- 新增 `GXFP5120_FAIL_RETRIES`（默认 0，保持 deepin 三次机会逻辑）
- `dev_open` 改为轻量预热（TLS 握手延后到采集），缩短第二次 VerifyStart 的 open 时间
- 可配置：`GXFP5120_TOUCH_TIMEOUT`（默认 300s）、`GXFP5120_KEEPALIVE_MS`、`GXFP5120_KEEPALIVE_RETRIES`
- 文档统一为 fast-v14 / v0.14；补充上游关系与 PSK 政策

## 早期版本
- 双帧 best-of-two、双发 arm/0x20、覆盖重武装、原子状态、阈值 clamp、取消路径修复等（详见 README §版本演进）
