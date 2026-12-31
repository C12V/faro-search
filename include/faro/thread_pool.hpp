#pragma once

#include <atomic>
#include <cstddef>
#include <thread>
#include <vector>

namespace faro {

template <typename Fn>
void parallel_for_chunks(std::size_t total, std::size_t num_threads, Fn&& fn) {
    if (total == 0) return;
    const std::size_t workers = (num_threads <= 1 || total < 4) ? 1 : (num_threads < total ? num_threads : total);
    if (workers == 1) {
        for (std::size_t i = 0; i < total; ++i) fn(i, 0u);
        return;
    }
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (std::size_t tid = 0; tid < workers; ++tid) {
        threads.emplace_back([&, tid]() {
            while (true) {
                const std::size_t idx = next.fetch_add(1, std::memory_order_relaxed);
                if (idx >= total) break;
                fn(idx, tid);
            }
        });
    }
    for (auto& t : threads) t.join();
}

}
