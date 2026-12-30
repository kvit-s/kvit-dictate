// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "live.h"

#include <algorithm>
#include <numeric>

namespace lips {
namespace {

Point average(const Face& face, int start, int count) {
    return std::accumulate(face.begin() + start, face.begin() + start + count, Point{}) / count;
}

}  // namespace

// Only the pause detector uses these averages. Image alignment uses the original landmarks.
double Motion::measure(const Face& face) {
    const Point left = (face[48] + face[60]) / 2;
    const Point right = (face[54] + face[64]) / 2;
    const auto inner_top = average(face, 61, 3), inner_bottom = average(face, 65, 3);
    const auto outer_top = average(face, 49, 5), outer_bottom = average(face, 55, 5);
    double w = cv::norm(right - left) + 1e-6;
    double gap = cv::norm((inner_bottom - inner_top) * 3 + outer_bottom - outer_top) / (4 * w);
    std::array<Point, 6> shape{left, right, inner_top, inner_bottom, outer_top, outer_bottom};
    auto center = std::accumulate(shape.begin(), shape.end(), Point{}) / 6;
    double change = 0;
    for (size_t i = 0; i < shape.size(); ++i) {
        shape[i] = (shape[i] - center) / w;
        auto diff = shape[i] - previous_[i];
        change += std::abs(diff.x) + std::abs(diff.y);
    }
    change = change / 12 + 0.5 * std::abs(gap - opening_);
    opening_ = gap;
    previous_ = shape;
    return change;
}

Motion::Event Motion::update(const Frame& frame) {
    const double t = frame.time;
    double change = 0;
    if (!frame.face) {
        count_ = 0;
        pending_ = {};
        positions_.clear();
        sample_ = -1;
    } else {
        for (int i = 48; i < 68; ++i) pending_[i] += (*frame.face)[i];
        ++count_;
        // Combine adjacent samples above 36 fps, except when a pause is due.
        if (!(active_ && t - last_ > pause_) && sample_ >= 0 && t - sample_ < 1.0 / 36) return None;
        sample_ = t;
        for (int i = 48; i < 68; ++i) pending_[i] /= count_;
        positions_.push_back(pending_);
        if (positions_.size() > 4) positions_.pop_front();
        pending_ = {};
        count_ = 0;

        constexpr int weights[] = {1, 3, 3, 1};
        Face smoothed{};
        int total = 0;
        for (size_t j = 0; j < positions_.size(); ++j) {
            int weight = weights[4 - positions_.size() + j];
            total += weight;
            for (int i = 48; i < 68; ++i) smoothed[i] += positions_[j][i] * weight;
        }
        for (int i = 48; i < 68; ++i) smoothed[i] /= total;
        double width = cv::norm(smoothed[54] - smoothed[48]) + 1e-6;
        width_ = width_ ? width_ * 0.95 + width * 0.05 : width;
        change = measure(smoothed);
        if (positions_.size() == 1) change = 0;  // face just returned
    }

    history_.push_back(change);
    if (history_.size() > 4) history_.pop_front();
    energy_ = std::accumulate(history_.begin(), history_.end(), 0.0) / history_.size();
    if (!active_) floor_ = 0.98 * floor_ + 0.02 * std::min(energy_, 3 * floor_ + 1e-4);
    double on = std::max(0.008, 2 * floor_);
    double off = width_ ? std::clamp(0.4 / width_, on / 2, on) : on / 2;
    if (!active_) {
        if (energy_ > on && history_.size() == 4) {
            active_ = true;
            last_ = start_ = t;
            return Begin;
        }
    } else if (energy_ > off) {
        last_ = t;
    } else if (t - last_ > pause_) {
        active_ = false;
        return long_enough() ? End : Short;
    }
    return None;
}

}  // namespace lips
