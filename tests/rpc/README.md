# 炮竹 RPC：基准与正确性验证

查看[原型实验](EXPERIMENTS.md)、[原版与最终版对照](EXPERIMENTS.md#final)或[逐组测量数据](results.csv)。复现从[隔离构建](#隔离构建)和[运行与对照](#运行与对照)开始。

工具使用真实的 `rpc_client`、`startup/main_docker.cpp` 和框架路由。URL 中的 `http` / `https` 只选择明文 TCP / TLS，传输的是炮竹二进制 RPC，不是 HTTP。**服务默认监听所有接口**；即使客户端只访问回环地址，也应在隔离主机或限制入站访问的防火墙后运行。

## 原版的一次调用（`bbe40894`）

1. **发起。** 进程先用 `get_client_context_obj(ioc)` 初始化共享上下文。`controller/src/test_rpc_handle.cpp` 的调用协程持有 `shared_ptr<rpc_client>`，设置 URL，再 `co_await async_send()`。客户端持有连接级的目标、strand、TCP socket 或 TLS 流及上下文；路径、参数、正文、响应 `page`、解析进度属于本次请求。一次只发一条，调用者需持有对象直到操作结束。
2. **编码与传输。** `http_rpcclient.cpp` 的 `send` / `async_send` 在栈或协程帧中拼出 `rpc 路径\n`、`HOST`、`size`、`type`、自定义字段、空行和正文。字段格式为键、空格、两字节大端值长、值、换行；`size` 的值是 2、4 或 5 字节大端整数。新连接解析地址、连接 TCP，TLS 另建上下文、设 SNI 并握手。解析地址、连接、握手、整帧写及每次读都可挂起；同步版在对应位置阻塞。发送串和 2052 字节局部读区跨操作存活，每次最多读 2048 字节。
3. **收包与路由。** `server.cpp` 首次补足 6 字节，识别 `rpc ` 后进入 `client_rpc_loop`。`client_session` 持有套接字和池缓冲 `_cache_data`；每连接取一个池化 `httppeer`，配一个引用它的 `rpc_parse`。`rpc_parse.cpp` 从 `process` 转入 `process_append`：每片重置 `offsetnum`，保留路径、查询键值（20–22）、字段键、长度、值和行尾（0、1、2、10、11、12）的状态。空行后按 `body_sub` 消费，空正文立即完成；不超过 16 KiB 写入 `peer->rawcontent`，更大则写临时文件，收齐关闭句柄，由 `files["tempraw"]` 交给控制器。
4. **回包与清理。** 服务端等待读取或补读，收齐后 `parse_session`，清上次响应头与输出，等待 `co_resolve` 执行业务。常规应答由 `build_header` 构头，先等待写完 `rpc->send_content`，再等待写完非空 `peer->output`。随后 `clear_peer_data`，保存已消费偏移，`reset` 解析器，前移余字节继续解析。原版只对前移后不足 4 字节的前缀补读；下一帧独立读到 1–3 字节时有缺口。读失败或异常停止会话，最后一个持有者释放 `peer` 时归池或销毁。
5. **接收。** 原客户端 `process` 要求首片含完整状态行，之后增量解字段，按 `size` 收满或读到零长度块。响应正文超过 16 MiB 转存 `page.tempfile`，否则留在 `page.content`。块长跨片可能导致下一次读的容量为零。不能凭 `read_size` 或读取返回就认定成功；只有完整消费、边界明确且无多余数据才可复用。原版出错可能只置错或返回，不保证立即断开；默认未登记超时，调用者应显式 `close_connect()` 或释放套接字的最后一个所有者，不应重放执行结果未知的请求。关闭文件句柄不等于删除文件；基准回显控制器读回并删除请求临时文件，客户端校验后删除完整响应文件。

**超时与所有权。** 原版高层发送默认超时为 0，不登记；启用后上限 30 秒，建连及握手完成才登记，每次读前刷新，因而不是整次调用的硬期限。显式 `connect` / `async_connect` 启用超时时在建连前登记。`client_context.cpp` 全进程一个线程扫描弱引用，约每 4 秒按整秒比较 `timeout_end < now`，先标 `iswait_exit`，下一轮摘除并在锁外 `close_connect()`；配置周期回调的连接另走回调分支。弱引用不保活，失效节点由扫描清理；最后一个所有者释放时回收客户端和其独占的连接资源。

**原版假成功。** 四条同步/协程、明文/TLS 发送路径只在 socket 指针为空时收发。第二次调用可能原样留下上次的 `isfinish` 和 `page`；显式建连只建连接，不发已编码的请求。示例直接取正文，不能用作成功判据。基准绕开只回显 `rawcontent` 的示例，使用隔离树中的 `/rpc_bench_echo`；每个客户端进程内跨阶段、跨 worker 分配唯一 `rid`，正文能容纳时也写入 ID 和二进制字节。必须完成且无错误、状态 200、类型正确、`x-rid` 唯一且匹配、`x-port` 合法且唯一、长度和全部字节匹配，才计入吞吐。空正文也校验 ID。

## 新版客户端复用

同一个 `rpc_client` 可以直接串行调用 `send()` 或 `co_await async_send()`，无需预先建连。等上一次调用结束并取走响应，再准备下一次请求；同一对象不支持重叠事务。独立请求之间可调用 `reset()` 清除参数、类型、正文和响应，保留连接、目标、回调和超时设置。

只有成功收完整帧且边界明确时才能复用连接。超时、断连或响应边界不明时，客户端关闭连接，不自动重放请求；调用失败不代表服务端没有执行。用裸读写接口操作过连接后，下一次高层整帧调用另建连接。

## 隔离构建

实测环境：Windows 10 x64 build 19045、i7-13645HX、MSVC 19.52.37032、C++20 Release、仓库 `asio.zip`（Asio 1.39.0）、OpenSSL 3.6.5、Python 3.12、psutil 7.2.2。在 Visual Studio 18 的 **x64 Developer PowerShell** 中从仓库根目录执行。需 Git for Windows（含 Git Bash）、CMake ≥ 3.21、Ninja 和 pixi；以下从 conda-forge 安装依赖，初始化和安装只做一次。只测主对照可略去 `mid`、`gather` 的准备、打补丁和构建。

```powershell
$b = 'build/rpc/repro'
pixi init "$b/env" --channel conda-forge
pixi add --manifest-path "$b/env/pixi.toml" 'python=3.12' 'psutil=7.2.2' 'openssl=3.6.5' 'zlib=1.3.2' 'brotli=1.2.1' 'libbrotlicommon=1.2.1' 'libbrotlienc=1.2.1' 'libbrotlidec=1.2.1'
$prefix = (Resolve-Path "$b/env/.pixi/envs/default").Path
$env:Path = "$prefix;$prefix\Library\bin;$env:Path"
$base = 'bbe40894a1d58ef7947acca0bee297e956aac0eb'
python tests/rpc/prepare.py "$b/src-old" --ref $base
python tests/rpc/prepare.py "$b/src-new"
python tests/rpc/prepare.py "$b/src-mid" --ref b1fb40a405
python tests/rpc/prepare.py "$b/src-gather" --ref $base
git apply --directory=build/rpc/repro/src-gather tests/rpc/server_gather.patch
foreach ($v in 'old','new','mid','gather') {
    $src = (Resolve-Path "$b/src-$v").Path
    cmake -S tests/rpc -B "$b/$v" -G Ninja -DCMAKE_BUILD_TYPE=Release "-DPAOZHU_ROOT=$src" "-DCMAKE_PREFIX_PATH=$prefix/Library"
    cmake --build "$b/$v"
}
```

`old` 是原版，`gather` 只给原版服务端打合写补丁；`mid` 无条件合写响应，`new` 使用当前工作区的 RPC 文件，按容量决定是否合写。若要复现实验记录中的固定版本，准备 `src-new` 时加 `--ref 06ee7edf17`；该版本与 `mid` 客户端相同，尚未修复空闲句柄回收，不用于新版正确性检查。

`prepare.py` 在本仓库 `build/` 下创建新目录，归档指定提交，在副本中执行 `mini_project.sh`，恢复原测试控制器，加入测量路由并解压 Asio；CMake 用 `paozhu_pre` 生成声明和路由。不要在工作树执行裁剪脚本。后续可用 `python tests/rpc/prepare.py "$b/src-new" --refresh` 同步当前工作区 RPC 文件，再 `cmake --build "$b/new"`。不要刷新固定版本对照组。

## 运行与对照

`run.py` 在临时目录配置两个动态端口、临时 CA 和服务证书，启动真实服务并在退出时清理。`--checks` 始终跑明文和 TLS；`--bench` 必须指定 `--out`，会覆盖同名 JSONL。以下命令运行正确性检查和**一轮**新版客户端、服务端验证。`Measure-Rpc` 的前两个参数依次是客户端、服务端版本。

```powershell
python tests/rpc/run.py --server "$b/new/rpc_server.exe" --checks "$b/new/rpc_checks.exe"
if ($LASTEXITCODE -ne 0) { throw "rpc_checks 失败：$LASTEXITCODE" }
& "$b/new/rpc_views.exe"
if ($LASTEXITCODE -ne 0) { throw "rpc_views 失败：$LASTEXITCODE" }
function Measure-Rpc($client, $server, $modes, $name) {
    python tests/rpc/run.py --bench "$b/$client/rpc_bench.exe" --server "$b/$server/rpc_server.exe" --modes $modes --out "$b/$name.jsonl" @args
    if ($LASTEXITCODE -ne 0) { throw "$name 基准失败：$LASTEXITCODE" }
}
Measure-Rpc new new 'fresh,async,reuse,async-reuse' final
```

默认 `--count 256 --warmup 32 --repeat 1`。每轮覆盖明文和 TLS、64 / 16384 / 131072 字节、1 / 4 个 worker，共 12 种组合。每种组合的每个模式先由各 worker 冷启动一次，再由所有 worker 合计预热 32 次、测量 256 次。省略 `--modes` 只跑 `fresh,async`，上例另测两种复用模式。

**Windows 端口预算。** 单轮仅 `fresh` 和 `async` 两种逐次重连模式就需新建 6972 条连接，另需为服务探测、复用模式和其他进程留出余量。关闭连接后，`TIME_WAIT` 仍会占用系统资源。动态端口范围为 16384 个的 Windows 主机上，连续跑矩阵时曾出现 16434 条 `TIME_WAIT` 记录并伴随冷启动建连失败；记录数不等于已占用的不同端口数。

对照组请**逐组运行**。先用 `netsh int ipv4 show dynamicport tcp` 查看端口范围，用 PowerShell 的 `@(Get-NetTCPConnection -State TimeWait).Count` 观察积压；等记录回落、可用端口充足后再开下一组。高负载可直接给 `run.py` 指定 `--count`、`--warmup` 和 `--repeat`，但轮间不会自动等待；资源不足时缩小矩阵或分轮运行，不必修改系统或生产配置。驱动不重试失败请求，失败不计入成功样本或有效吞吐；运行失败返回非零，保留已写出的记录，不把残缺矩阵当作完整对照。

| 可选对照 | 单独执行的 PowerShell 命令 |
| --- | --- |
| 原版含客户端原型 | `Measure-Rpc old old 'fresh,async,proto-new,proto-reuse,proto-gather' baseline` |
| 主机名解析 | `Measure-Rpc old old proto-new named --host localhost --sizes 64 --workers 1 --count 128 --warmup 16` |
| 服务端双缓冲写 | `Measure-Rpc old gather proto-reuse server-gather --repeat 2` |
| 原版 CPU | `Measure-Rpc old old fresh cost-old --sizes 64 --workers 1 --count 1024 --warmup 64` |
| 最终版 CPU | `Measure-Rpc new new 'reuse,async-reuse' cpu-final --sizes 64 --workers 1 --count 16384 --warmup 128` |
| 大包协程复测 | `Measure-Rpc new new 'async,async-reuse' threshold --protocols http --sizes 131072 --workers 4 --count 1024 --warmup 64 --repeat 2` |
| 大包同步复测首组 | `Measure-Rpc new new reuse large-1-new --protocols http --sizes 131072 --workers 4 --count 2048 --warmup 64` |
| 旧客户端、新服务端 | `Measure-Rpc old new 'fresh,async' old-new --sizes '0,64,16384,65537,131072' --count 16 --warmup 4` |
| 新客户端、旧服务端 | `Measure-Rpc new old 'fresh,async,reuse,async-reuse' new-old --sizes '0,64,16384,65537,131072' --count 16 --warmup 4` |
| 长度和落盘边界 | `Measure-Rpc new new 'reuse,async-reuse' bounds --sizes '0,1,16384,16385,65535,65536,16777216,16777217' --workers 1 --count 2 --warmup 0` |
| 解析器（`old` 和 `new` 分别运行） | `& "$b/old/rpc_bench.exe" parse 131072 6000`；另测 `parse 64 250000`、`parse 16384 50000` |

`Measure-Rpc` 的第 3、4 个参数是模式列表、输出名，其余参数透传给 `run.py`。`writes-*`、`isolate-*`、`edge-*`、`large-*` 的版本顺序和参数见[实验记录](EXPERIMENTS.md)；每次切换服务端时也要换输出名。`isolate-*-new` 的服务端选 `mid`，`large-*-new` 选 `new`。

- `rpc_checks URL` 验证请求/响应各切点、逐字节续传、定长/分块、同缓冲多帧、空与二进制正文、同步与协程共用连接、跨路由状态隔离、显式建连及对象释放。跨版本用回显基准验证互通，不要求旧端通过针对原版缺陷的检查。
- **空闲回收**：明文和 TLS 均在回显成功后保留客户端，不再操作它。检查先确认底层 TCP 句柄有效，再用 `getsockopt(SO_TYPE)` 等待系统报告句柄失效（Windows `WSAENOTSOCK`，POSIX `EBADF`），仅断开读写不算回收。等待上限 12 秒，覆盖 1 秒超时、整秒取整和共享线程的两轮 4 秒扫描。随后用原客户端发送两个不同 ID 的二进制请求，逐一核对完整回显和新连接的复用，再释放对象。
- `run.py` 还通过 `faults.py` 明文代理调用 `rpc_checks URL fault KIND`：真实服务已响应后再延迟、丢弃、截断、追加字节、移除长度或保持静默，检查换连接及不重放。`rpc_views` 单独运行已有请求视图用例。
- 直连已配置服务：`rpc_bench http[s]://HOST:PORT/rpc_bench_echo MODE BYTES WORKERS COUNT WARMUP`。`HOST` 仅限 `127.0.0.1` 或 `localhost`。`fresh` / `reuse` 调 `send`，`async` / `async-reuse` 调 `async_send`；每对模式中前者每次新建，后者每 worker 串行复用。负对照 `Measure-Rpc old old reuse stale --protocols http --sizes 64 --workers 1 --count 3 --warmup 0` 会因旧页校验失败而报错。
- **原型只与原型比。** `proto-new` 与 `proto-reuse` 比每次建连和复用；固定 `proto-reuse` 改 worker 数比串行和有界多连接，每连接最多一个在途请求；与 `proto-gather` 比请求拼接和分散写。原型使用独立同步收发和生产解析器，不是公开 API 的内部计时。
- `rpc_bench parse BYTES COUNT` 只测内存响应（≤ 16 MiB）。每帧新建客户端，以真实响应头加 2048 字节正文分片比较 `current` 与读头后额外预留容量的 `reserve`；新版两组生产代码都会按需预留。`parse_us` 为成功帧平均解析时间，分位数和分配只包围解析；整批 CPU 和墙钟还含换对象、校验。逐帧比对字节，`checksum` 只对应末帧。

## JSONL 口径

每组新起客户端，按 `protocol`、`host`、`mode`、`bytes`、`workers`、`repeat`、`warmup` 区分。`phase=cold` 每 worker 首次调用一次，不含服务启动；热身也校验但不输出，`steady` 统计 `COUNT` 次。复用对象跨阶段保留。`--timeout` 是驱动对单次进程调用的秒数限制，不是 RPC 读超时。

| 字段 | 含义与边界 |
| --- | --- |
| `attempts`, `ok`, `errors`, `error_rate`, `samples`, `rps` | 错误率为 `errors / attempts`；样本数等于 `ok`，有效吞吐为 `ok × 1000 / wall_ms`。 |
| `p50_us`, `p95_us`, `p99_us` | 只统计成功调用。从准备客户端、设置参数与复制正文，到校验及按模式释放；不含生成 ID 和填充测试正文。 |
| `cpu_ms`, `server_cpu_ms`, `wall_ms` | 客户端、服务端各自进程的用户态加内核态 CPU 增量，以及客户端阶段墙钟。Windows CPU 计时有量化，短阶段读数为零不代表没有消耗；增大批量再比较。 |
| `client_rss_peak_bytes`, `server_rss_peak_bytes` | 两进程在阶段边界及等待结果期间约每 10 ms 采样的 RSS 最大值，含已有驻留内存，可能漏掉短峰值，不是分配量。 |
| `allocs`, `alloc_bytes` | 阶段内客户端工作线程的 C++ `new` / `new[]` 次数及请求字节总和（含对齐分配、驱动与校验）；除以 `attempts` 得每次尝试均值。不含直接 `malloc`、其他线程或服务端，不是存活堆大小。 |
| `connections`, `server_established_after` | 前者为成功响应中不同 `x-port` 数，端口重用时不等于累计建连次数；后者是阶段结束时服务端该端口的 ESTABLISHED 快照，不是峰值。 |

仅 `proto-*` 输出成功请求的分段均值：`dns_us` 只计本机地址解析（默认数字地址，可加 `--host localhost`），不是外部 DNS 往返；`tcp_us`、`tls_init_us`、`tls_us` 分别计建连、TLS 初始化和握手。`encode_us` 只计编码请求头，`copy_bytes` / `copy_us` 只计把正文追加到请求串，不含调用方赋值、TLS 或内核复制。`write_us` / `read_us` 含阻塞等待，后者还含等待服务端处理和检查残留数据；`parse_us` 计响应解析。跳过的阶段按零计入均值，分段之和不等于端到端延迟。
