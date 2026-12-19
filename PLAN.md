# 原生 RPC 实施计划

各任务遵循根目录 `AGENTS.md`，下表的指南均位于 `docs/agents/`。先固定基线和验证方法，再依据正确性证据及实验结果决定生产改动。

| 顺序 | 负责人 | 工作与验收标准 | 指南 |
| --- | --- | --- | --- |
| 1 | toolchain | 在工作区准备工具链和依赖，从 `bbe40894` 导出并构建原版。 | architecture、build、configuration |
| 2 | targets | 通过可选构建目标复用生产框架，确保两个独立副本可链接同一套工具，默认构建方式不变。 | architecture、build |
| 3 | bench | 使用真实 `rpc_client` 和独立到达时钟，按请求核对二进制回显，分别测逐次建连、顺序复用及有界池。 | async、controllers、build |
| 4 | runner | 隔离配置与测试证书，管理客户端和服务端进程，采集两端 CPU、内存、连接及句柄数据。 | configuration、build |
| 5 | regression | 从原始字节与真实网络验证请求边界、响应结束、连续调用、状态隔离、拆粘包、分块、大报文、超时、断连、部分读写和无重放。 | async、controllers、build |
| 6 | profile | 在独立副本对两端分阶段计时，说明分母和重叠区间，区分剖析与无插桩压测。 | architecture、async、build |
| 7 | experiments | 核对原始报文，控制单一变量比较拼接与聚集写、分配与拷贝、读块和临时文件处理。有证据时对照流水线与队头阻塞。 | architecture、async、build |
| 8 | client、response | 统一请求编码与响应状态转换，明确连接可复用条件、失败后清理和超时归属。由 client 集成解析器。 | architecture、async、build |
| 9 | server | 保持路由及临时文件业务语义，处理跨段请求和未消费字节，隔离请求状态，检查响应写入结果。 | architecture、async、controllers、routing |
| 10 | root | 审定证据与方案，组织回归及两版同负载重复测量，说明收益、波动、否决项和待用户决定的取舍，按职责提交交付物。 | architecture、build、configuration |

步骤 3 至 7 可并行准备。步骤 8 和 9 可先修复已证实的正确性问题，性能方案须有对照数据。最终交付包括生产实现、回归测试、可复现的基准和实验工具、原始结果及分析。按协议、报文大小、并发度和连接模式报告成功吞吐量、P50、P95、P99、错误率及资源成本。
