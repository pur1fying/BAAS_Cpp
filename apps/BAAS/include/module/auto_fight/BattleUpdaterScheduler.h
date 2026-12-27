#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_BATTLEUPDATERSCHEDULER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_BATTLEUPDATERSCHEDULER_H_

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "ThreadPool.h"
#include "module/auto_fight/auto_fight_d.h"

BAAS_NAMESPACE_BEGIN

class BattleUpdaterScheduler {
public:
    using TaskFn = std::function<UpdaterResult(std::uint8_t, const UpdaterRoundRequest&)>;
    using CompletionFn = std::function<bool(const CompletedUpdate&)>;
    using ErrorFn = std::function<void(std::uint8_t, const std::string&)>;

    explicit BattleUpdaterScheduler(int max_threads)
        : max_threads_((std::max)(1, max_threads)),
          pool_(std::make_unique<ThreadPool>(max_threads_))
    {
        completed_.reserve(in_flight_.size());
        pool_->init();
    }

    ~BattleUpdaterScheduler()
    {
        shutdown();
    }

    BattleUpdaterScheduler(const BattleUpdaterScheduler&) = delete;
    BattleUpdaterScheduler& operator=(const BattleUpdaterScheduler&) = delete;

    void drain_in_flight()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&]() {
            return running_count_ == 0;
        });
        completed_.clear();
    }

    void shutdown()
    {
        drain_in_flight();
        if (pool_) {
            pool_->shutdown();
            pool_.reset();
        }
    }

    [[nodiscard]] bool is_in_flight(std::uint8_t updater_idx) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return updater_idx < in_flight_.size() && in_flight_[updater_idx];
    }

    // Dispatches candidate updaters for request->round_id without double-submitting any updater
    // still running from an earlier round, pops all queued completions per wakeup, discards stale
    // rounds, and returns true immediately (0ms delay) when on_current_round_complete returns true.
    bool run_round(
            const std::vector<std::uint8_t>& ordered_indices,
            const std::shared_ptr<const UpdaterRoundRequest>& request,
            const TaskFn& run_updater,
            const CompletionFn& on_current_round_complete,
            const ErrorFn& on_error = {}
    )
    {
        if (!request || !pool_) {
            return false;
        }
        const std::uint64_t round_id = request->round_id;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            completed_.clear();
        }

        int pending_this_round = 0;

        for (const std::uint8_t idx : ordered_indices) {
            for (;;) {
                std::vector<CompletedUpdate> ready;
                bool should_submit = false;
                bool skip_busy_updater = false;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (!completed_.empty()) {
                        ready.reserve(completed_.size());
                        for (auto& item : completed_) {
                            ready.push_back(std::move(item));
                        }
                        completed_.clear();
                    }
                    if (ready.empty()) {
                        if (idx >= in_flight_.size() || in_flight_[idx]) {
                            skip_busy_updater = true;
                        } else if (running_count_ < max_threads_) {
                            in_flight_[idx] = true;
                            ++running_count_;
                            ++pending_this_round;
                            should_submit = true;
                        } else {
                            cv_.wait(lock, [&]() {
                                return !completed_.empty() || running_count_ < max_threads_;
                            });
                            continue;
                        }
                    }
                }

                for (const auto& item : ready) {
                    if (item.round_id != round_id) {
                        continue;
                    }
                    --pending_this_round;
                    if (on_current_round_complete && on_current_round_complete(item)) {
                        return true;
                    }
                }

                if (skip_busy_updater) {
                    break;
                }
                if (should_submit) {
                    try {
                        pool_->submit([this, idx, request, run_updater, on_error]() {
                            struct CompletionGuard {
                                BattleUpdaterScheduler* self;
                                std::uint8_t updater_idx;
                                std::uint64_t req_round_id;
                                UpdaterResult* result;

                                ~CompletionGuard() noexcept
                                {
                                    {
                                        std::lock_guard<std::mutex> lock(self->mutex_);
                                        try {
                                            self->completed_.push_back(CompletedUpdate{
                                                updater_idx,
                                                req_round_id,
                                                std::move(*result)
                                            });
                                        } catch (...) {
                                        }
                                        self->in_flight_[updater_idx] = false;
                                        --self->running_count_;
                                    }
                                    self->cv_.notify_all();
                                }
                            };

                            UpdaterResult output;
                            CompletionGuard guard{this, idx, request->round_id, &output};
                            try {
                                output = run_updater(idx, *request);
                            } catch (const std::exception& e) {
                                if (on_error) {
                                    try {
                                        on_error(idx, e.what());
                                    } catch (...) {
                                    }
                                }
                            } catch (...) {
                                if (on_error) {
                                    try {
                                        on_error(idx, "Unknown non-std::exception updater error");
                                    } catch (...) {
                                    }
                                }
                            }
                        });
                    } catch (...) {
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            in_flight_[idx] = false;
                            --running_count_;
                        }
                        --pending_this_round;
                        cv_.notify_all();
                        throw;
                    }
                    break;
                }
            }
        }

        while (pending_this_round > 0) {
            std::vector<CompletedUpdate> batch;
            bool no_running_tasks = false;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [&]() {
                    return !completed_.empty() || running_count_ == 0;
                });
                if (!completed_.empty()) {
                    batch.reserve(completed_.size());
                    for (auto& item : completed_) {
                        batch.push_back(std::move(item));
                    }
                    completed_.clear();
                }
                no_running_tasks = (running_count_ == 0);
            }
            for (const auto& item : batch) {
                if (item.round_id != round_id) {
                    continue;
                }
                --pending_this_round;
                if (on_current_round_complete && on_current_round_complete(item)) {
                    return true;
                }
            }
            if (batch.empty() && no_running_tasks) {
                break;
            }
        }

        return false;
    }

private:
    int max_threads_;
    std::unique_ptr<ThreadPool> pool_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    int running_count_ = 0;
    std::array<bool, 64> in_flight_{};
    std::vector<CompletedUpdate> completed_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_BATTLEUPDATERSCHEDULER_H_
