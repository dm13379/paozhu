# 拆分前的配置加载行为

调查基准为 `aa32bb45`。仓库的 `conf/server.conf` 含 `[default]` 和 `[www.hggq.com]`。

- 开发、Docker 和守护进程入口都经 `httpserver::run` 调用 `init_path`，再进入 `loadserverglobalconfig`。守护进程重启工作进程时重新加载配置。
- `vendor/httpserver/src/serverconfig.cpp` 在默认站点目录无效时，先查找 `mainhost` 对应的站点段。因此两个文件的配置须在默认站点初始化前就绪。
- 继承取决于字段。站点 CORS 会从默认站点恢复，空首页设置回退到 `index.html`。保留现有站点初始化逻辑可避免统一覆盖规则改变语义。
- 原读取函数在打开失败和文件为空时均返回空表，短读也会进入解析。原 `init_path` 忽略加载返回值。守护进程还会在工作进程加载前退出原父进程，启动错误需覆盖这个边界。
