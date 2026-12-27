#ifndef BAAS_CPP_THREADPOOL_H_
#define BAAS_CPP_THREADPOOL_H_

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "BAASExceptions.h"

BAAS_NAMESPACE_BEGIN

class ThreadPool {
private:
    void worker_loop()
    {
        while (true) {
            std::function<void()> func;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]() {
                    return m_shutdown || !m_queue.empty();
                });
                if (m_queue.empty()) {
                    if (m_shutdown) {
                        return;
                    }
                    continue;
                }
                func = std::move(m_queue.front());
                m_queue.pop();
            }
            func();
        }
    }

    bool m_shutdown = false;
    std::queue<std::function<void()>> m_queue;
    std::vector<std::thread> m_threads;
    std::mutex m_mutex;
    std::mutex m_shutdown_mutex;
    std::condition_variable m_cv;

public:
    explicit ThreadPool(int n_threads)
    {
        const std::size_t count = n_threads > 0 ? static_cast<std::size_t>(n_threads) : std::size_t{1};
        m_threads.reserve(count);
        try {
            for (std::size_t i = 0; i < count; ++i) {
                m_threads.emplace_back([this]() { worker_loop(); });
            }
        } catch (...) {
            shutdown();
            throw;
        }
    }

    ~ThreadPool()
    {
        shutdown();
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    // Workers are started eagerly in the constructor; retained as an idempotent no-op for legacy callers.
    void init() noexcept
    {
    }

    void shutdown()
    {
        std::lock_guard<std::mutex> shutdown_lock(m_shutdown_mutex);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_shutdown = true;
        }
        m_cv.notify_all();

        for (auto& worker : m_threads) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        m_threads.clear();
    }

    template <typename F, typename... Args>
    auto submit(
            F&& f,
            Args&&... args
    ) -> std::future<std::invoke_result_t<F, Args...>>
    {
        using ReturnType = std::invoke_result_t<F, Args...>;
        auto task_fn = std::make_shared<std::function<ReturnType()>>(
                std::bind(std::forward<F>(f), std::forward<Args>(args)...)
        );
        auto promise = std::make_shared<std::promise<ReturnType>>();
        std::future<ReturnType> future = promise->get_future();

        // Destroy the bound callable before signaling the promise so any captured
        // resources (such as shared_ptr handles) are already released when future.get() returns.
        std::function<void()> wrapper_func = [task_fn, promise]() {
            std::function<ReturnType()> fn = std::move(*task_fn);
            *task_fn = nullptr;
            try {
                if constexpr (std::is_void_v<ReturnType>) {
                    fn();
                    fn = nullptr;
                    promise->set_value();
                } else if constexpr (std::is_reference_v<ReturnType>) {
                    ReturnType result = fn();
                    fn = nullptr;
                    promise->set_value(result);
                } else {
                    ReturnType result = fn();
                    fn = nullptr;
                    promise->set_value(std::move(result));
                }
            } catch (...) {
                fn = nullptr;
                promise->set_exception(std::current_exception());
            }
        };

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_shutdown) {
                throw RuntimeError("Cannot submit task to a shut down ThreadPool.");
            }
            m_queue.push(std::move(wrapper_func));
        }
        m_cv.notify_one();

        return future;
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_THREADPOOL_H_
