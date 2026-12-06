#pragma once

#include <atomic>
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace apexnet {

// The caller owns the simulation and waits for each packet phase to finish
// before it changes membership or processes another inbound datagram.
class PacketWorkers {
public:
    explicit PacketWorkers(unsigned threads) {
        try {
            for (unsigned i = 1; i < threads; ++i)
                workers_.emplace_back([this] { worker(); });
        } catch (...) {
            stop();
            throw;
        }
    }
    ~PacketWorkers() { stop(); }
    PacketWorkers(const PacketWorkers&) = delete;
    PacketWorkers& operator=(const PacketWorkers&) = delete;

    template<class Work>
    void for_each(std::size_t size, Work work) {
        if (workers_.empty() || size < 2) {
            for (std::size_t i = 0; i < size; ++i)
                work(i);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            work_ = std::move(work);
            size_ = size;
            next_ = 0;
            running_ = workers_.size();
            error_ = nullptr;
            ++generation_;
        }
        ready_.notify_all();
        run_work();
        std::unique_lock<std::mutex> lock(mutex_);
        done_.wait(lock, [&] { return running_ == 0; });
        work_ = {};
        if (error_)
            std::rethrow_exception(error_);
    }

private:
    void worker() {
        std::size_t previous = 0;
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            ready_.wait(lock, [&] { return stopping_ || generation_ != previous; });
            if (stopping_)
                return;
            previous = generation_;
            lock.unlock();
            run_work();
            lock.lock();
            if (--running_ == 0)
                done_.notify_one();
        }
    }

    void run_work() {
        try {
            for (std::size_t i = next_.fetch_add(1); i < size_; i = next_.fetch_add(1))
                work_(i);
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!error_)
                error_ = std::current_exception();
        }
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_all();
        for (auto& worker : workers_)
            worker.join();
    }

    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable ready_, done_;
    std::function<void(std::size_t)> work_;
    std::atomic<std::size_t> next_{0};
    std::size_t size_ = 0, generation_ = 0, running_ = 0;
    std::exception_ptr error_;
    bool stopping_ = false;
};

} // namespace apexnet
