# Changelog

## v0.14 (2026-12-05) — fast-v14
- 新增 `GXFP5120_FAIL_RETRIES`（默认 0，保持 deepin 三次机会逻辑）
- `dev_open` 改为轻量预热（TLS 握手延后到采集），缩短第二次 VerifyStart 的 open 时间
- 可配置：`GXFP5120_TOUCH_TIMEOUT`（默认 300s）、`GXFP5120_KEEPALIVE_MS`、`GXFP5120_KEEPALIVE_RETRIES`
- 文档统一为 fast-v14 / v0.14；补充上游关系与 PSK 政策

## 早期版本
- 双帧 best-of-two、双发 arm/0x20、覆盖重武装、原子状态、阈值 clamp、取消路径修复等（详见 README §版本演进）
