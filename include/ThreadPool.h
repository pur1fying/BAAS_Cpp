#ifndef BAAS_CPP_THREADPOOL_H_
#define BAAS_CPP_THREADPOOL_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "SafeQueue.h"

BAAS_NAMESPACE_BEGIN

class ThreadPool {
private:
    class ThreadWorker {
    private:
        int m_id;
        ThreadPool* m_pool;

    public:
        ThreadWorker(
                ThreadPool* pool,
                int id
        )
            : m_id(id),
              m_pool(pool)
        {
            (void)m_id;
        }

        void operator()()
        {
            while (true) {
                std::function<void()> func;
                {
                    std::unique_lock<std::mutex> lock(m_pool->m_conditional_mutex);
                    m_pool->m_conditional_lock.wait(lock, [this]() {
                        return m_pool->m_shutdown.load() || !m_pool->m_queue.empty();
                    });
                    if (!m_pool->m_queue.pop(func)) {
                        if (m_pool->m_shutdown.load()) {
                            return;
                        }
                        continue;
                    }
                }
                func();
            }
        }
    };

    std::atomic<bool> m_shutdown{false};
    SafeQueue<std::function<void()>> m_queue;
    std::vector<std::thread> m_threads;
    std::mutex m_conditional_mutex;
    std::condition_variable m_conditional_lock;

public:
    explicit ThreadPool(int n_threads)
        : m_shutdown(false),
          m_threads(static_cast<std::size_t>(n_threads > 0 ? n_threads : 0))
    {
    }

    ~ThreadPool()
    {
        shutdown();
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    void init()
    {
        for (std::size_t i = 0; i < m_threads.size(); ++i) {
            m_threads[i] = std::thread(ThreadWorker(this, static_cast<int>(i)));
        }
    }

    void shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(m_conditional_mutex);
            m_shutdown.store(true);
        }
        m_conditional_lock.notify_all();

        for (std::size_t i = 0; i < m_threads.size(); ++i) {
            if (m_threads[i].joinable()) {
                m_threads[i].join();
            }
        }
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
            std::lock_guard<std::mutex> lock(m_conditional_mutex);
            m_queue.push(std::move(wrapper_func));
        }
        m_conditional_lock.notify_one();

        return future;
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_THREADPOOL_H_
