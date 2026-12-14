# WebSocket ingress measurements

Use an untouched source tree for the control and the current tree for the candidate. Run in an empty, writable build directory. The old parser header includes the full session API, so put Asio, OpenSSL and zlib on the include path for the control. Both runs use the same zlib and compiler flags.

In an x64 Visual Studio developer shell, set ROOT to the source under test, PROBE to the current tests/ws_ingress directory and ZLIB to the directory containing zlib.h and zlib.lib. For the unmodified tree leave GUARD empty. For the candidate set GUARD=/DGUARDED.

```bat
set SRC=%ROOT%\vendor\httpserver\src
set OPT=/nologo /std:c++23 /MD /EHsc /O2 /utf-8 /D_WIN32_WINNT=0x0601 /I%ROOT%\common /I%ROOT%\vendor\httpserver\include /I%ZLIB%
cl %OPT% /c %SRC%\ws_parser.cpp %SRC%\ws_wire.cpp %SRC%\server_localvar.cpp
cl %OPT% %PROBE%\bench.cpp ws_parser.obj ws_wire.obj server_localvar.obj %ZLIB%\zlib.lib && bench.exe
cl %OPT% %GUARD% %PROBE%\cancel.cpp ws_parser.obj ws_wire.obj server_localvar.obj %ZLIB%\zlib.lib && cancel.exe
```

The prototype used the unchanged message record in a standalone header on both sides to isolate parsing from networking dependencies. The release tree now includes that header directly. The benchmark checks binary payloads and event order on every pop. Each round uses one parser for 262,144 masked four-byte binary frames. Counts include parser construction and all batches in a round. The counter intercepts ordinary scalar operator new, excluding C allocations and aligned overloads.

MSVC 14.52 x64, C++23, /O2, zlib 1.3.1, five runs. Values below are median ns/frame [min, max], then allocation calls per round. Other builds ran on the same host during sampling.

| Frames per feed | Erase first element | Vector with cursors | deque |
|---|---|---|---|
| 1 | 90.84 [89.62, 91.21], 2 | 87.75 [83.99, 147.63], 2 | 86.70 [85.21, 87.54], 5 |
| 16 | 114.52 [113.08, 115.44], 10 | 98.58 [93.83, 107.46], 10 | 93.78 [92.47, 100.37], 23 |
| 256 | 500.46 [484.98, 517.08], 17 | 108.69 [53.68, 128.41], 17 | 125.97 [124.91, 127.40], 267 |

The parser grew from 416 to 432 bytes. The deque prototype took 448 bytes and increased allocations. Retaining vectors and compacting after half the queue drains removes repeated shifts while preserving the original allocation counts in this workload. Single-frame results overlap. These measurements do not establish end-to-end throughput. Recompile consumers of ws_parser because its layout changed.

The second probe feeds a real masked binary frame with a two-byte spill threshold, pops the resulting file, suspends on an Asio timer, then destroys the context. The control reported 10 stranded files in 10 attempts and removed them. The candidate left zero files. Ten additional handoffs retained the file for explicit removal by the receiver. The probe isolates ownership during suspension. It does not open a WebSocket connection.

The parser owns queued files. After pop, the server owns a pending delivery until synchronous push succeeds or the coroutine hook accepts the message. A successful synchronous pop or a coroutine hook transfers file deletion responsibility to application code. The built-in examples discard spilled content and remove their temporary files. On shutdown the server only reclaims undelivered files. In-flight counters move into coroutine arguments so they are released even if dispatch never starts.
