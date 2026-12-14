// Measure shutdown primitives in isolation, excluding thread creation and server teardown.
// Run in a VS developer prompt from the repository root:
// cl /nologo /std:c++23 /utf-8 /EHsc /O2 Benchmark/thread_shutdown.cpp && thread_shutdown.exe
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <latch>
#include <mutex>
#include <thread>
#include <vector>

using namespace std::chrono;

template<bool timer>
void measure(bool interrupt)
{
    std::mutex gate;
    std::condition_variable signal;
    bool stopped = false;
    const int count = timer ? 1 : 4;
    std::latch ready(count);
    std::vector<std::thread> threads;
    for (int i = 0; i < count; ++i)
    {
        threads.emplace_back([&]
        {
            std::unique_lock lock(gate);
            auto end = steady_clock::now() + seconds(4);
            ready.count_down();
            if constexpr (timer)
            {
                if (interrupt)
                    signal.wait_until(lock, end, [&] { return stopped; });
                else
                {
                    lock.unlock();
                    std::this_thread::sleep_until(end);
                }
            }
            else
                signal.wait(lock, [&] { return stopped; });
        });
    }
    ready.wait();
    auto begin = steady_clock::now();
    {
        std::lock_guard lock(gate);
        stopped = true;
    }
    signal.notify_all();
    if (!interrupt && !timer)
        std::this_thread::sleep_for(milliseconds(100));
    for (auto &thread : threads)
        thread.join();
    std::cout << (timer ? "timer" : "pool") << (interrupt ? " direct " : " original ")
              << duration_cast<microseconds>(steady_clock::now() - begin).count() << " us\n";
}

int main()
{
    for (int trial = 0; trial < 3; ++trial)
        for (bool direct : {false, true})
        {
            measure<false>(direct);
            measure<true>(direct);
        }
}
