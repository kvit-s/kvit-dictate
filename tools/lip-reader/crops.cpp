// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "live.h"

#include <ATen/ops/empty.h>
#include <ATen/ops/empty_like.h>
#include <opencv2/calib3d.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <numeric>

namespace lips {
namespace {

constexpr int radius = 6;

Face interpolate(const std::vector<Sample>& samples, int index, int end) {
    int a = index, b = index;
    while (a >= 0 && !samples[a].frame.face) --a;
    while (b < end && !samples[b].frame.face) ++b;
    if (a < 0 && b == end) return {};
    if (a < 0) return *samples[b].frame.face;
    if (b == end || a == b) return *samples[a].frame.face;
    Face points = *samples[a].frame.face;
    for (size_t i = 0; i < points.size(); ++i)
        points[i] += ((*samples[b].frame.face)[i] - points[i]) * (double(index - a) / (b - a));
    return points;
}

// Eight stable positions from the Auto-AVSR mean face (20words_mean_face.npy).
// See THIRD-PARTY-NOTICES.md. The output is aligned to the 256 x 256 reference.
cv::Mat mouth_crop(const cv::Mat& gray, const Face& face) {
    const std::vector<Point> target{
        {128.48854473, 106.92459506}, {128.87017961, 137.30253356},
        {92.52245553, 94.36876014}, {112.77241724, 94.94360870},
        {145.52511509, 94.53499862}, {166.67710071, 93.56562296},
        {107.16760614, 157.19606764}, {152.19284005, 156.98711116}
    };
    std::vector<Point> source;
    for (int i : {28, 33, 36, 39, 42, 45, 48, 54}) source.push_back(face[i]);
    cv::Mat align = cv::estimateAffinePartial2D(source, target, cv::noArray(), cv::LMEDS);
    if (align.empty()) align = cv::estimateAffinePartial2D(source, target);
    if (align.empty() || !cv::checkRange(align)) return {};
    auto center = std::accumulate(face.begin() + 48, face.end(), Point{}) / 20;
    for (int row = 0; row < 2; ++row) {
        auto m = align.ptr<double>(row);
        double mid = center.x * m[0] + center.y * m[1] + m[2];
        m[2] -= std::nearbyint(std::clamp(mid - 48, 0., 160.));
    }
    cv::Mat result;
    cv::warpAffine(gray, result, align, {96, 96}, cv::INTER_LINEAR);
    return result;
}

struct Box {
    double x, y, half;
};

Box bounds(const Face& f) {
    double top = f[17].y, bottom = f[6].y, left = f[0].x, right = left;
    for (int i = 0; i < 27; ++i) {
        if (i >= 17) top = std::min(top, f[i].y);
        if (i >= 6 && i <= 10) bottom = std::max(bottom, f[i].y);
        left = std::min(left, f[i].x);
        right = std::max(right, f[i].x);
    }
    top -= 0.35 * (bottom - top);
    return {(left + right) / 2, (top + bottom) / 2, std::max(right - left, bottom - top) / 2};
}

double median(std::array<double, 13> values) {
    std::nth_element(values.begin(), values.begin() + radius, values.end());
    return values[radius];
}

cv::Mat face_crop(const cv::Mat& gray, const std::array<Face, 13>& window) {
    std::array<double, 13> xs, ys, sizes;
    for (size_t j = 0; j < window.size(); ++j) {
        auto box = bounds(window[j]);
        xs[j] = box.x;
        ys[j] = box.y;
        sizes[j] = box.half;
    }
    double half = median(sizes);
    if (half < 1) return {};
    double x = median(xs), y = median(ys) + 0.4 * half;
    double scale = 48 / (1.4 * half);
    cv::Matx23d transform(scale, 0, 48 - scale * x - 0.5 * (1 - scale),
                         0, scale, 48 - scale * y - 0.5 * (1 - scale));
    cv::Mat input, result;
    if (scale < 0.7) cv::GaussianBlur(gray, input, {}, 0.4 / scale);
    else input = gray;
    cv::warpAffine(input, result, transform, {96, 96}, cv::INTER_LINEAR,
                   cv::BORDER_CONSTANT, cv::Scalar(110));
    return result;
}

}  // namespace

void crop(std::vector<Sample>& samples, size_t index, size_t end) {
    const int i = static_cast<int>(index), n = static_cast<int>(end);
    std::array<Face, 13> window;
    for (int j = -radius; j <= radius; ++j)
        window[j + radius] = interpolate(samples, std::clamp(i + j, 0, n - 1), n);
    // Smooth the geometry symmetrically, then restore this frame's centre.
    int r = std::min({radius, i, n - i - 1});
    Face smooth{};
    Point shift{};
    for (size_t p = 0; p < smooth.size(); ++p) {
        for (int j = -r; j <= r; ++j) smooth[p] += window[radius + j][p];
        smooth[p] /= 2 * r + 1;
        shift += window[radius][p] - smooth[p];
    }
    for (auto& p : smooth) p += shift / 68;
    auto& sample = samples[index];
    sample.mouth = mouth_crop(sample.frame.gray, smooth);
    sample.face = face_crop(sample.frame.gray, window);
    sample.frame.gray.release();
}

void Sentences::add(const Frame& frame) {
    if (samples_.empty()) {
        origin_ = frame.time;
        tick_ = 0;
        previous_ = frame;
    }
    // Use the closest camera frame for each tick. Wait for the right neighbour.
    while (origin_ + tick_ / 25.0 <= frame.time) {
        double t = origin_ + tick_++ / 25.0;
        auto& closer = t - previous_.time <= frame.time - t ? previous_ : frame;
        samples_.push_back({{t, closer.gray, closer.face}, {}, {}, motion_.energy()});
    }
    previous_ = frame;
    // While waiting for the pause, keep the last six crops provisional.
    // If speech does not resume, their smoothing window must end at the
    // last camera frame inside the 300 ms tail, just as for a saved clip.
    if (frame.time <= motion_.last() + 0.30) last_kept_ = frame.time;
    // When tracking drops briefly, wait for the other side of the gap before
    // interpolating. Bound the wait so a lost face cannot retain a long video.
    if (!samples_.back().frame.face && cropped_ + 2 * radius >= samples_.size()) return;
    while (cropped_ + radius < samples_.size() &&
           samples_[cropped_ + radius].frame.time <= last_kept_) {
        crop(samples_, cropped_, samples_.size());
        ++cropped_;
    }
}

void Sentences::cut(size_t end) {
    if (!end) return;
    auto tracked = std::count_if(samples_.begin(), samples_.begin() + end,
                                 [](const Sample& s) { return s.frame.face.has_value(); });
    if (tracked < 0.70 * end) {
        if (notice_) notice_("dropped", "face", motion_.last());
        std::cerr << "Skipped a sentence because the face was out of view.\n";
        return;
    }
    while (cropped_ < end) {
        crop(samples_, cropped_, end);
        ++cropped_;
    }
    Clip clip;
    clip.mouth = at::empty({static_cast<int64_t>(end), 96, 96}, at::kByte);
    clip.face = at::empty_like(clip.mouth);
    for (size_t i = 0; i < end; ++i) {
        const auto& s = samples_[i];
        if (s.mouth.empty() || s.face.empty()) {
            if (notice_) notice_("dropped", "face", motion_.last());
            std::cerr << "Skipped a sentence because the face could not be aligned.\n";
            return;
        }
        std::memcpy(clip.mouth.data_ptr<uint8_t>() + i * 9216, s.mouth.data, 9216);
        std::memcpy(clip.face.data_ptr<uint8_t>() + i * 9216, s.face.data, 9216);
    }
    if (notice_) notice_("ended", "", motion_.last());
    output_(std::move(clip));
}

void Sentences::send(double until) {
    size_t count = samples_.size();
    while (count && samples_[count - 1].frame.time > std::min(until, last_kept_)) --count;
    if (!count && notice_) notice_("dropped", "short", motion_.last());
    cut(count);
    samples_.clear();
    cropped_ = 0;
    previous_ = {};
}

void Sentences::split() {
    // Leave the last half second for the next sentence.
    size_t end = 300;
    for (size_t i = end + 1; i + 13 < samples_.size(); ++i)
        if (samples_[i].motion < samples_[end].motion) end = i;
    cut(end);
    if (notice_) notice_("started", "continued", motion_.last());
    motion_.restart(samples_[end].frame.time);
    samples_.erase(samples_.begin(), samples_.begin() + end);
    cropped_ = cropped_ > end ? cropped_ - end : 0;
}

void Sentences::push(Frame frame) {
    if (!recent_.empty()) {
        double gap = frame.time - recent_.back().time;
        if (gap <= 0) return;
        // A camera can stall or its clock can jump after sleep. Never fill
        // that interval with copies of the last frame.
        if (gap > 0.5) {
            std::cerr << "Camera frames stopped for over half a second. Resuming.\n";
            finish();
        }
    }
    auto event = motion_.update(frame);
    recent_.push_back(std::move(frame));
    while (recent_.front().time < recent_.back().time - 0.4) recent_.pop_front();
    if (event == Motion::Begin) {
        if (notice_) notice_("started", "", motion_.last());
        for (const auto& prior : recent_) add(prior);
    } else if (!samples_.empty()) {
        add(recent_.back());
        if (event == Motion::End) send(motion_.last() + 0.30);
        else if (event == Motion::Short) send(-1);
        else if (samples_.size() >= 376) split();
    }
}

void Sentences::finish() {
    if (!samples_.empty()) send(motion_.long_enough() ? motion_.last() + 0.30 : -1);
    motion_.reset();
    recent_.clear();
}

}  // namespace lips
