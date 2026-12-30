// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "files.h"

#include <c10/core/InferenceMode.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <thread>

namespace lips {

// A finish command is queued behind the last clip. On cancel, results of a
// running prediction must never reach the next preview or recording folder.
class Dictation {
public:
    using Predict = std::function<std::string(const Clip&)>;
    struct Output {
        std::function<void(const std::string&)> text;
        std::function<void(int64_t)> finished;
        std::function<void(const std::exception&)> failed;
    };

private:
    using Clock = std::chrono::steady_clock;
    struct Job {
        uint64_t generation;
        Clip clip;
        int64_t finish;
        Clock::time_point ended = Clock::now();
    };
    Predict predict_;
    Output output_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Job> queue_;
    uint64_t generation_ = 0;
    bool closing_ = false;
    fs::path folder_;
    std::vector<fs::path> saved_;
    bool face_ = false;
    int number_ = 0;
    std::thread thread_;

    void read() {
        c10::InferenceMode guard;
        try {
            for (;;) {
                std::unique_lock lock(mutex_);
                changed_.wait(lock, [&] { return closing_ || !queue_.empty(); });
                if (closing_) return;
                Job job = std::move(queue_.front());
                queue_.pop_front();
                if (!job.clip.mouth.defined()) {
                    output_.finished(job.finish);
                    continue;
                }
                lock.unlock();
                auto words = predict_(job.clip);
                lock.lock();
                if (job.generation != generation_ || closing_) continue;
                if (!words.empty()) {
                    ++number_;
                    if (!folder_.empty()) {
                        try {
                            auto file = numbered(folder_, L"sentence", number_);
                            if (!face_) job.clip.face = Tensor();
                            save_clip(file, job.clip, words);
                            saved_.push_back(std::move(file));
                        } catch (const std::exception&) {
                            std::cerr << "Could not save the sentence pictures.\n";
                        }
                    }
                }
                output_.text(words);
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - job.ended);
                std::cerr << "text returned, after_end_ms=" << ms.count() << '\n';
            }
        } catch (const std::exception& e) {
            output_.failed(e);
        }
    }

public:
    Dictation(Predict predict, Output output)
        : predict_(std::move(predict)), output_(std::move(output)), thread_([this] { read(); }) {}
    ~Dictation() {
        {
            std::lock_guard lock(mutex_);
            closing_ = true;
        }
        changed_.notify_one();
        thread_.join();
    }

    void queue(Clip clip, int64_t id = 0) {
        std::lock_guard lock(mutex_);
        if (queue_.size() >= 16) throw std::runtime_error("Reading fell behind the camera.");
        queue_.push_back({generation_, std::move(clip), id});
        changed_.notify_one();
    }

    void begin() {
        std::lock_guard lock(mutex_);
        folder_.clear();
        saved_.clear();
        number_ = 0;
    }

    void save(fs::path folder, bool face) {
        std::lock_guard lock(mutex_);
        folder_ = std::move(folder);
        face_ = face;
    }

    void discard_saved() {
        std::lock_guard lock(mutex_);
        std::error_code ec;
        for (const auto& file : saved_) {
            fs::remove(file, ec);
            if (ec) std::cerr << "Could not remove a saved sentence.\n";
        }
        saved_.clear();
        folder_.clear();
    }

    void halt() {
        std::lock_guard lock(mutex_);
        ++generation_;
        queue_.clear();
    }
};

}  // namespace lips
