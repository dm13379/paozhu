# Session writer experiment

The probe calls the public client_session::async_send_writer overloads on a loopback TCP pair.
It changes a string after constructing the awaitable and before awaiting it, then checks the
resized binary payload. It also checks empty writes, an HTTP/2 HEADERS frame at the send
queue boundary and the closed socket result. The timed section uses all three single-buffer
overloads in rotation. Each printed sample is the elapsed time in microseconds for 3,000
writes of 4,096 bytes with a blocking read and byte comparison after each write. This
measures a round trip through the local socket stack, including the receiver's work.
It does not measure TLS, wire-level HTTP/2 delivery or cancellation.

## Reproduction on Windows

Use an x64 Visual Studio developer shell, Python 3 and a Release x64-windows vcpkg prefix
with Asio, Brotli, OpenSSL and zlib. Run from the repository root. The first argument is
a source tree. Use an archive of aa32bb4519d2b4c8e329eca7343402a00a27f328 for the original
source. The extraction of selected server and router definitions depends on their signatures
in this revision. It leaves the source tree untouched. The last directory holds generated
translation units, objects and probe.exe.

~~~powershell
python tests/session_writer/run.py . build/vcpkg_installed/x64-windows .proof/writer
~~~

For a proposed implementation add --writer path/to/client_session.cpp and use a separate
output directory. Run the two executables in alternating order with the dependency bin
directory on PATH. Compare payload correctness and distributions, including their overlap.
The tool reports the object and executable sizes. These include dependencies.

## Decision

The candidate replaced three coroutine bodies with a single coroutine taking a variant
of a string reference, string view or byte span. A reference must be resolved at coroutine
start. The byte overload has distinct cancellation semantics on exceptions. The prototype
preserved both distinctions. The two-buffer gather write was left unchanged.

On Windows x64, MSVC 18 Community toolchain in C++23 preview mode with /O2 /MD /Gy /Gw,
Asio 1.32.0, OpenSSL 3.4.8 and zlib 1.3.1, both implementations passed the probe. The
experiment linked a local /MD zlib build and conda-forge OpenSSL. The runner accepts a
single vcpkg prefix for reproduction, so absolute sizes and times can vary.

After one initial run per executable, three interleaved runs produced the following samples.

| Implementation | Run | Microseconds |
|---|---|---|
| Original | 1 | 23803, 24644, 23497, 23471, 24145 |
| Original | 2 | 24117, 29099, 27558, 23654, 24539 |
| Original | 3 | 24201, 23767, 23810, 24077, 23709 |
| Candidate | 1 | 24451, 24172, 24650, 24074, 24122 |
| Candidate | 2 | 27485, 27607, 23888, 24500, 33306 |
| Candidate | 3 | 24693, 26599, 24138, 24926, 29834 |

The median rose from 24,077 to 24,650 microseconds with overlapping ranges. The probe
executable shrank from 438,272 to 433,152 bytes. The writer object shrank from 8,038,037
to 8,035,753 bytes. This small size reduction and uncertain timing benefit did not justify
runtime variant dispatch and added lifetime complexity. The original implementation
remains in production. The experimental candidate was discarded.
