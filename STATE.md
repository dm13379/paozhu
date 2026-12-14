# 拆分前的配置加载行为

调查基准为 `aa32bb45`。仓库的 `conf/server.conf` 含 `[default]` 和 `[www.hggq.com]`。

- 开发、Docker 和守护进程入口都经 `httpserver::run` 调用 `init_path`，再进入 `loadserverglobalconfig`。守护进程重启工作进程时重新加载配置。
- `vendor/httpserver/src/serverconfig.cpp` 在默认站点目录无效时，先查找 `mainhost` 对应的站点段。因此两个文件的配置须在默认站点初始化前就绪。
- 继承取决于字段。站点 CORS 会从默认站点恢复，空首页设置回退到 `index.html`。保留现有站点初始化逻辑可避免统一覆盖规则改变语义。
- 原读取函数在打开失败和文件为空时均返回空表，短读也会进入解析。原 `init_path` 忽略加载返回值。守护进程还会在工作进程加载前退出原父进程，启动错误需覆盖这个边界。

## 设计与实测

选用方案 A。在初始化默认站点前分别解析两个文件，使用 `std::map::merge` 合并。两个原型对原始 LF 配置生成相同的配置表，均只需各读一次。A 转移节点后地址不变，剩余节点可以直接指出跨文件冲突。B 直接使用 `emplace` 会把同文件重复段也当成冲突，保持原语义还需要跟踪来源。

旧单文件、缺少或留空相邻的 `vhost.conf` 均可启动。跨文件同名段、站点文件中的 `[default]` 和读取失败必须中止启动。守护进程分离前额外预检一次，工作进程独立加载。没有新增请求时读取或热更新。

原版在 Windows 将 CRLF 的回车保留在 `mainhost` 值中，主站 GET 实测为 404。仓库两份示例使用 LF，自定义配置也请保存为 LF。

## 复现

在仓库根目录运行。配置探针按 `tests/vhost/compare.py` 开头的 MSVC 命令编译，需 Asio、OpenSSL 和现有 build 目录。要与拆分前对照，在基准版本 aa32bb45 用同一份 tests/vhost/config.cpp 和原版框架源文件编译 old-config.exe。省略第二个探针时对比当前版本单、双文件。HTTP 测试使用前台服务器，Windows 默认选择 main_docker.cpp。

```sh
python tests/vhost/compare.py build/config.exe build/old-config.exe
python tests/vhost_http.py bin/paozhu.exe
bash -n mini_project.sh
```

- Windows MSVC C++20 原版与新版探针差分通过，覆盖仓库示例、多站点、配置目录和文件路径、默认继承、空值、零值、主题、ACME 开关及错误路径。
- 原版单文件 8 次请求通过。新版 CMake/Ninja 精简版前台服务器在单文件、空站点文件、双文件三种布局下各用四个 Host 发出 GET 和 OPTIONS，共 24 次均返回 200，站点内容和 CORS 响应符合基线。
- 跨文件重名、站点文件声明默认段和用目录代替站点文件的启动失败用例均通过。另用 Windows FileShare.None 独占打开有效 vhost.conf 后运行前台服务器，实际退出码为 1，错误包含完整文件路径。
- main_dev.cpp 通过 MSVC /Zs 语法检查。mini_project.sh 通过 Git Bash 语法检查。
- 未运行开发入口、POSIX 守护进程或外部基准部署，未进行 TLS 握手或 ACME 签发。当前机器没有 WSL，外部基准仓库未提供。
