# Paozhu 原生 RPC

这里的客户端和服务端使用 Paozhu 自有二进制协议。URL 中的 `http://` 和 `https://` 分别选择明文和 TLS，线上仍发送 RPC 帧。性能数据与实验取舍见 [测量结果](results.md)。

## 协议和调用约定

每帧依次包含首行、若干键值行、一个空行及二进制正文。`SP` 代表一个空格，`LF` 代表单字节换行。

| 部分 | 线格式及结束条件 |
| --- | --- |
| 请求首行 | `rpc SP 路径和可选查询串 LF` |
| 响应首行 | `rpc SP 三位状态码 SP 消息 LF`，消息可空 |
| 键值行 | `键 SP 两字节大端值长 值 LF`。请求中的 `HOST`、`cookie`、`size` 单独处理，其他字段进入 `peer->post`。 |
| 定长正文 | `size` 的值是大端字节数。发送端使用 2、4 或 5 字节，解析端接受最多 8 字节，上限为 64 GiB 减 1。收齐指定字节即结束，未声明长度且未分块时为空体。 |
| 分块响应 | `chunk` 的值为 `plan` 时，每块先给两字节大端长度，再给数据。长度为零的块结束整帧。有效分块标记与 `size` 不能并存。 |

服务端支持任意拆包。`rpc_parse::offsetnum` 标出本帧已消费的字节。服务端依次解析、调用 `router::co_resolve`、写完响应、清理请求状态，再处理同一批数据中的下一帧。解析或响应构造出错时尝试发送 `rpc 000` 并断开。读写失败或短写后停止处理剩余请求。

**一个客户端同一时间只发一个请求。** 用 `std::shared_ptr<http::rpc_client>` 持有对象，串行调用 `send()` 或 `co_await async_send()`。绝对 URL 更新协议、主机、端口和路径，相对路径只更新路径。下一次调用清空响应和错误状态，调用者负责更新 `content`、`content_type`、`parameter`、回调和超时配置。

- 只有同协议、主机和端口的已连接套接字可复用。可以先 `connect()` 或 `async_connect()`。发过请求后必须完整收完响应。低级读写或 `run_loop()` 由使用者管理帧边界，下一次高层发送重新建连。
- `isfinish && !iserror` 表示完整收帧，业务结果需另查 `page.status_code`。同次读取发现响应后还有多余字节、帧未完即断开、超时或读写错误时，客户端置 `iserror`，清掉残帧并断开。**只有调用者发起下一次请求才会重新连接。** 出错前服务端可能已执行业务，客户端不会重放。
- `timeout(秒)` 默认 0，最高 30 秒。非零时在 TCP 连接成功后登记到 `client_context`，覆盖 TLS 握手和收发，每次待读前刷新。共享扫描约每 4 秒按整秒检查一次，可能延后触发。DNS 和 TCP 建连不在该期限内。扫描线程对到期套接字执行 `shutdown`，收发方关闭并释放它。
- TLS 在构造流之前配置证书链与主机名校验，因为 [OpenSSL 的 SSL_new](https://docs.openssl.org/3.5/man3/SSL_new/) 在创建连接对象时继承上下文设置。
- 客户端按 16 KiB 读取，发送时将帧头和 `content` 作为两段缓冲，预编码帧按单段发送。[Asio 的 async_write](https://think-async.com/Asio/asio-1.30.2/doc/asio/reference/async_write/overload1.html) 会持续写到完成或出错。异步操作完成前，调用者须保持传入的 `string_view` 和底层缓冲有效，不得修改请求配置、正文或在同一流发起其他写操作。

**文件归属**　请求体不超过 16 KiB 时保存在 `peer->rawcontent`，更大时由服务端写入临时文件，成功关闭后通过 `peer->files["tempraw"]` 交给业务读取，业务可删除文件，或由 `httpwatch` 定期清理。客户端响应超过 16 MiB 时转至 `page.tempfile`，分块响应会先写入已收前缀。双方负责清理各自未完成的文件。成功落盘后，调用者应在下次调用前保存响应文件路径并负责删除文件。

## 准备独立副本

从仓库根目录执行。需要 Git、Python 3、CMake 3.21 以上、Ninja、C++20 编译器、独立 Asio、OpenSSL 3 开发库和命令行、zlib、Brotli。使用 GCC 时需 13 以上。下文 `python` 可换成 `python3`。Linux 采样读取 `/proc`，macOS 需有 `ps` 和 `lsof`。

使用两个全新的目录，先确认本地 Git 历史含 `bbe40894`。以下命令提取基线和当前提交。若目标改动尚未提交，提取后再将相应源文件复制到 `build/rpc-after/` 中的同名位置。

```sh
cmake -E make_directory build
git archive --format=zip -o build/rpc-before.zip bbe40894
git archive --format=zip -o build/rpc-after.zip HEAD
python -m zipfile -e build/rpc-before.zip build/rpc-before
python -m zipfile -e build/rpc-after.zip build/rpc-after
```

`prepare.py` 只接受本仓库 `build/` 下的独立源码副本。它给两版装入相同的根目录和 `tests/` 下的 CMake 文件、工具和回显控制器，把副本中的 IPv4 监听限制在回环地址，再用 Release、`ENABLE_RPC_TOOLS=ON`、`PAOZHU_DOCKER_MODE=ON` 配置前台服务。路由和控制器头由构建自动生成。**不要把测试路由、插桩或副本中的服务端文件带入生产部署。**

Windows 使用 x64 开发者 PowerShell，设置好 `VCPKG_ROOT`，让 `openssl.exe` 可从 `PATH` 调用。通过仓库的 vcpkg 清单安装构建依赖。

```powershell
$opts = @('-G', 'Ninja', '-DENABLE_VCPKG=ON', "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake", '-DVCPKG_TARGET_TRIPLET=x64-windows', '-DENABLE_WEBSOCKETS_CLIENT=OFF', '-DENABLE_SOCKETS_CLIENT=OFF', '-DENABLE_MQTT_CLIENT=OFF')
python Benchmark/rpc/prepare.py build/rpc-before @opts
python Benchmark/rpc/prepare.py build/rpc-after @opts
```

Linux 和 macOS 可使用系统开发库及仓库自带的 `asio.zip`。依赖安装在其他前缀时，在两次配置中传入相同的 `-DCMAKE_PREFIX_PATH`。

```sh
for tree in build/rpc-before build/rpc-after; do
  python Benchmark/rpc/prepare.py "$tree" -G Ninja -DENABLE_WEBSOCKETS_CLIENT=OFF -DENABLE_SOCKETS_CLIENT=OFF -DENABLE_MQTT_CLIENT=OFF
done
```

两端均用相同的配置构建。Ninja 单配置的可执行文件位于各源码副本的 `bin/`。

```sh
cmake --build build/rpc-before-out --target paozhu rpc_bench rpc_experiments rpc_regression --parallel 8
cmake --build build/rpc-after-out --target paozhu rpc_bench rpc_experiments rpc_regression --parallel 8
```

需要同时验证原有 `test_request_views` 时，给上述已配置的候选副本开启 `ENABLE_TESTS`。开启 RPC 工具时，这个测试链接完整的 `paozhu_core`，关闭工具时沿用原测试配置。

```sh
cmake -S build/rpc-after -B build/rpc-after-out -DENABLE_TESTS=ON
cmake --build build/rpc-after-out --parallel 3 --target test_request_views
ctest --test-dir build/rpc-after-out -C Release -R '^test_request_views$' --output-on-failure --no-tests=error
```

## 运行回归和对照

`run.py` 在 `build/run/` 中使用临时目录和测试 CA。它给子进程设置 `SSL_CERT_FILE`，独立检查 TLS 握手，结束后关闭服务端并清理临时目录。指定 `--output` 时请使用新文件名，省略则写标准输出。

**监听端口**默认使用 `--ports 0 0`，由系统动态分配。Windows 大量建连时，可用 `netsh interface ipv4 show dynamicportrange protocol=tcp` 查询本机动态端口范围，再选范围外两个空闲端口，例如 `--ports 19080 19443`，依次用于明文和 TLS。脚本启动前检查能否绑定两个端口。若探测连接的本地和远端地址相同，脚本直接报错，不重试，也不跳过证书校验。压力较大时分开运行 `--transport tcp` 和 `--transport tls`，等前一批连接退出 `TIME_WAIT` 再继续。

```sh
python Benchmark/rpc/run.py --bin build/rpc-after/bin --regression
python Benchmark/rpc/run.py --bin build/rpc-after/bin --experiments --repeat 3 --output build/experiments.csv
python Benchmark/rpc/run.py --bin build/rpc-after/bin --baseline build/rpc-before/bin --transport tcp tls --size 64 65536 --concurrency 1 8 --mode fresh reuse pool --rate 100 --count 200 --warmup 20 --repeat 3 --output build/compare.jsonl
```

回归和单变量实验各运行 `--bin` 指定的版本。要检查原版，可将其换成 `build/rpc-before/bin`。回归覆盖逐段解析、同连接多帧、二进制和大报文、分块、连续调用、超时及断连恢复。

实验 CSV 的 `wire` 行提供原始请求和响应的十六进制字节。`write`、`read` 及对应的 `tls_*` 行比较拼接、聚集写和读缓冲，`storage` 对比内存与文件路径。`pipeline` 比较顺序、流水线和双连接，`second_total_us` 从发送第一条前计起，`second_us` 从发送第二条前计起，两者都到第二条响应收齐为止。也可在可写目录直接运行 `rpc_experiments 0 write 3` 做离线明文对照，或用 `rpc_experiments PORT wire 1` 连接已启动的基准副本明文端口。

**独立落盘实验**需在可写的隔离目录运行 `rpc_experiments 0 spill 5`，`all` 不含此组。每轮按 8 KiB 切片输入 64 份 64 KiB 和 16 份 1 MiB 正文，轮换比较预留内存、普通文件和使用 64 KiB `setvbuf` 的文件。`mean_us` 包含创建、写入及关闭，`verify_us` 单列回读核对和删除，`staging_B` 只计显式持有的容量，未计 C 运行时缓冲。

```sh
cmake -E make_directory build/spill
cmake -E chdir build/spill ../rpc-after/bin/rpc_experiments 0 spill 5 > build/spill.csv
```

### 跨版本互通

在两个新目录中分别放入下表所列的可执行文件，保持运行库可加载。Windows 文件名带 `.exe`。两组只验证互通，各自运行明文和 TLS、小包和落盘正文，预热请求单独统计。

| `--bin` | `rpc_bench` 来源 | `paozhu` 来源 |
| --- | --- | --- |
| `build/old-client` | `build/rpc-before/bin` | `build/rpc-after/bin` |
| `build/new-client` | `build/rpc-after/bin` | `build/rpc-before/bin` |

```sh
python Benchmark/rpc/run.py --bin build/old-client --mode fresh --size 64 65536 --transport tcp tls --concurrency 1 --rate 50 --count 10 --warmup 1 --repeat 1
python Benchmark/rpc/run.py --bin build/new-client --mode reuse --size 64 65536 --transport tcp tls --concurrency 1 --rate 50 --count 10 --warmup 1 --repeat 1
```

## 读懂压测数据

脚本每组启动新服务端，隔轮交换版本顺序，每组写一行 JSON。原生接口为 `rpc_bench URL MODE BYTES CONCURRENCY RATE COUNT [WARMUP]`。URL 包含 `/rpc_bench_echo`，正文至少 8 字节以容纳唯一序号。每次核对状态、类型、长度及全部回显字节。预热排空后保留可复用连接，再开始计量。

| 模式 | 调度和连接 |
| --- | --- |
| `fresh` | 请求轮转分配到独立队列，每次创建客户端并建连。 |
| `reuse` | 同样轮转，每个通道串行复用自己的客户端。 |
| `pool` | 空闲通道从同一先进先出队列领请求，连接数受并发度限制。只用于基准。 |

- `rate` 指每秒独立计划到达数。成功吞吐量 `success_rps` 以成功数除以计划窗口与实际排空耗时中的较大值。结合 `error_rate`、`warmup_errors` 和退出码解读。客户端退出码 2 表示有请求失败，1 表示运行异常。
- P50、P95、P99 以微秒计。成功请求的总延迟从计划到达算到校验完成。`queue_` 从计划到开始处理，`service_` 含请求准备、收发、校验和按模式释放客户端。`dispatch_` 单独记录调度器实际投递相对计划的延迟，已包含在排队时间内。
- `connections_at_start` 为预热后保留的连接，`connections` 按通道的本地端口变化统计计量期间的新连接，`peak_inflight` 为在途请求峰值。CPU 按单核 100% 换算。两端驻留内存和句柄数按采样窗口首尾及期间约每 20 毫秒取峰值，可能漏掉短峰。

## 单独剖析

先完成无插桩测量。下面的命令临时修改候选副本，重新构建、采集并恢复。即使采集中断，也要执行 `--restore` 并重新构建，再进行常规测试。对基线使用 `rpc-before` 路径、不同的输出文件，并省略 `--reuse`。

```sh
python Benchmark/rpc/profile.py build/rpc-after
cmake --build build/rpc-after-out --target paozhu rpc_bench --parallel 8
python Benchmark/rpc/profile.py --measure build/after-profile.csv --bin build/rpc-after/bin --reuse
python Benchmark/rpc/profile.py build/rpc-after --restore
cmake --build build/rpc-after-out --target paozhu rpc_bench rpc_experiments rpc_regression --parallel 8
```

剖析按端统计各阶段墙钟时间，客户端从准备到释放，服务端从首段已到达后的 RPC 处理到清理。服务端剔除同连接等待下一条请求的空闲时间。客户端等待读取期间服务端也可能在执行，因此两端百分比不能相加。
