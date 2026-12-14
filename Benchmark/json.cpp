// From the repository root, build this file against each checkout's request.cpp:
// cl /std:c++23 /utf-8 /EHsc /O2 /Ivendor/httpserver/include vendor/httpserver/src/request.cpp Benchmark/json.cpp /Fe:json.exe
// json.exe libs/types/json_ref_obj.json output.bin
// Compare both output files byte for byte. Timings include equality checks.
#include "request.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <new>

static std::size_t allocations;

void *operator new(std::size_t n)
{
    ++allocations;
    if (void *p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}

void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

int main(int argc, char **argv)
{
    if (argc != 3)
        return 1;
    std::ifstream input(argv[1]);
    std::ofstream outputs(argv[2], std::ios::binary);
    outputs.exceptions(std::ios::failbit | std::ios::badbit);
    http::obj_val flat, nested;
    flat["msg"] = "insert 3 row";
    flat["status"] = "ok,insert";
    flat["num"] = 1234;
    flat["size"] = static_cast<unsigned int>(sizeof(flat));
    nested.from_json(std::string(std::istreambuf_iterator<char>(input), {}));

    auto measure = [&](const char *name, const http::obj_val &value, int iterations) {
        for (auto encode : {&http::obj_val::to_json, &http::obj_val::to_json_uncode})
        {
            allocations = 0;
            const auto reference = (value.*encode)();
            const auto count = allocations;
            outputs << reference << '\n';
            std::array<double, 7> samples;
            for (auto &sample : samples)
            {
                const auto start = std::chrono::steady_clock::now();
                for (int i = 0; i < iterations; ++i)
                    if ((value.*encode)() != reference)
                        throw std::runtime_error("inconsistent serialization");
                sample = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / iterations;
            }
            std::ranges::sort(samples);
            std::printf("%s %s: %zu bytes, %zu allocations, %.1f ns [%.1f, %.1f]\n", name,
                        encode == &http::obj_val::to_json ? "escaped" : "raw", reference.size(), count,
                        samples[3], samples.front(), samples.back());
        }
    };
    measure("testjson", flat, 200000);
    measure("json_ref_obj", nested, 10000);
}
