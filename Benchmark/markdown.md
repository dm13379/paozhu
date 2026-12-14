# Markdown 文件渲染对照

在仓库根目录打开 x64 Native Tools PowerShell，将 `aa32bb45` 的原始源码放在 `.proof/base`。输入文件始终使用同一份原始 README。两次编译均使用 MSVC 19.52、C++23 和 `/O2`。

```powershell
New-Item -ItemType Directory -Force .proof/app
Push-Location .proof/app
cl /nologo /std:c++23 /utf-8 /EHsc /O2 /D_CRT_SECURE_NO_WARNINGS /DMARKDOWN_BASELINE /I../base/libs/markdown ../../Benchmark/markdown.cpp ../base/libs/markdown/markdown2html.cpp /Fe:mdold.exe
cl /nologo /std:c++23 /utf-8 /EHsc /O2 /D_CRT_SECURE_NO_WARNINGS /I../../libs/markdown ../../Benchmark/markdown.cpp ../../libs/markdown/markdown2html.cpp /Fe:mdnew.exe
foreach ($i in 1..5) {
    .\mdold.exe ../base/README_CN.md mdold.html
    .\mdnew.exe ../base/README_CN.md mdnew.html
}
Get-FileHash mdold.html,mdnew.html
Pop-Location
```

每组运行 7 轮，每轮 200 次读取、解析与响应字符串追加。计数器记录普通 `operator new` 请求的次数和字节数，包括解析结果的所有权成本。控制器实际使用内嵌 Markdown，实验改用文件输入以同时测量 `parserfile`，未测 HTTP 服务吞吐量。

| 方案 | 单次分配 | 单次申请字节 | 5 组各自的轮耗时中位数（毫秒） |
|---|---:|---:|---|
| 原始文件读取、堆上解析器、返回副本 | 124 | 216123 | 44.390、43.569、44.144、43.832、44.967 |
| 预留尾部填充、直接读取、局部解析器、同步追加 | 121 | 151654 | 43.586、42.747、43.062、40.311、41.421 |

两份输出的 SHA-256 均为 `922F9AEBF6832F70300BDF9B56667623A8690CB530C9281BD60CD610FC3217BC`。单轮耗时区间分别为 40.642–61.004 和 37.921–56.724 毫秒，存在重叠。选择新实现的依据是分配量下降且渲染结果一致。解析器持有 HTML 直到同步追加完成，原有返回副本接口仍可供需要独立生命周期的调用方使用。
