# 原生 RPC 工作状态

## 已确认

- 基线为 `bbe40894`。用户选定本机明文与 TLS 多档负载，保留现有产品默认值。
- Windows x64 工作区已准备 Visual Studio 18、OpenSSL 3.5.10 和 Asio 1.39.0。当前 PowerShell 会话通过 `. ./build/env.ps1` 加载本机工具链。
- 基线与候选版本分别使用 `build/base/` 和 `build/final/` 源码副本，构建目录分别为 `build/base-out/` 和 `build/final-out/`。

## 进行中

原版编译已启动。构建接入、基准、回归、剖析、协议分析和对照实验按 [PLAN.md](PLAN.md) 分工准备。尚未记录验证结论或性能数据。
