// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "reader.h"
#include "webcam.h"

#include <opencv2/core.hpp>

#include <deque>
#include <functional>
#include <memory>
#include <optional>

namespace lips {

using Point = cv::Point2d;
using Face = std::array<Point, 68>;

struct Frame {
    double time;
    cv::Mat gray;
    std::optional<Face> face;
};

class Tracker {
public:
    explicit Tracker(const fs::path& model);
    ~Tracker();
    Frame track(const kd::webcam::Picture& picture);

private:
    struct Impl;
    std::unique_ptr<Impl> state_;
};

class Motion {
public:
    enum Event { None, Begin, End, Short };
    explicit Motion(double pause) : pause_(pause) {}
    Event update(const Frame& frame);
    double last() const { return last_; }
    double energy() const { return energy_; }
    bool long_enough() const { return last_ - start_ >= 0.5; }
    void restart(double cut) { start_ = cut; }
    void reset() { *this = Motion(pause_); }

private:
    double measure(const Face& face);
    double pause_, start_ = 0, last_ = 0, sample_ = -1, width_ = 0;
    double opening_ = 0, floor_ = 0, energy_ = 0;
    bool active_ = false;
    std::array<Point, 6> previous_{};
    std::deque<Face> positions_;
    Face pending_{};
    int count_ = 0;
    std::deque<double> history_;
};

// A sentence keeps the full-size image only until there are enough neighbouring
// landmarks to cut it. Keep the two small crops until the sentence ends.
struct Sample {
    Frame frame;
    cv::Mat mouth, face;
    double motion;
};
void crop(std::vector<Sample>& samples, size_t index, size_t end);

class Sentences {
public:
    using Output = std::function<void(Clip)>;
    using Notice = std::function<void(const char* state, const char* reason, double last_motion)>;
    Sentences(double pause, Output output, Notice notice = {})
        : motion_(pause), output_(std::move(output)), notice_(std::move(notice)) {}
    bool moving() const { return !samples_.empty(); }
    void push(Frame frame);
    void finish();
    // In a guided session the record button sets the boundaries.
    void record(const Frame& frame) { last_kept_ = frame.time; add(frame); }
    void finish_recording() { cut(samples_.size()); }

private:
    void add(const Frame& frame);
    void cut(size_t end);
    void send(double until);
    void split();
    Motion motion_;
    Output output_;
    Notice notice_;
    std::deque<Frame> recent_;
    std::vector<Sample> samples_;
    size_t cropped_ = 0;
    double origin_ = 0, last_kept_ = 0;
    int tick_ = 0;
    Frame previous_{};
};

}  // namespace lips
