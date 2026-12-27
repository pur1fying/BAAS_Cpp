#include "host/BAASBattleControlToken.h"

#include <utility>

BAAS_NAMESPACE_BEGIN

void BAASBattleControlToken::request_cancel(const std::string& reason)
{
    std::vector<std::function<void()>> callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_.load(std::memory_order_relaxed)) {
            return;
        }
        cancel_reason_ = reason.empty() ? std::string("cancelled") : reason;
        cancelled_.store(true, std::memory_order_release);
        paused_.store(false, std::memory_order_release);
        callbacks.swap(cancel_callbacks_);
    }
    cv_.notify_all();

    for (const auto& cb : callbacks) {
        if (cb) {
            try {
                cb();
            } catch (...) {
            }
        }
    }
}

std::string BAASBattleControlToken::cancel_reason() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return cancel_reason_;
}

void BAASBattleControlToken::throw_if_cancelled() const
{
    if (!cancelled_.load(std::memory_order_acquire)) {
        return;
    }
    const std::string reason = cancel_reason();
    throw BAASRunCancelledError(reason.empty() ? std::string("Run cancelled") : reason);
}

void BAASBattleControlToken::wait_until_cancelled() const
{
    if (cancelled_.load(std::memory_order_acquire)) {
        return;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this]() { return cancelled_.load(std::memory_order_acquire); });
}

bool BAASBattleControlToken::wait_until_cancelled_for(std::chrono::milliseconds timeout) const
{
    if (cancelled_.load(std::memory_order_acquire)) {
        return true;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [this]() {
        return cancelled_.load(std::memory_order_acquire);
    });
}

void BAASBattleControlToken::request_pause() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (cancelled_.load(std::memory_order_relaxed)) {
        return;
    }
    paused_.store(true, std::memory_order_release);
}

void BAASBattleControlToken::resume() noexcept
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        paused_.store(false, std::memory_order_release);
    }
    cv_.notify_all();
}

bool BAASBattleControlToken::wait_while_paused() const
{
    if (!paused_.load(std::memory_order_acquire)) {
        return !cancelled_.load(std::memory_order_acquire);
    }
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait(lock, [this]() {
        return !paused_.load(std::memory_order_acquire) ||
               cancelled_.load(std::memory_order_acquire);
    });
    return !cancelled_.load(std::memory_order_acquire);
}

bool BAASBattleControlToken::wait_while_paused_for(std::chrono::milliseconds timeout) const
{
    if (!paused_.load(std::memory_order_acquire)) {
        return !cancelled_.load(std::memory_order_acquire);
    }
    std::unique_lock<std::mutex> lock(mutex_);
    const bool woken = cv_.wait_for(lock, timeout, [this]() {
        return !paused_.load(std::memory_order_acquire) ||
               cancelled_.load(std::memory_order_acquire);
    });
    return woken && !cancelled_.load(std::memory_order_acquire);
}

void BAASBattleControlToken::on_cancel(std::function<void()> callback)
{
    if (!callback) {
        return;
    }
    bool invoke_now = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_.load(std::memory_order_acquire)) {
            invoke_now = true;
        } else {
            cancel_callbacks_.push_back(std::move(callback));
        }
    }
    if (invoke_now) {
        try {
            callback();
        } catch (...) {
        }
    }
}

BAAS_NAMESPACE_END
