# Paozhu C++23 验证记录

## 验证范围

原始版本为 `aa32bb45`，验证的 C++23 生产代码为 `5a915aff`，回环客户端为 `7d1b1fc0`。参见[迁移要求与各模块实验](docs/cpp23-migration.md)。升级时必须重新编译所有客户端，`ws_parser` 对象布局已改变。

## Windows 本地结果

MSVC 19.52 Release 构建的 19 项 CTest 全部通过，总耗时 10.56 秒。[生成器检查](tests/codegen/repeat.py)通过，覆盖重复生成和写入失败。

[回环对照](tests/loopback/README.md)使用两份独立源码副本，源码仅调整监听地址以绑定回环。原版配置路径使用正斜杠，C++23 版使用 Windows 原生路径。HTTP、HTTPS 和 HTTP/2 下的两条路由响应一致。WebSocket 中英文文本、256 字节载荷及关闭码 1000 也一致。

两份报告的 SHA-256 均为 `312BA65AFED809F52621410C68A52DC22225782E82B1DBBB27EC01065126BAE5`。

| 回环构建 | 可执行文件大小（字节） | 收到 SIGINT 后退出耗时 | 退出码 |
|---|---:|---:|---:|
| 原版 `aa32bb45` | 10,496,000 | 2.750 秒 | 0 |
| C++23 `5a915aff` | 10,491,392 | 2.625 秒 | 0 |

退出耗时各测一次，无法据此判断加速幅度。文件大小仅适用于这两个回环构建。

## 覆盖限制

本地未连接真实 MySQL 或 PostgreSQL 实例。SQLite 的验证仅覆盖该方言。其他平台及后续提交的运行状态见 [dm13379/turban 分支 CI](https://github.com/dm13379/paozhu/actions?query=branch%3Adm13379%2Fturban)。
