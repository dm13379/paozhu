# ZIP、PNG 与 SVG 对照实验

在仓库根目录打开 VS 18 x64 Developer Command Prompt。准备原始版本 `aa32bb45` 的只读副本 `.proof\base`。首次运行且副本不存在时执行以下命令。

```bat
mkdir .proof\base
git archive --format=tar -o .proof\original.tar aa32bb45
tar -xf .proof\original.tar -C .proof\base
```

将 [zlib 1.3.1 源码](https://github.com/madler/zlib/archive/v1.3.1.tar.gz) 解压到 `.proof\components\zlib-1.3.1`。以下命令均在同一窗口执行，任一编译或链接失败时停止。两个版本使用同一份输入与静态库。第二次编译 `zutil.c` 时重命名两个符号，让异常探针可以统计实际分配和释放。

```bat
cd .proof\components
if not exist docs mkdir docs
for %f in (ww.docx tt.xlsx line_thickness_test.png) do copy /Y ..\base\docs\%f docs\
cl /nologo /c /O2 /MD zlib-1.3.1\*.c
lib /nologo /out:zlib.lib adler32.obj compress.obj crc32.obj deflate.obj infback.obj inffast.obj inflate.obj inftrees.obj trees.obj uncompr.obj zutil.obj
cl /nologo /c /O2 /MD /Dzcalloc=original_zcalloc /Dzcfree=original_zcfree /Fo:zutil_probe.obj zlib-1.3.1\zutil.c
set probes=..\..\tests\components
set opt=/nologo /std:c++23 /utf-8 /EHsc /O2 /MD /Izlib-1.3.1
```

先设置 `set v=..\base\vendor` 和 `set tag=base`，执行下列命令。再设置 `set v=..\..\vendor` 和 `set tag=current`，重新执行整个命令块。

```bat
set inc=/I%v%\pzcharts\include /I%v%\pzimage\include /I%v%\httpserver\include /I%v%\pzzip\include
cl %opt% %inc% %probes%\bench.cpp %v%\pzzip\src\pzzip.cpp %v%\pzcharts\src\svg_chart.cpp %v%\pzcharts\src\svg_stats.cpp zlib.lib /Fe:bench_%tag%.exe
cl %opt% %inc% %probes%\unwind.cpp %v%\pzzip\src\pzzip.cpp %v%\pzimage\src\pzpng.cpp zutil_probe.obj zlib.lib /Fe:unwind_%tag%.exe
bench_%tag%.exe && copy /Y line.svg %tag%.svg
unwind_%tag%.exe
unwind_%tag%.exe docs\line_thickness_test.png
```

最后执行 `fc /b base.svg current.svg`，要求输出逐字节相同。基准程序检查 ZIP 两种写入模式的回读结果、Office XML 的两种读取结果和读取失败后的输出。每个计时段预热一次，再报告五轮耗时、普通 `operator new` 调用次数和请求字节数。统计不含 zlib 的 C 分配，耗时包含结果比较。

异常探针分别执行流式 ZIP 写入和 PNG 解码。在 zlib 已持有分配时，下一次 C++ 分配抛出 `std::bad_alloc`。退出码 0 代表栈展开完成后所有 zlib 分配均已释放，1 代表仍有分配，2 代表未触发异常。原始版本可复现退出码 1，当前版本的两个场景均要求退出码 0。
