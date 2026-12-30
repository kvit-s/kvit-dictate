// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "live.h"

#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Synthetic 68-point face with a variable lip opening. No webcam or personal
// recording is required. All coordinates are in the 256 x 256 test frame.
lips::Face face(double opening) {
    lips::Face f;
    f.fill({128, 128});
    f[0] = {44, 100};
    f[16] = {210, 100};
    f[8] = {128, 213};
    f[19] = {90, 78};
    f[28] = {128, 107};
    f[33] = {129, 137};
    f[36] = {93, 94};
    f[39] = {113, 95};
    f[42] = {146, 95};
    f[45] = {167, 94};
    for (int i = 48; i < 68; ++i) f[i] = {128, 157};
    f[48] = f[60] = {107, 157};
    f[54] = f[64] = {152, 157};
    for (int i = 65; i < 68; ++i) f[i].y += opening;
    return f;
}

double speech(double t) {
    return 11 * std::abs(std::sin(15.708 * t));
}

void pause_test(int fps, double pause) {
    lips::Motion motion(pause);
    int started = 0, ended = 0;
    for (int i = 0; i < (3 + pause) * fps; ++i) {
        double t = double(i) / fps;
        auto marks = face(t < 2 ? speech(t) : 0.5 * (i % 2));
        auto event = motion.update({t, {}, marks});
        if (event == lips::Motion::Begin) ++started;
        if (event == lips::Motion::End) {
            ++ended;
            double gap = t - motion.last();
            check(gap >= pause && gap <= pause + 1.0 / fps + 1e-6, "Wrong pause length.");
            check(t < 2.35 + pause, "Resting jitter prolonged the sentence.");
        }
    }
    check(started == 1 && ended == 1, "Expected exactly one sentence.");
}

class Stream {
    int n_ = 0;
    cv::Mat gray_ = cv::Mat(256, 256, CV_8UC1, cv::Scalar(128));
    lips::Sentences sentences_;
public:
    std::vector<int64_t> lengths;
    explicit Stream(double pause) : sentences_(pause, [this](lips::Clip clip) {
        check(clip.mouth.size(1) == 96 && clip.mouth.size(2) == 96, "Wrong crop resolution.");
        check(clip.mouth.sizes() == clip.face.sizes(), "Face stream did not match.");
        check(clip.mouth.data_ptr<uint8_t>()[48 * 96 + 48] == 128, "Mouth crop missed the image.");
        lengths.push_back(clip.mouth.size(0));
    }) {}

    void play(double seconds, bool moving = false, bool visible = true) {
        for (int k = 0; k < std::lround(seconds * 30); ++k) {
            double t = n_++ / 30.;
            auto marks = face(moving ? speech(t) : 0);
            sentences_.push({t, gray_, visible ? std::optional(marks) : std::nullopt});
        }
    }
    void finish() { sentences_.finish(); }
    void skip(int seconds) { n_ += 30 * seconds; }
};

void segment_test() {
    Stream short_pause(0.5);
    short_pause.play(1);
    short_pause.play(2, true);
    short_pause.play(0.9);
    check(short_pause.lengths.size() == 1 && short_pause.lengths[0] >= 60 &&
          short_pause.lengths[0] <= 77, "Wrong sentence timing or frame rate.");
    short_pause.play(1.5, true);
    short_pause.finish();
    short_pause.finish();
    check(short_pause.lengths.size() == 2, "Closing the camera lost or repeated a sentence.");

    Stream long_pause(1.5);
    long_pause.play(2, true);
    long_pause.play(0.9);
    long_pause.play(1.5, true);
    long_pause.play(2);
    check(long_pause.lengths.size() == 1, "A brief pause split a sentence.");

    Stream quiet(1);
    quiet.play(1);
    quiet.play(.15, true);
    quiet.play(1.5);
    quiet.play(.8, false, false);
    quiet.play(2);
    quiet.finish();
    check(quiet.lengths.empty(), "A twitch or a returning face triggered a sentence.");

    Stream lost(1.5);
    lost.play(1, true);
    lost.play(1, false, false);
    lost.play(1, true);
    lost.finish();
    check(lost.lengths.empty(), "An unreliable face track was read.");

    Stream interrupted(1);
    interrupted.play(1, true);
    interrupted.skip(3600);
    interrupted.play(1, true);
    interrupted.finish();
    check(interrupted.lengths.size() == 2 && interrupted.lengths[0] <= 26 &&
          interrupted.lengths[1] <= 26, "A clock jump fabricated extra frames.");

    Stream returning(1);
    returning.play(1, false, false);
    returning.play(2, true);
    returning.finish();
    check(returning.lengths.size() == 1, "Lost a sentence spoken as the face came into view.");

    Stream continuous(1);
    continuous.play(17, true);
    continuous.finish();
    check(continuous.lengths.size() == 2 && continuous.lengths[0] >= 300 &&
          continuous.lengths[0] <= 375, "Long speech was not split at the length limit.");
}

void blank_test() {
    lips::Tracker tracker("face_landmarker.task");
    cv::Mat empty(240, 320, CV_8UC4, cv::Scalar(0));
    empty.row(0).setTo(cv::Scalar(255, 255, 255, 255));
    auto top = tracker.track({0, 320, 240, 1280, empty.data});
    auto bottom = tracker.track({.04, 320, 240, -1280, empty.ptr(239)});
    check(!top.face && !bottom.face, "Detected a face in a blank frame.");
    check(top.gray.at<uint8_t>(0, 0) == 255 && bottom.gray.at<uint8_t>(239, 0) == 255,
          "Negative camera stride was not respected.");
}

}  // namespace

int main() {
    try {
        cv::setNumThreads(1);
        blank_test();
        for (int fps : {25, 30, 60})
            for (double pause : {0.5, 1., 1.5, 3.}) pause_test(fps, pause);
        segment_test();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
