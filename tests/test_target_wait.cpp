// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Another program taking the foreground for a moment must not end a dictation or lose its text.

#include "kd_test.h"
#include "target_wait.h"

using kd::DeliveryWait;
using Step = kd::DeliveryWait::Step;

namespace {
constexpr DeliveryWait::View kInFront{true, true, true, false};
constexpr DeliveryWait::View kBehind{true, false, true, false};
constexpr DeliveryWait::View kNobody{true, false, false, false};
}  // namespace

KD_TEST(target_wait, short_interruptions_never_add_up_to_an_absence) {
    kd::TargetAbsence a;
    KD_CHECK(!a.gone(1'000'000));
    // The cycle recorded on 2026-12-28: away for 2.7 s of every 3 s, for a minute.
    for (uint64_t t = 0; t < 60'000; t += 3'000) {
        a.observe(false, t);
        KD_CHECK(!a.gone(t + 2'700));
        a.observe(true, t + 2'700);
    }
}

KD_TEST(target_wait, a_window_that_stays_away_is_gone) {
    kd::TargetAbsence a;
    a.observe(false, 100);
    a.observe(false, 3'000);  // still the same absence
    KD_CHECK(!a.gone(100 + kd::kTargetAwayMs - 1));
    KD_CHECK(a.gone(100 + kd::kTargetAwayMs));
    a.reset();
    KD_CHECK(!a.gone(1'000'000));
}

KD_TEST(target_wait, text_goes_in_when_its_window_comes_back) {
    DeliveryWait w(1'000);
    KD_CHECK(w.next(kBehind, 1'050) == Step::Wait);
    KD_CHECK(w.next(kBehind, 3'800) == Step::Wait);
    KD_CHECK(w.next(kInFront, 3'850) == Step::Insert);
}

KD_TEST(target_wait, the_window_is_asked_for_once_and_only_when_nobody_has_the_foreground) {
    DeliveryWait w(0);
    KD_CHECK(w.next(kBehind, 50) == Step::Wait);
    KD_CHECK(w.next(kNobody, 100) == Step::RaiseWindow);
    KD_CHECK(w.next(kNobody, 150) == Step::Wait);

    DeliveryWait minimized(0);
    KD_CHECK(minimized.next({true, false, false, true}, 50) == Step::Wait);
}

KD_TEST(target_wait, the_text_is_offered_when_the_window_stays_away_or_closes) {
    DeliveryWait w(0);
    KD_CHECK(w.next(kBehind, kd::kTargetAwayMs - 1) == Step::Wait);
    KD_CHECK(w.next(kBehind, kd::kTargetAwayMs) == Step::GiveUp);

    DeliveryWait closed(0);
    KD_CHECK(closed.next({false, false, true, false}, 50) == Step::GiveUp);
}
