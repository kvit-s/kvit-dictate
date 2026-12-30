// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "live.h"

#include <opencv2/imgproc.hpp>

#define MP_EXPORT __declspec(dllimport)
#include <mediapipe/tasks/c/vision/face_landmarker/face_landmarker.h>
#undef MP_EXPORT

#include <cmath>
#include <fstream>
#include <stdexcept>

namespace lips {
namespace {

// Map MediaPipe's mesh to the 68 positions used by the FLARE crops.
constexpr int mesh[] = {
    127, 234, 93, 132, 58, 172, 136, 150, 152, 377, 365, 397, 288, 361, 323, 454, 356,
    70, 63, 105, 66, 107, 336, 296, 334, 293, 300,
    168, 197, 5, 4, 75, 97, 2, 326, 305,
    33, 160, 158, 133, 153, 144, 362, 385, 387, 263, 373, 380,
    61, 39, 37, 0, 267, 269, 291, 405, 314, 17, 84, 181,
    78, 82, 13, 312, 308, 317, 14, 87
};
static_assert(std::size(mesh) == 68);

void check(MpStatus status, char*& error) {
    std::unique_ptr<char, decltype(&MpErrorFree)> message(error, MpErrorFree);
    error = nullptr;
    if (status != kMpOk) throw std::runtime_error(message ? message.get() : "Face tracking failed.");
}

Point center(const Face& face, int first, int count) {
    Point sum{};
    for (int i = first; i < first + count; ++i) sum += face[i];
    return sum / count;
}

struct Detection {
    FaceLandmarkerResult result{};
    ~Detection() { MpFaceLandmarkerCloseResult(&result); }
};

}  // namespace

struct Tracker::Impl {
    MpFaceLandmarkerPtr detector{};
    std::string bytes;
    int64_t last_ms = -1;
    std::optional<Point> mouth;
    double distance = 0;

    ~Impl() {
        if (detector) {
            char* error = nullptr;
            MpFaceLandmarkerClose(detector, &error);
            if (error) MpErrorFree(error);
        }
    }

    // Prefer the same face to a larger face that just entered the frame.
    std::optional<Face> select(const FaceLandmarkerResult& result, int w, int h) {
        double largest = 0, nearest = distance;
        std::optional<Face> best;
        bool matched = false;
        for (uint32_t i = 0; i < result.face_landmarks_count; ++i) {
            const auto& points = result.face_landmarks[i];
            if (points.landmarks_count < 468) continue;
            Face face;
            for (size_t j = 0; j < face.size(); ++j) {
                const auto& p = points.landmarks[mesh[j]];
                face[j] = Point(p.x * double(w), p.y * double(h));
            }
            double separation = cv::norm(center(face, 36, 6) - center(face, 42, 6));
            if (!(separation > 1)) continue;
            if (mouth) {
                double delta = cv::norm(center(face, 48, 20) - *mouth);
                if (delta < nearest) {
                    nearest = delta;
                    matched = true;
                    best = face;
                }
            }
            if (!matched && separation > largest) {
                largest = separation;
                best = face;
            }
        }
        if (best && (!mouth || matched)) {
            mouth = center(*best, 48, 20);
            distance = cv::norm(center(*best, 36, 6) - center(*best, 42, 6));
        }
        return best;
    }
};

Tracker::Tracker(const fs::path& model) : state_(std::make_unique<Impl>()) {
    std::ifstream in(model, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() != 3758596)
        throw std::runtime_error("The face model is missing or incomplete.");
    state_->bytes.resize(3758596);
    if (!in.seekg(0).read(state_->bytes.data(), state_->bytes.size()))
        throw std::runtime_error("Cannot read the face model.");
    FaceLandmarkerOptions options{};
    options.base_options.model_asset_buffer = state_->bytes.data();
    options.base_options.model_asset_buffer_count = static_cast<unsigned>(state_->bytes.size());
    options.running_mode = VIDEO;
    options.num_faces = 3;
    char* error = nullptr;
    check(MpFaceLandmarkerCreate(&options, &state_->detector, &error), error);
}

Tracker::~Tracker() = default;

Frame Tracker::track(const kd::webcam::Picture& picture) {
    const int w = static_cast<int>(picture.width), h = static_cast<int>(picture.height);
    cv::Mat bgrx;
    if (picture.stride < 0) {
        cv::Mat bottom(h, w, CV_8UC4, const_cast<uint8_t*>(picture.top + (h - 1LL) * picture.stride),
                       -picture.stride);
        cv::flip(bottom, bgrx, 0);
    } else {
        bgrx = cv::Mat(h, w, CV_8UC4, const_cast<uint8_t*>(picture.top), picture.stride);
    }
    cv::Mat rgb, gray;
    cv::cvtColor(bgrx, rgb, cv::COLOR_BGRA2RGB);
    cv::cvtColor(bgrx, gray, cv::COLOR_BGRA2GRAY);
    MpImagePtr image{};
    char* error = nullptr;
    check(MpImageCreateFromUint8Data(kMpImageFormatSrgb, w, h, rgb.data, w * h * 3, &image, &error), error);
    std::unique_ptr<MpImageInternal, decltype(&MpImageFree)> release(image, MpImageFree);
    Detection detected;
    state_->last_ms = std::max(state_->last_ms + 1, std::llround(1000 * picture.seconds));
    check(MpFaceLandmarkerDetectForVideo(state_->detector, image, nullptr, state_->last_ms,
                                         &detected.result, &error), error);
    return {picture.seconds, std::move(gray), state_->select(detected.result, w, h)};
}

}  // namespace lips
