#include "ngramlut/lookup_runtime.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

namespace ngramlut {

Status PrefetchHandle::finish(std::chrono::milliseconds timeout) {
    if (finished_) {
        return finish_status_;
    }
    if (futures_.empty()) {
        finished_ = true;
        finish_status_ = Status::success();
        return finish_status_;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (auto& future : futures_) {
        if (!future.valid()) {
            finish_status_ = Status::failure(StatusCode::NotSubmitted, "invalid row future");
            finished_ = true;
            return finish_status_;
        }
        if (future.wait_until(deadline) == std::future_status::timeout) {
            return Status::failure(StatusCode::DeadlineExceeded,
                                   "row prefetch did not finish before deadline");
        }
    }

    results_.clear();
    results_.reserve(futures_.size());
    finish_status_ = Status::success();
    for (auto& future : futures_) {
        auto result = future.get();
        if (!result.status.ok() && finish_status_.ok()) {
            finish_status_ = result.status;
        }
        results_.push_back(std::move(result));
    }

    finished_ = true;
    return finish_status_;
}

const RowPayload* PrefetchHandle::row(std::size_t index) const {
    if (!finished_ || index >= results_.size()) {
        return nullptr;
    }
    const auto& result = results_[index];
    return result.status.ok() ? result.row.get() : nullptr;
}

LookupRuntime::LookupRuntime(CacheConfig config, std::shared_ptr<ITransport> transport)
    : config_(config), transport_(std::move(transport)) {
    if (!transport_) {
        throw std::invalid_argument("transport must not be null");
    }
    if (config_.worker_count == 0) {
        config_.worker_count = 1;
    }
    workers_.reserve(config_.worker_count);
    for (std::size_t i = 0; i < config_.worker_count; ++i) {
        workers_.emplace_back([this](std::stop_token) { worker_loop(); });
    }
}

LookupRuntime::~LookupRuntime() { shutdown(); }

void LookupRuntime::shutdown() {
    {
        std::lock_guard lock(mutex_);
        if (stopping_) {
            return;
        }
        stopping_ = true;
        while (!tasks_.empty()) {
            auto task = tasks_.top();
            tasks_.pop();

            const auto flight_it = flights_.find(task.key);
            if (flight_it == flights_.end() || flight_it->second != task.flight ||
                task.generation != task.flight->generation || task.flight->reading) {
                continue;
            }

            task.flight->promise->set_value(
                {Status::failure(StatusCode::ShuttingDown, "lookup runtime is stopping"), nullptr});
            flights_.erase(flight_it);
        }
    }
    cv_.notify_all();
    workers_.clear();
}

std::shared_ptr<LookupClient> LookupRuntime::create_client() {
    return std::make_shared<LookupClient>(shared_from_this());
}

PrefetchHandle LookupClient::prefetch(const PrefetchRequest& request) {
    return runtime_->prefetch(request);
}

PrefetchHandle LookupRuntime::prefetch(const PrefetchRequest& request) {
    PrefetchHandle handle;
    handle.row_ids_ = request.row_ids;
    handle.futures_.reserve(request.row_ids.size());
    rows_requested_.fetch_add(request.row_ids.size(), std::memory_order_relaxed);

    std::unique_lock lock(mutex_);
    if (stopping_) {
        for (std::size_t i = 0; i < request.row_ids.size(); ++i) {
            auto promise = std::make_shared<std::promise<RowReadResult>>();
            promise->set_value({Status::failure(StatusCode::ShuttingDown), nullptr});
            handle.futures_.push_back(promise->get_future().share());
        }
        return handle;
    }

    for (const auto row_id : request.row_ids) {
        RowKey key{request.table_version, row_id};

        const auto cache_it = cache_.find(key);
        if (cache_it != cache_.end()) {
            lru_.splice(lru_.begin(), lru_, cache_it->second.lru_it);
            cache_it->second.lru_it = lru_.begin();
            auto promise = std::make_shared<std::promise<RowReadResult>>();
            promise->set_value({Status::success(), cache_it->second.payload});
            handle.futures_.push_back(promise->get_future().share());
            cache_hits_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        auto flight_it = flights_.find(key);
        if (flight_it != flights_.end()) {
            auto& flight = flight_it->second;
            if (!flight->reading &&
                static_cast<int>(request.priority) < static_cast<int>(flight->priority)) {
                flight->priority = request.priority;
                ++flight->generation;
                tasks_.push(Task{key, flight->priority, next_sequence_++,
                                 flight->generation, flight});
            }
            handle.futures_.push_back(flight->future);
            coalesced_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        auto promise = std::make_shared<std::promise<RowReadResult>>();
        auto flight = std::make_shared<Flight>();
        flight->promise = promise;
        flight->future = promise->get_future().share();
        flight->priority = request.priority;

        const auto sequence = next_sequence_++;
        flights_.emplace(key, flight);
        tasks_.push(Task{key, request.priority, sequence, flight->generation, flight});
        handle.futures_.push_back(flight->future);
        unique_misses_.fetch_add(1, std::memory_order_relaxed);
    }

    lock.unlock();
    cv_.notify_all();
    return handle;
}

void LookupRuntime::worker_loop() {
    std::unique_lock lock(mutex_);
    while (true) {
        cv_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
        if (stopping_) {
            return;
        }

        auto task = tasks_.top();
        tasks_.pop();

        const auto flight_it = flights_.find(task.key);
        if (flight_it == flights_.end() || flight_it->second != task.flight ||
            task.generation != task.flight->generation || task.flight->reading) {
            continue;
        }
        task.flight->reading = true;
        lock.unlock();

        transport_reads_.fetch_add(1, std::memory_order_relaxed);
        RowReadResult result;
        try {
            result = transport_->read(task.key.version, task.key.row_id);
        } catch (const std::exception& error) {
            result = {Status::failure(StatusCode::TransportError, error.what()), nullptr};
        } catch (...) {
            result = {Status::failure(StatusCode::TransportError, "transport threw unknown exception"),
                      nullptr};
        }
        if (!result.status.ok()) {
            transport_errors_.fetch_add(1, std::memory_order_relaxed);
        }

        lock.lock();
        const auto current = flights_.find(task.key);
        if (current != flights_.end() && current->second == task.flight) {
            if (result.status.ok() && result.row) {
                if (config_.max_rows > 0) {
                    while (cache_.size() >= config_.max_rows && !lru_.empty()) {
                        auto victim = std::prev(lru_.end());
                        cache_.erase(*victim);
                        lru_.pop_back();
                    }
                    if (cache_.size() < config_.max_rows) {
                        auto lru_it = lru_.insert(lru_.begin(), task.key);
                        cache_.emplace(task.key, CacheEntry{result.row, lru_it});
                    }
                }
            }
            task.flight->promise->set_value(result);
            flights_.erase(current);
        }
    }
}

LookupStats LookupRuntime::stats() const {
    return LookupStats{
        rows_requested_.load(std::memory_order_relaxed),
        unique_misses_.load(std::memory_order_relaxed),
        cache_hits_.load(std::memory_order_relaxed),
        coalesced_.load(std::memory_order_relaxed),
        transport_reads_.load(std::memory_order_relaxed),
        transport_errors_.load(std::memory_order_relaxed),
    };
}

std::size_t LookupRuntime::cache_size() const {
    std::lock_guard lock(mutex_);
    return cache_.size();
}

}  // namespace ngramlut
