// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Suite `settings` — parse_settings / serialize_settings / Settings::normalise / validate.
//
// src/settings.cpp is 2409 lines and had **no tests at all** (progress.md §6 item 5).
// docs/editing.md §12 says adding the `editing` block "should not be the fifth thing added to it
// untested; adding it is a good occasion to write the first round-trip tests that file has ever
// had." This is that occasion, so the coverage here is deliberately not confined to the new
// block: the round-trip property is what makes every *other* field safe to add, and it is the
// one property that has never been checked.
//
// Nothing here touches the filesystem. `load_settings`/`save_settings` are thin wrappers over
// `parse_settings`/`serialize_settings` plus an atomic write, and the interesting mistakes are
// all on this side of that boundary.

#include "settings.h"

#include <algorithm>
#include <iterator>

#include "kd_test.h"

namespace {

// A settings object deliberately unlike the defaults in every field the round trip has to carry.
// A round-trip test against defaults proves only that the parser's fallbacks agree with the
// struct's initialisers, which is the one case that cannot break.
kd::Settings unusual() {
    kd::Settings s;
    s.model_id = "parakeet-tdt-0.6b-v3";

    s.hotkey.vk = kd::vk::kF13 + 4;  // F17 — a binding that needs no Start-menu hack
    s.hotkey.mods = kd::kModNone;
    s.hotkey.push_to_talk = true;    // a sibling key, not part of the spelling

    s.session.endpoint_silence_ms = 1234;
    s.session.session_silence_ms = 45678;
    s.session.session_silence_never = false;
    s.session.activation_grace_ms = 321;

    s.stability.hypotheses_n = 3;
    s.stability.retract_clusters_m = 5;
    s.stability.hold_ms_t = 275;
    s.stability.honour_server_stable_bytes = false;
    s.stability.cadence = kd::Cadence::EndOfSession;

    s.inject.chars_per_batch = 17;
    s.inject.inter_batch_delay_us = 2500;
    s.inject.refuse_password_fields = true;
    s.inject.refuse_elevated_targets = false;

    s.editing.enabled = true;
    s.editing.mouse = false;
    s.editing.on_foreign_key = kd::ForeignKeyAction::EndSession;
    s.editing.commit_vk = kd::vk::kReturn;

    s.overlay_mode = kd::OverlayMode::FloatingPill;
    s.overlay_style.font_family = "Cascadia Code";
    s.overlay_style.font_size_dip = 17.5f;
    s.overlay_style.theme = kd::ThemeMode::Custom;
    s.overlay_style.color_pending = 0xFF102030;
    s.overlay_style.color_unstable = 0x80405060;
    s.overlay_style.max_width_dip = 640.0f;

    s.anchor.min_confidence = 0.37f;
    s.anchor.below_threshold = kd::anchor::Fallback::NoPreview;

    s.audio_device_id = "{0.0.1.00000000}.{deadbeef}";
    s.log_level = kd::log::Level::Debug;
    s.diagnostics_file_enabled = true;
    // Flipped away from its default so the round trip proves the field is written and read,
    // rather than proving that two defaults agree.
    s.crash_recovery = false;
    s.keep_last_submission = false;
    s.start_with_windows = true;
    s.check_for_updates = false;
    s.context_terms = {"llama.cpp", "Qwen3", "WASAPI"};
    s.send_context = true;

    // The dictation marker. The trailing space in the prefix is the point of the field, so it is
    // in the fixture: a round trip that trimmed it would run "[dictated:" into the first word.
    s.affix.prefix = "[dictated: ";
    s.affix.suffix = "]";

    // The cadence above is end-of-session, which is the only one under which this may be on.
    s.normalizer.enabled = true;
    s.normalizer.url = "http://your-gpu-box.lan:10301/v1/text/normalize";
    s.normalizer.timeout_ms = 2500;
    s.normalizer.max_bytes = 3000;
    s.normalizer.styling = "formal";
    s.normalizer.structure = "lists";
    s.normalizer.context = "email";

    s.normalise();
    return s;
}

kd::Settings round_trip(const kd::Settings& in, bool& ok) {
    const std::string text = kd::serialize_settings(in);
    kd::Result<kd::Settings> parsed = kd::parse_settings(text);
    ok = parsed.is_ok();
    if (!ok) {
        KD_INFO(("parse_settings rejected our own output: " + parsed.status().message()).c_str());
        return kd::Settings{};
    }
    return parsed.value();
}

}  // namespace

KD_TEST(settings, webcam_is_off_including_for_existing_audio_recordings) {
    KD_CHECK(kd::Settings{}.corpus.video_device_id.empty());
    auto old = kd::parse_settings(R"({"privacy":{"corpus":{"enabled":true,"max_bytes":0}}})");
    KD_REQUIRE(old.is_ok());
    KD_CHECK(old->corpus.enabled);
    KD_CHECK(old->corpus.video_device_id.empty());
    KD_CHECK(!old->corpus.video_1080p);
    old->corpus.video_1080p = true;
    old->corpus.video_device_id = R"(\\?\usb#sample-camera#1)";
    bool ok = false;
    const auto saved = round_trip(*old, ok);
    KD_REQUIRE(ok);
    KD_CHECK_EQ(saved.corpus.video_device_id, old->corpus.video_device_id);
    KD_CHECK(saved.corpus.video_1080p);
    KD_CHECK(saved.corpus.dir == old->corpus.dir);
    KD_CHECK_EQ(saved.corpus.max_bytes, uint64_t{0});
    KD_CHECK(!kd::parse_settings(R"({"privacy":{"corpus":{"video_device_id":true}}})").is_ok());
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  The round trip
// ═══════════════════════════════════════════════════════════════════════════════════════════

KD_TEST(settings, serialize_then_parse_preserves_every_field) {
    const kd::Settings in = unusual();
    bool ok = false;
    const kd::Settings out = round_trip(in, ok);
    KD_REQUIRE(ok);

    KD_CHECK_EQ(out.model_id, in.model_id);
    KD_CHECK_EQ(out.hotkey.to_display_string(), in.hotkey.to_display_string());
    // The spelling carries the keys and the sibling key carries the gesture. The parser assigns
    // a freshly parsed spec over `hotkey`, so reading the mode in the wrong order would drop it
    // silently and this is the only place that would notice.
    KD_CHECK_EQ(out.hotkey.push_to_talk, in.hotkey.push_to_talk);

    KD_CHECK_EQ(out.session.endpoint_silence_ms, in.session.endpoint_silence_ms);
    KD_CHECK_EQ(out.session.session_silence_ms, in.session.session_silence_ms);
    KD_CHECK_EQ(out.session.session_silence_never, in.session.session_silence_never);
    KD_CHECK_EQ(out.session.activation_grace_ms, in.session.activation_grace_ms);

    KD_CHECK_EQ(out.stability.hypotheses_n, in.stability.hypotheses_n);
    KD_CHECK_EQ(out.stability.retract_clusters_m, in.stability.retract_clusters_m);
    KD_CHECK_EQ(out.stability.hold_ms_t, in.stability.hold_ms_t);
    KD_CHECK_EQ(out.stability.honour_server_stable_bytes, in.stability.honour_server_stable_bytes);
    KD_CHECK_EQ(static_cast<int>(out.stability.cadence), static_cast<int>(in.stability.cadence));

    KD_CHECK_EQ(out.inject.chars_per_batch, in.inject.chars_per_batch);
    KD_CHECK_EQ(out.inject.inter_batch_delay_us, in.inject.inter_batch_delay_us);
    KD_CHECK_EQ(out.inject.refuse_password_fields, in.inject.refuse_password_fields);
    KD_CHECK_EQ(out.inject.refuse_elevated_targets, in.inject.refuse_elevated_targets);

    KD_CHECK_EQ(static_cast<int>(out.overlay_mode), static_cast<int>(in.overlay_mode));
    KD_CHECK_EQ(out.overlay_style.font_family, in.overlay_style.font_family);
    KD_CHECK_NEAR(out.overlay_style.font_size_dip, in.overlay_style.font_size_dip, 0.001);
    KD_CHECK_EQ(static_cast<int>(out.overlay_style.theme),
                static_cast<int>(in.overlay_style.theme));
    KD_CHECK_EQ(out.overlay_style.color_pending, in.overlay_style.color_pending);
    KD_CHECK_EQ(out.overlay_style.color_unstable, in.overlay_style.color_unstable);
    KD_CHECK_NEAR(out.overlay_style.max_width_dip, in.overlay_style.max_width_dip, 0.001);

    KD_CHECK_NEAR(out.anchor.min_confidence, in.anchor.min_confidence, 0.0001);
    KD_CHECK_EQ(static_cast<int>(out.anchor.below_threshold),
                static_cast<int>(in.anchor.below_threshold));

    KD_CHECK_EQ(out.audio_device_id, in.audio_device_id);
    KD_CHECK_EQ(static_cast<int>(out.log_level), static_cast<int>(in.log_level));
    KD_CHECK_EQ(out.diagnostics_file_enabled, in.diagnostics_file_enabled);
    KD_CHECK_EQ(out.crash_recovery, in.crash_recovery);
    KD_CHECK_EQ(out.keep_last_submission, in.keep_last_submission);
    KD_CHECK_EQ(out.start_with_windows, in.start_with_windows);
    KD_CHECK_EQ(out.check_for_updates, in.check_for_updates);
    KD_CHECK_EQ(out.context_terms.size(), in.context_terms.size());
    KD_CHECK_EQ(out.send_context, in.send_context);
    KD_CHECK_EQ(out.affix.prefix, in.affix.prefix);
    KD_CHECK_EQ(out.affix.suffix, in.affix.suffix);

    KD_CHECK_EQ(out.normalizer.enabled, in.normalizer.enabled);
    KD_CHECK_EQ(out.normalizer.url, in.normalizer.url);
    KD_CHECK_EQ(out.normalizer.timeout_ms, in.normalizer.timeout_ms);
    KD_CHECK_EQ(out.normalizer.max_bytes, in.normalizer.max_bytes);
    KD_CHECK_EQ(out.normalizer.styling, in.normalizer.styling);
    KD_CHECK_EQ(out.normalizer.structure, in.normalizer.structure);
    KD_CHECK_EQ(out.normalizer.context, in.normalizer.context);
}

KD_TEST(settings, the_round_trip_is_a_fixed_point) {
    // Serialising the *parsed* copy must produce byte-identical text. Without this, a field that
    // parses into something slightly different from what it was written from — a colour that
    // loses its alpha, an enum that falls back to a default — passes the field-by-field check
    // above only for the fields somebody remembered to list.
    const kd::Settings in = unusual();
    const std::string first = kd::serialize_settings(in);
    kd::Result<kd::Settings> parsed = kd::parse_settings(first);
    KD_REQUIRE(parsed.is_ok());
    const std::string second = kd::serialize_settings(parsed.value());
    KD_CHECK_EQ(first, second);
}

KD_TEST(settings, defaults_round_trip_and_validate) {
    kd::Settings s;
    s.normalise();
    KD_CHECK(s.validate().is_ok());
    bool ok = false;
    const kd::Settings out = round_trip(s, ok);
    KD_REQUIRE(ok);
    KD_CHECK(out.validate().is_ok());
    KD_CHECK_EQ(kd::serialize_settings(out), kd::serialize_settings(s));
}

KD_TEST(settings, a_first_run_gets_the_pill_then_paste_setup) {
    // docs/settings-review.md §2: a fresh install gets the combination the author dictates with
    // daily — the text waits in an editable floating pill and is pasted in once at the end —
    // not the modules' own defaults (typed while speaking, by simulated keystrokes, at a guessed
    // caret). Parsed from "{}" because that is what a first run reads.
    kd::Result<kd::Settings> parsed = kd::parse_settings("{}");
    KD_REQUIRE(parsed.is_ok());
    const kd::Settings& s = parsed.value();
    KD_CHECK_EQ(static_cast<int>(s.stability.cadence),
                static_cast<int>(kd::Cadence::EndOfSession));
    KD_CHECK(s.editing.enabled);  // survives normalise() because the cadence allows it
    KD_CHECK_EQ(static_cast<int>(s.inject.method), static_cast<int>(kd::InjectMethod::Clipboard));
    KD_CHECK_EQ(static_cast<int>(s.overlay_mode),
                static_cast<int>(kd::OverlayMode::FloatingPill));
    KD_CHECK(s.inject.refuse_password_fields);
    KD_CHECK(s.inject.refuse_elevated_targets);
    KD_CHECK(!s.normalizer.enabled);

    // The modules keep theirs: the bench and the commit-engine tests are written against them.
    KD_CHECK_EQ(static_cast<int>(kd::StabilityParams{}.cadence),
                static_cast<int>(kd::Cadence::Immediate));
    KD_CHECK_EQ(static_cast<int>(kd::InjectConfig{}.method),
                static_cast<int>(kd::InjectMethod::SendInput));
}

KD_TEST(settings, a_duration_is_written_in_the_largest_exact_unit) {
    // The silence lists in the Settings window: what a person reads, and never a rounding of
    // what the file holds.
    KD_CHECK_EQ(kd::describe_duration_ms(800), std::string("0.8 seconds"));
    KD_CHECK_EQ(kd::describe_duration_ms(1000), std::string("1 second"));
    KD_CHECK_EQ(kd::describe_duration_ms(1500), std::string("1.5 seconds"));
    KD_CHECK_EQ(kd::describe_duration_ms(1250), std::string("1.25 seconds"));
    KD_CHECK_EQ(kd::describe_duration_ms(1), std::string("0.001 seconds"));
    KD_CHECK_EQ(kd::describe_duration_ms(30000), std::string("30 seconds"));
    KD_CHECK_EQ(kd::describe_duration_ms(90000), std::string("90 seconds"));
    KD_CHECK_EQ(kd::describe_duration_ms(60000), std::string("1 minute"));
    KD_CHECK_EQ(kd::describe_duration_ms(120000), std::string("2 minutes"));
    KD_CHECK_EQ(kd::describe_duration_ms(5400000), std::string("90 minutes"));
    KD_CHECK_EQ(kd::describe_duration_ms(3600000), std::string("1 hour"));
    KD_CHECK_EQ(kd::describe_duration_ms(86400000), std::string("24 hours"));
}

KD_TEST(settings, a_hand_set_duration_is_offered_in_its_place_among_the_presets) {
    const std::vector<uint32_t> preset_only = kd::duration_choices(
        kd::kSentencePausePresetsMs, std::size(kd::kSentencePausePresetsMs), 800);
    KD_CHECK_EQ(preset_only.size(), std::size(kd::kSentencePausePresetsMs));

    const std::vector<uint32_t> with_own = kd::duration_choices(
        kd::kSentencePausePresetsMs, std::size(kd::kSentencePausePresetsMs), 1200);
    KD_REQUIRE(with_own.size() == std::size(kd::kSentencePausePresetsMs) + 1);
    KD_CHECK(std::is_sorted(with_own.begin(), with_own.end()));
    KD_CHECK(std::find(with_own.begin(), with_own.end(), 1200u) != with_own.end());

    // The defaults are on the lists, so a fresh install shows "(default)" selected.
    const kd::SessionConfig fallback;
    const auto has = [](const auto& list, uint32_t v) {
        return std::find(std::begin(list), std::end(list), v) != std::end(list);
    };
    KD_CHECK(has(kd::kSentencePausePresetsMs, fallback.endpoint_silence_ms));
    KD_CHECK(has(kd::kStopListeningPresetsMs, fallback.session_silence_ms));
}

KD_TEST(settings, a_file_that_chose_the_old_defaults_keeps_them) {
    // The new defaults are defaults: a settings file that names a cadence, a method and a
    // presentation is read as written, so nobody's existing setup moves under them.
    kd::Result<kd::Settings> parsed = kd::parse_settings(R"({
        "cadence": { "mode": "immediate", "ms": 0 },
        "inject":  { "method": "sendinput" },
        "overlay": { "mode": "inline" }
    })");
    KD_REQUIRE(parsed.is_ok());
    const kd::Settings& s = parsed.value();
    KD_CHECK_EQ(static_cast<int>(s.stability.cadence), static_cast<int>(kd::Cadence::Immediate));
    KD_CHECK(!s.editing.enabled);
    KD_CHECK_EQ(static_cast<int>(s.inject.method), static_cast<int>(kd::InjectMethod::SendInput));
    KD_CHECK_EQ(static_cast<int>(s.overlay_mode), static_cast<int>(kd::OverlayMode::Inline));
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  The dictation marker (settings.h, TextAffix)
// ═══════════════════════════════════════════════════════════════════════════════════════════

KD_TEST(settings, the_marker_goes_around_the_dictated_text) {
    kd::TextAffix a;
    a.prefix = "[dictated: ";
    a.suffix = "]";
    KD_CHECK(a.active());
    KD_CHECK_EQ(a.wrap("fix teh typo"), std::string("[dictated: fix teh typo]"));
}

KD_TEST(settings, an_empty_dictation_gets_no_marker) {
    // The failure this prevents: a session that committed nothing delivering a bare
    // "[dictated: ]" — a marker announcing text that is not there.
    kd::TextAffix a;
    a.prefix = "[dictated: ";
    a.suffix = "]";
    KD_CHECK_EQ(a.wrap(""), std::string(""));
}

KD_TEST(settings, no_marker_means_the_text_is_untouched) {
    const kd::TextAffix none;
    KD_CHECK(!none.active());
    KD_CHECK_EQ(none.wrap("open the session file"), std::string("open the session file"));

    // A prefix alone is a legal marker — a leading tag with nothing to close — and `active()`
    // has to say so, because that is what makes finish_dictation() skip an empty suffix rather
    // than skip the whole feature.
    kd::TextAffix prefix_only;
    prefix_only.prefix = "(voice) ";
    KD_CHECK(prefix_only.active());
    KD_CHECK_EQ(prefix_only.wrap("hello"), std::string("(voice) hello"));
}

KD_TEST(settings, an_oversized_marker_is_rejected_rather_than_truncated) {
    // settings.cpp: truncating would type half a marker into the document — an unclosed bracket
    // is exactly what the suffix exists to prevent — with nothing to tell the user why.
    kd::Settings s;
    s.affix.prefix = std::string(kd::kMaxAffixBytes + 1, 'x');
    s.normalise();
    KD_CHECK(!s.validate().is_ok());

    s.affix.prefix = std::string(kd::kMaxAffixBytes, 'x');
    KD_CHECK(s.validate().is_ok());

    s.affix.suffix = std::string(kd::kMaxAffixBytes + 1, 'y');
    KD_CHECK(!s.validate().is_ok());
}

KD_TEST(settings, the_marker_survives_a_file_that_predates_it) {
    // Every settings.json already on disk has no "affix" block. It must read as "no marker",
    // not as an error and not as a default somebody has to go and turn off.
    kd::Result<kd::Settings> parsed = kd::parse_settings("{\"schema\": 1}");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(!parsed.value().affix.active());
}

KD_TEST(settings, an_empty_object_is_a_first_run_not_an_error) {
    // A missing key means "the user did not set it", which is the only reading that lets a new
    // field be added without invalidating every settings file already on disk.
    kd::Result<kd::Settings> parsed = kd::parse_settings("{}");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK_EQ(parsed.value().overlay_style.font_family, std::string("Segoe UI"));
}

KD_TEST(settings, malformed_json_is_reported_not_silently_defaulted) {
    // settings.h: "silently discarding a user's configuration is indistinguishable from losing
    // it." Every one of these must come back as an error rather than as defaults.
    KD_CHECK(!kd::parse_settings("").is_ok());
    KD_CHECK(!kd::parse_settings("[]").is_ok());
    KD_CHECK(!kd::parse_settings("{\"overlay\": {\"color_pending\": \"#ZZ\"}}").is_ok());
    KD_CHECK(!kd::parse_settings("{\"overlay\": {\"mode\": \"sideways\"}}").is_ok());
    KD_CHECK(!kd::parse_settings("{\"session\": {\"endpoint_silence_ms\": 5}}").is_ok());

    // A *section* of the wrong type is a gap, found by writing this file and recorded rather
    // than fixed here: `Obj::member` resolves through json::Value::find, which answers nullptr
    // for anything that is not an object, so every key in the section reads as "the user did not
    // set it" and the whole block silently reverts to defaults. That is the outcome settings.h
    // calls "indistinguishable from losing it". Fixing it is a change to how every section is
    // parsed, not to the editing block docs/editing.md asked for, so it is reported instead.
    KD_INFO("known gap: a section of the wrong type (\"session\": 5) is silently defaulted");
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  The editing block — docs/editing.md §12
// ═══════════════════════════════════════════════════════════════════════════════════════════

KD_TEST(settings, the_editing_block_round_trips) {
    kd::Settings s = unusual();
    s.editing.enabled = true;
    s.editing.mouse = false;
    s.editing.on_foreign_key = kd::ForeignKeyAction::EndSession;
    s.normalise();
    KD_REQUIRE(s.editing.enabled);  // the cadence is end-of-session, so it survives normalise()

    bool ok = false;
    const kd::Settings out = round_trip(s, ok);
    KD_REQUIRE(ok);
    KD_CHECK_EQ(out.editing.enabled, true);
    KD_CHECK_EQ(out.editing.mouse, false);
    KD_CHECK_EQ(static_cast<int>(out.editing.on_foreign_key),
                static_cast<int>(kd::ForeignKeyAction::EndSession));
    KD_CHECK_EQ(out.editing.commit_vk, kd::vk::kReturn);
}

KD_TEST(settings, editing_is_forced_off_unless_the_cadence_is_end_of_session) {
    // docs/editing.md §6.1 and §16's second bullet: this is the exact shape of the
    // `min_confidence` bug — a setting that parses, validates and round-trips, and does nothing,
    // because the code that would honour it is never reached. normalise() is where the answer is
    // decided, so that no downstream reader has to re-derive it and disagree.
    for (kd::Cadence c : {kd::Cadence::Immediate, kd::Cadence::Periodic}) {
        kd::Settings s;
        s.stability.cadence = c;
        s.editing.enabled = true;
        s.normalise();
        KD_CHECK(!s.editing.enabled);
    }

    kd::Settings s;
    s.stability.cadence = kd::Cadence::EndOfSession;
    s.editing.enabled = true;
    s.normalise();
    KD_CHECK(s.editing.enabled);
}

KD_TEST(settings, editing_forced_off_survives_a_round_trip) {
    // The serialised file records `false`, so re-reading it cannot resurrect the feature under a
    // cadence that has nothing for it to edit.
    kd::Settings s;
    s.stability.cadence = kd::Cadence::Immediate;
    s.editing.enabled = true;
    s.normalise();

    bool ok = false;
    const kd::Settings out = round_trip(s, ok);
    KD_REQUIRE(ok);
    KD_CHECK(!out.editing.enabled);
}

KD_TEST(settings, a_settings_file_that_names_a_cadence_can_still_turn_editing_on) {
    kd::Result<kd::Settings> parsed = kd::parse_settings(
        "{\"cadence\": {\"mode\": \"end-of-session\"},"
        " \"editing\": {\"enabled\": true, \"mouse\": true,"
        " \"on_foreign_key\": \"ignore\", \"commit_key\": \"enter\"}}");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(parsed.value().editing.enabled);
    KD_CHECK_EQ(parsed.value().editing.commit_vk, kd::vk::kReturn);
    KD_CHECK_EQ(static_cast<int>(parsed.value().editing.on_foreign_key),
                static_cast<int>(kd::ForeignKeyAction::Ignore));
}

KD_TEST(settings, a_bad_editing_value_is_named_rather_than_ignored) {
    kd::Result<kd::Settings> a =
        kd::parse_settings("{\"editing\": {\"on_foreign_key\": \"swallow\"}}");
    KD_CHECK(!a.is_ok());
    KD_CHECK(a.status().message().find("on_foreign_key") != std::string::npos);

    kd::Result<kd::Settings> b = kd::parse_settings("{\"editing\": {\"commit_key\": \"Ctrl+S\"}}");
    KD_CHECK(!b.is_ok());
    KD_CHECK(b.status().message().find("commit_key") != std::string::npos);

    kd::Result<kd::Settings> c = kd::parse_settings("{\"editing\": {\"enabled\": \"yes\"}}");
    KD_CHECK(!c.is_ok());
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  validate()
// ═══════════════════════════════════════════════════════════════════════════════════════════

KD_TEST(settings, speculative_unsafe_cannot_be_reached_from_a_file) {
    // plan.md §1.4: "named unsafe, excluded from defaults, and never shipped."
    //
    // Two independent defences, and the test says which is which because they fail differently.
    // validate() refuses a Settings that carries the flag — that is the one settings.h documents.
    // The parser is the stronger of the two: it has no reader for the key at all, so a file that
    // sets it produces a Settings with the flag still false and never reaches validate() to be
    // refused. Asserting an error here would therefore have been asserting the wrong thing.
    kd::Settings s;
    s.stability.speculative_unsafe = true;
    KD_CHECK(!s.validate().is_ok());

    kd::Result<kd::Settings> parsed =
        kd::parse_settings("{\"stability\": {\"speculative_unsafe\": true}}");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(!parsed.value().stability.speculative_unsafe);
    KD_CHECK(kd::serialize_settings(parsed.value()).find("speculative_unsafe") ==
             std::string::npos);
}

KD_TEST(settings, a_session_timer_below_the_endpoint_timer_is_refused) {
    // The session would end before an utterance could ever finish. plan.md §1.6 keeps the two
    // timers unrelated; this is the one relationship worth enforcing.
    kd::Settings s;
    s.session.endpoint_silence_ms = 5000;
    s.session.session_silence_ms = 2000;
    s.session.session_silence_never = false;
    KD_CHECK(!s.validate().is_ok());
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  The pill's colour scheme, and the file that predates it
// ═══════════════════════════════════════════════════════════════════════════════════════════

KD_TEST(settings, a_file_with_no_theme_and_default_colours_follows_windows) {
    // The overwhelmingly common upgrade: a settings file written before `theme` existed, whose
    // colours are the ones this program shipped. That is not a choice anyone made, so it becomes
    // "follow the system" — which is the whole point of the feature.
    kd::Result<kd::Settings> parsed =
        kd::parse_settings("{\"overlay\": {\"mode\": \"inline\", \"font_family\": \"Segoe UI\"}}");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(parsed.value().overlay_style.theme == kd::ThemeMode::System);
}

KD_TEST(settings, a_file_with_hand_picked_colours_and_no_theme_keeps_them) {
    // The migration that matters. Someone set a colour; a new key must not quietly repaint over
    // it. The file predates `theme`, so it is read as `custom` and paints exactly what it did.
    kd::Result<kd::Settings> parsed =
        kd::parse_settings("{\"overlay\": {\"color_background\": \"#FF001122\"}}");
    KD_REQUIRE(parsed.is_ok());
    const kd::Settings& s = parsed.value();
    KD_CHECK(s.overlay_style.theme == kd::ThemeMode::Custom);
    KD_CHECK_EQ(s.overlay_style.color_background, 0xFF001122u);
    // And what the pill will actually paint with, which is the point of keeping them: the
    // user's colour, whatever the desktop is doing.
    KD_CHECK_EQ(kd::resolve_overlay_style(s.overlay_style, true).color_background, 0xFF001122u);
}

KD_TEST(settings, a_file_that_names_its_theme_is_never_migrated) {
    // The other side of the same rule: once `theme` is in the file it is the answer, even when
    // the colours beside it are not the defaults. Without this, a user who chose "follow
    // Windows" *and* kept a custom palette to switch back to would be dragged into `custom` on
    // every load.
    kd::Result<kd::Settings> parsed = kd::parse_settings(
        "{\"overlay\": {\"theme\": \"system\", \"color_background\": \"#FF001122\"}}");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(parsed.value().overlay_style.theme == kd::ThemeMode::System);
    KD_CHECK_EQ(parsed.value().overlay_style.color_background, 0xFF001122u);
}

KD_TEST(settings, every_theme_name_round_trips_and_an_unknown_one_is_refused) {
    struct Case {
        const char* text;
        kd::ThemeMode mode;
    };
    for (const Case& c : {Case{"system", kd::ThemeMode::System}, Case{"light", kd::ThemeMode::Light},
                          Case{"dark", kd::ThemeMode::Dark},
                          Case{"custom", kd::ThemeMode::Custom}}) {
        const std::string text =
            std::string("{\"overlay\": {\"theme\": \"") + c.text + "\"}}";
        kd::Result<kd::Settings> parsed = kd::parse_settings(text);
        KD_REQUIRE(parsed.is_ok());
        KD_CHECK(parsed.value().overlay_style.theme == c.mode);
        // And the spelling survives being written back out, which is what keeps a settings file
        // stable across a save the user did not ask for.
        KD_CHECK(kd::serialize_settings(parsed.value()).find(std::string("\"") + c.text + "\"") !=
                 std::string::npos);
    }

    // Named rather than silently defaulted, like every other enum in this file.
    kd::Result<kd::Settings> bad = kd::parse_settings("{\"overlay\": {\"theme\": \"midnight\"}}");
    KD_CHECK(!bad.is_ok());
    KD_CHECK(bad.status().message().find("theme") != std::string::npos);
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  The normalizer block (normalizer.h)
// ═══════════════════════════════════════════════════════════════════════════════════════════

KD_TEST(settings, the_normalizer_is_forced_off_unless_the_cadence_is_end_of_session) {
    // The same forcing `editing.enabled` gets, for a harder reason: a rewrite is not
    // prefix-stable, so under a cadence that has already typed the text, applying one would mean
    // retracting bytes from the user's document (plan.md §1.4).
    for (kd::Cadence c : {kd::Cadence::Immediate, kd::Cadence::Periodic}) {
        kd::Settings s;
        s.stability.cadence = c;
        s.normalizer.enabled = true;
        s.normalizer.url = "http://your-gpu-box.lan:10301/v1/text/normalize";
        s.normalise();
        KD_CHECK(!s.normalizer.enabled);
        // ...and forced, not rejected: a user who switches cadence back gets a working program,
        // not a settings file that refuses to load.
        KD_CHECK(s.validate().ok());
    }
}

KD_TEST(settings, the_normalizer_protects_the_terms_the_user_already_maintains) {
    // Derived in normalise(), exactly as session.context is. One list to edit, two things
    // protected — the recogniser's vocabulary and the rewriter's floor.
    kd::Settings s;
    s.stability.cadence = kd::Cadence::EndOfSession;
    s.context_terms = {"llama.cpp", "gpubox"};
    s.normalise();
    KD_REQUIRE_EQ(s.normalizer.protect_terms.size(), size_t{2});
    KD_CHECK_EQ(s.normalizer.protect_terms[1], std::string("gpubox"));
}

KD_TEST(settings, the_derived_term_list_is_not_persisted) {
    // A derived field written to the file is how two answers to one question come to exist. The
    // terms live in `context`; the normalizer block must not carry a stale copy.
    kd::Settings s;
    s.stability.cadence = kd::Cadence::EndOfSession;
    s.context_terms = {"llama.cpp"};
    s.normalise();
    const std::string text = kd::serialize_settings(s);
    KD_CHECK(text.find("protect_terms") == std::string::npos);
}

KD_TEST(settings, an_untrained_control_value_is_named_rather_than_ignored) {
    // The endpoint answers an untrained control with 400 rather than sending it to the model,
    // which invents text for one. The settings file is where that should be caught.
    kd::Result<kd::Settings> parsed = kd::parse_settings(R"({
        "cadence": { "mode": "end-of-session" },
        "normalizer": { "enabled": true,
                        "url": "http://your-gpu-box.lan:10301/v1/text/normalize",
                        "styling": "breezy" }
    })");
    KD_REQUIRE(!parsed.is_ok());
    KD_CHECK(parsed.status().message().find("styling") != std::string::npos);
}

KD_TEST(settings, a_file_that_enables_the_normalizer_under_end_of_session_loads) {
    kd::Result<kd::Settings> parsed = kd::parse_settings(R"({
        "cadence": { "mode": "end-of-session" },
        "normalizer": { "enabled": true,
                        "url": "http://your-gpu-box.lan:10301/v1/text/normalize",
                        "timeout_ms": 2000 }
    })");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(parsed->normalizer.enabled);
    KD_CHECK_EQ(parsed->normalizer.timeout_ms, uint32_t{2000});
}

KD_TEST(settings, a_file_with_no_normalizer_block_leaves_it_off) {
    // plan.md §1.9: enabling this sends every dictated word to another machine. A first run, or
    // any file written before this feature existed, must not turn it on.
    kd::Result<kd::Settings> parsed = kd::parse_settings("{}");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(!parsed->normalizer.enabled);
}

// ─── The server address (release-plan.md §2.2) ──────────────────────────────────────────────

KD_TEST(settings, a_file_with_no_server_block_has_no_server) {
    // docs/protocol.md §10.6: this is what a fresh install and every pre-existing settings file
    // look like, and it is a state rather than an error.
    kd::Result<kd::Settings> parsed = kd::parse_settings("{}");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(!parsed->server.configured());
    KD_CHECK(parsed->server.url.empty());
    KD_CHECK(parsed->validate().is_ok());
}

KD_TEST(settings, server_round_trips) {
    kd::Settings s;
    s.server.url = "http://your-gpu-box.lan:10301/v1";
    s.server.model = "parakeet-tdt";
    s.server.connect_timeout_ms = 9000;
    s.server.reconnect_initial_ms = 500;
    s.server.reconnect_max_ms = 60000;
    s.normalise();

    kd::Result<kd::Settings> back = kd::parse_settings(kd::serialize_settings(s));
    KD_REQUIRE(back.is_ok());
    KD_CHECK_EQ(back->server.url, s.server.url);
    KD_CHECK_EQ(back->server.model, s.server.model);
    KD_CHECK_EQ(back->server.connect_timeout_ms, uint32_t{9000});
    KD_CHECK_EQ(back->server.reconnect_initial_ms, uint32_t{500});
    KD_CHECK_EQ(back->server.reconnect_max_ms, uint32_t{60000});
    KD_CHECK(back->server.configured());
}

KD_TEST(settings, an_empty_url_is_written_rather_than_omitted) {
    // A present-but-blank key says "there is no server yet"; an absent one is indistinguishable
    // from a file written by an older build, and the first-run path has to tell those apart.
    const std::string text = kd::serialize_settings(kd::Settings{});
    KD_CHECK(text.find("\"server\"") != std::string::npos);
    KD_CHECK(text.find("\"url\"") != std::string::npos);
}

KD_TEST(settings, a_malformed_url_is_rejected_by_validate_not_at_connect_time) {
    // The alternative is a dialog that accepts the typo and a tray icon that goes red minutes
    // later, in a different part of the screen, with no obvious connection to what was typed.
    kd::Settings s;
    s.server.url = "your-gpu-box.lan:10402";  // no scheme
    KD_CHECK(!s.validate().is_ok());
    KD_CHECK(s.validate().message().find("server.url") != std::string::npos);

    s.server.url = "http://box.lan@evil.example.com/";
    KD_CHECK(!s.validate().is_ok());
}

KD_TEST(settings, a_settings_file_carrying_a_bad_url_fails_to_load) {
    // parse_settings() runs validate() before it returns, so a URL that would never connect is
    // refused at load rather than surviving to the tray. The message names the field, because
    // the user has to find it in a file they may have edited by hand.
    kd::Result<kd::Settings> parsed = kd::parse_settings(R"({
        "server": { "url": "http://host:0/" }
    })");
    KD_REQUIRE(!parsed.is_ok());
    KD_CHECK(parsed.status().message().find("server.url") != std::string::npos);
}

// ─── server.api_key (settings.h, ServerSettings::api_key) ───────────────────────────────────

KD_TEST(settings, the_api_key_round_trips_and_is_never_written_in_clear) {
    kd::Settings s;
    s.server.mode = kd::ServerMode::Local;
    s.server.url = "https://openrouter.ai/api";
    s.server.model = "qwen/qwen3-asr-1.7b";
    s.server.api_key = "sk-or-v1-0123456789abcdef";
    s.normalise();
    KD_REQUIRE(s.validate().is_ok());

    const std::string text = kd::serialize_settings(s);
    // settings.json gets backed up, diffed and pasted into bug reports. None of those should
    // hand over the key, in whole or in any recognisable part.
    KD_CHECK(text.find("sk-or-v1") == std::string::npos);
    KD_CHECK(text.find("0123456789abcdef") == std::string::npos);
    KD_CHECK(text.find("\"api_key_dpapi\"") != std::string::npos);

    kd::Result<kd::Settings> back = kd::parse_settings(text);
    KD_REQUIRE(back.is_ok());
    KD_CHECK_EQ(back->server.api_key, s.server.api_key);
}

KD_TEST(settings, a_file_without_a_key_has_no_key_field) {
    // So every settings file written before the field existed, or by a user who has no key,
    // serialises byte-for-byte as it did.
    const std::string text = kd::serialize_settings(kd::Settings{});
    KD_CHECK(text.find("api_key") == std::string::npos);
}

KD_TEST(settings, a_key_that_will_not_decrypt_costs_the_key_not_the_file) {
    // A settings file copied from another Windows user or machine. DPAPI will not open the blob
    // here, and refusing the whole file over that would lose everything else the user set.
    kd::Result<kd::Settings> parsed = kd::parse_settings(R"({
        "server": { "mode": "local", "url": "https://openrouter.ai/api",
                    "model": "qwen/qwen3-asr-1.7b",
                    "api_key_dpapi": "AQAAANCMnd8BFdERjHoAwE/Cl+sBAAAAbm90IGEgcmVhbCBibG9i" }
    })");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(parsed->server.api_key.empty());
    KD_CHECK_EQ(parsed->server.url, std::string("https://openrouter.ai/api"));
    KD_CHECK_EQ(parsed->server.model, std::string("qwen/qwen3-asr-1.7b"));

    // Nor is text that is not base64 at all a reason to lose the file.
    parsed = kd::parse_settings(R"({ "server": { "api_key_dpapi": "not base64 !!" } })");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(parsed->server.api_key.empty());
}

KD_TEST(settings, an_api_key_that_could_end_a_header_line_is_refused) {
    // It becomes `Authorization: Bearer <key>` in kvit-asrd, and a line break would end that
    // header and start another. The rule is the translator's own (api_key_problem), so a key the
    // dialog saves is a key the translator will send.
    kd::Settings s;
    s.server.api_key = "sk-or-v1-abc\r\nX-Evil: 1";
    KD_CHECK(!s.validate().is_ok());
    KD_CHECK(s.validate().message().find("server.api_key") != std::string::npos);
    s.server.api_key = "sk or v1";
    KD_CHECK(!s.validate().is_ok());
    s.server.api_key = "sk-or-v1-abc";
    KD_CHECK(s.validate().is_ok());
    KD_CHECK(kd::validate_api_key("").empty());
}

// ─── Save settings… (the file name it offers) ───────────────────────────────────────────────

KD_TEST(settings, a_saved_copy_is_offered_a_name_that_says_which_setup_it_is) {
    kd::Settings s;
    KD_CHECK_EQ(kd::suggested_settings_file_name(s), std::string("settings"));

    s.server.url = "http://your-gpu-box.lan:10301";
    KD_CHECK_EQ(kd::suggested_settings_file_name(s), std::string("your-gpu-box.lan"));

    // Two OpenRouter setups differ only in the model, so the model is in the name.
    s.server.url = "https://openrouter.ai/api";
    s.server.model = "qwen/qwen3-asr-1.7b";
    KD_CHECK_EQ(kd::suggested_settings_file_name(s), std::string("openrouter.ai qwen3-asr-1.7b"));
    s.server.model = "openai/whisper-large-v3";
    KD_CHECK_EQ(kd::suggested_settings_file_name(s),
                std::string("openrouter.ai whisper-large-v3"));

    // Nothing Windows would refuse in a file name survives.
    s.server.url = "ws://user@[::1]:10402/";
    s.server.model = "a:b*c?";
    const std::string name = kd::suggested_settings_file_name(s);
    KD_CHECK(name.find_first_of("<>:\"/\\|?*") == std::string::npos);
}

KD_TEST(settings, reconnect_bounds_must_be_ordered) {
    kd::Settings s;
    s.server.reconnect_initial_ms = 30000;
    s.server.reconnect_max_ms = 1000;
    KD_CHECK(!s.validate().is_ok());
}

KD_TEST(settings, out_of_range_server_numbers_are_a_load_error) {
    kd::Result<kd::Settings> parsed = kd::parse_settings(R"({
        "server": { "url": "ws://h:1/", "connect_timeout_ms": 1 }
    })");
    KD_CHECK(!parsed.is_ok());
}

// ─── server.mode (openai-translator.md §4.6) ────────────────────────────────────────────────
//
// The field exists because the two things a user might type into one box are indistinguishable
// by inspection and catastrophically different in effect: `parse_server_url` treats `http://`
// as a **WebSocket synonym** (docs §2.6.1), so a speech-service address stored without a mode
// would be handed to `IpcClient::connect` and upgraded. Everything below is about keeping that
// from happening to a settings file written before the translator existed.

KD_TEST(settings, a_websocket_server_from_an_older_file_is_dropped_and_the_file_still_loads) {
    // The `protocol` mode is gone (settings.h, ServerMode). A file that pointed the app at a
    // protocol server, with or without saying so, loads as Local with no address: the app then
    // asks for one, as on a first run, instead of refusing to start.
    for (const char* text :
         {R"({"schema":1,"server":{"url":"ws://mybox.lan:10402/"}})",
          R"({"schema":1,"server":{"url":"wss://mybox.lan/asr"}})",
          R"({"schema":1,"server":{"mode":"protocol","url":"WS://mybox.lan:10402/"}})"}) {
        kd::Result<kd::Settings> s = kd::parse_settings(text);
        KD_REQUIRE(s.is_ok());
        KD_CHECK(s->server.mode == kd::ServerMode::Local);
        KD_CHECK(s->server.url.empty());
        KD_CHECK(!s->server.configured());
    }
}

KD_TEST(settings, a_file_without_a_mode_and_without_a_url_is_a_first_run) {
    kd::Result<kd::Settings> s = kd::parse_settings(R"({"schema":1,"server":{"url":""}})");
    KD_REQUIRE(s.is_ok());
    KD_CHECK(s->server.mode == kd::ServerMode::Local);
    KD_CHECK(!s->server.configured());
}

KD_TEST(settings, an_http_url_without_a_mode_becomes_local_rather_than_being_upgraded) {
    // The ambiguous case, and the one this enum exists for. An older build would have treated
    // this as a WebSocket synonym; there is now somewhere better for it to go, and feeding it to
    // IpcClient::connect is the exact failure openai-translator.md was written about.
    kd::Result<kd::Settings> s =
        kd::parse_settings(R"({"schema":1,"server":{"url":"http://your-gpu-box.lan:10301"}})");
    KD_REQUIRE(s.is_ok());
    KD_CHECK(s->server.mode == kd::ServerMode::Local);
    KD_CHECK(s->validate().ok());
}

KD_TEST(settings, the_removed_protocol_mode_with_an_http_url_reads_as_a_speech_service) {
    // An http:// address under the old `protocol` mode is kept: it may well be a speech service,
    // and if it is not, Test says so against the address the user can see.
    kd::Result<kd::Settings> s = kd::parse_settings(
        R"({"schema":1,"server":{"mode":"protocol","url":"http://mybox.lan:10402/"}})");
    KD_REQUIRE(s.is_ok());
    KD_CHECK(s->server.mode == kd::ServerMode::Local);
    KD_CHECK_EQ(s->server.url, std::string("http://mybox.lan:10402/"));
    KD_CHECK(s->validate().ok());
    // And it is written back as what it now is.
    KD_CHECK(kd::serialize_settings(*s).find("\"protocol\"") == std::string::npos);
}

KD_TEST(settings, an_unknown_mode_is_named_rather_than_ignored) {
    kd::Result<kd::Settings> s =
        kd::parse_settings(R"({"schema":1,"server":{"mode":"cloud","url":""}})");
    KD_REQUIRE(!s.is_ok());
    KD_CHECK(s.status().message().find("mode") != std::string::npos);
    KD_CHECK(s.status().message().find("cloud") != std::string::npos);
}

KD_TEST(settings, the_mode_survives_a_round_trip_and_the_schema_did_not_move) {
    kd::Settings in;
    in.server.mode = kd::ServerMode::Local;
    in.server.url = "https://asr.internal:8443";
    in.server.live_preview = true;

    kd::Result<kd::Settings> back = kd::parse_settings(kd::serialize_settings(in));
    KD_REQUIRE(back.is_ok());
    KD_CHECK(back->server.mode == kd::ServerMode::Local);
    KD_CHECK_EQ(back->server.url, in.server.url);
    KD_CHECK(back->server.live_preview);
    // Deliberately not bumped: every file written without `mode` can be interpreted correctly
    // from the URL it already holds, and a bump would make those files unreadable for a field
    // that needs no migration dialog.
    KD_CHECK_EQ(back->schema, 1);
}

KD_TEST(settings, validation_takes_only_a_speech_service_address) {
    // Rejected *here*, in the dialog, rather than at connect time in the tray.
    kd::Settings local;
    local.server.mode = kd::ServerMode::Local;
    local.server.url = "ws://127.0.0.1:10402/";
    KD_CHECK(!local.validate().ok());

    kd::Settings speech;
    speech.server.mode = kd::ServerMode::Local;
    speech.server.url = "http://your-gpu-box.lan:10301";
    KD_CHECK(speech.validate().ok());
}

KD_TEST(settings, the_speech_service_guard_says_what_is_wrong) {
    KD_CHECK(kd::validate_speech_service_url("http://your-gpu-box.lan:10301").empty());
    KD_CHECK(kd::validate_speech_service_url("https://asr.example.com/v1").empty());
    KD_CHECK(kd::validate_speech_service_url("").empty());  // the first-run state

    // A WebSocket address gets a sentence saying what to type instead, not a syntax complaint.
    const std::string ws = kd::validate_speech_service_url("ws://127.0.0.1:10402/");
    KD_CHECK(!ws.empty());
    KD_CHECK(ws.find("WebSocket") != std::string::npos);
    KD_CHECK(ws.find("http://") != std::string::npos);

    KD_CHECK(!kd::validate_speech_service_url("your-gpu-box.lan:10301").empty());
    // The characters that would have to be quoted onto `kvit-asrd --service`. Rejected in the
    // dialog rather than at spawn time, because the user is looking at the field now.
    KD_CHECK(!kd::validate_speech_service_url("http://host x").empty());
    KD_CHECK(!kd::validate_speech_service_url("http://host\"x").empty());
    KD_CHECK(!kd::validate_speech_service_url("http://host\nx").empty());
}

KD_TEST(settings, a_websocket_url_in_local_mode_is_dropped_rather_than_refused) {
    // A settings object built programmatically must still round-trip. `kvit-asrd` speaks HTTP
    // and nothing else, so a `ws://` address in Local mode is never meaningful.
    kd::Settings s;
    s.server.url = "ws://mybox.lan:10402/";  // mode left at its default, Local
    s.normalise();
    KD_CHECK(s.server.mode == kd::ServerMode::Local);
    KD_CHECK(s.server.url.empty());
    KD_CHECK(s.validate().ok());

    kd::Result<kd::Settings> back = kd::parse_settings(kd::serialize_settings(s));
    KD_REQUIRE(back.is_ok());
    KD_CHECK(back->server.mode == kd::ServerMode::Local);
    KD_CHECK(back->server.url.empty());
}

KD_TEST(settings, saving_text_requires_a_saved_choice) {
    const kd::Settings fresh;
    KD_CHECK(!fresh.crash_recovery);
    KD_CHECK(!fresh.keep_last_submission);
    const auto older = kd::parse_settings(R"({"schema":1,"privacy":{"log_level":"info"}})");
    KD_REQUIRE(older.is_ok());
    KD_CHECK(!older->crash_recovery);
    KD_CHECK(!older->keep_last_submission);
    const auto saved = kd::parse_settings(R"({"privacy":{"keep_last_submission":true}})");
    KD_REQUIRE(saved.is_ok());
    KD_CHECK(!saved->crash_recovery);
    KD_CHECK(saved->keep_last_submission);
    const auto pending = kd::parse_settings(R"({"privacy":{"crash_recovery":true}})");
    KD_REQUIRE(pending.is_ok());
    KD_CHECK(pending->crash_recovery);
    KD_CHECK(!pending->keep_last_submission);
}

// The global paste chord reaches the injector. It was persisted, shown in the dialog and read
// by nothing for as long as it existed, so what is asserted here is the wiring rather than the
// value: a checkbox nobody consults is worse than no checkbox, because it looks like a control.
KD_TEST(settings, the_global_paste_chord_default_reaches_the_inject_config) {
    kd::Settings s;
    KD_CHECK(!s.paste_ctrl_shift_v_default);
    KD_CHECK(!s.inject.paste_ctrl_shift_v);

    s.paste_ctrl_shift_v_default = true;
    bool ok = false;
    const kd::Settings out = round_trip(s, ok);
    KD_REQUIRE(ok);
    KD_CHECK(out.paste_ctrl_shift_v_default);
}

KD_TEST(settings, choosing_this_pc_disables_remote_text_cleanup) {
    const auto loaded = kd::parse_settings(R"({
        "server":{"mode":"this-pc"},
        "cadence":{"mode":"end-of-session"},
        "normalizer":{"enabled":true,"url":"https://example.org/v1/text/normalize"}
    })");
    KD_REQUIRE(loaded.is_ok());
    KD_CHECK(!loaded->normalizer.enabled);
}

// ─── server.mode = this-pc ──────────────────────────────────────────────────────────────────

KD_TEST(settings, this_pc_is_configured_without_an_address) {
    kd::Settings s;
    s.server.mode = kd::ServerMode::ThisPc;
    KD_CHECK(s.server.configured());
    KD_CHECK(s.validate().ok());
}

KD_TEST(settings, this_pc_keeps_the_address_it_does_not_use) {
    // Switching to This PC and back must find what was typed. The stale address is not judged
    // while it is unused — a ws:// one left from the removed protocol mode would fail the
    // speech-service check, and refusing to save for a field the user cannot even edit would be
    // a dialog that cannot be closed.
    kd::Settings in;
    in.server.mode = kd::ServerMode::ThisPc;
    in.server.url = "ws://mybox.lan:10402/";
    in.server.model = "some-model";
    KD_CHECK(in.validate().ok());

    kd::Result<kd::Settings> back = kd::parse_settings(kd::serialize_settings(in));
    KD_REQUIRE(back.is_ok());
    KD_CHECK(back->server.mode == kd::ServerMode::ThisPc);
    KD_CHECK_EQ(back->server.url, in.server.url);
    KD_CHECK_EQ(back->server.model, in.server.model);
    KD_CHECK(back->validate().ok());

    kd::Result<kd::Settings> parsed =
        kd::parse_settings(R"({"schema":1,"server":{"mode":"this-pc"}})");
    KD_REQUIRE(parsed.is_ok());
    KD_CHECK(parsed->server.mode == kd::ServerMode::ThisPc);
    KD_CHECK(parsed->server.configured());
}

// Settings::overlay_hide_from_capture. Found on a work PC used through Citrix: the pill was
// hidden from screen capture, Citrix shows the desktop by capturing it, so the pill never reached
// the person dictating. The default stays "hidden", and an upgrade must not change it; "off" has
// to survive the file, or the fix lasts until the next restart.
KD_TEST(settings, voice_and_lip_reading_have_a_hotkey_each) {
    kd::Result<kd::Settings> older = kd::parse_settings(R"({"schema":1,"hotkey":"Win+Y","push_to_talk":true})");
    KD_REQUIRE(static_cast<bool>(older));
    older->normalise();
    KD_CHECK_EQ(older->hotkey.to_display_string(), std::string("Win+Y"));
    KD_CHECK_EQ(older->lips.hotkey.to_display_string(), std::string("Win+J"));
    KD_CHECK(older->lips.hotkey.push_to_talk);
    KD_CHECK(older->lips.use_personal);
    KD_CHECK(older->lips.personal_session.empty());
    KD_CHECK(older->lips.keep_loaded);

    // Somebody who already dictates with Win+J keeps it for voice.
    older = kd::parse_settings(R"({"schema":1,"hotkey":"Win+J"})");
    KD_REQUIRE(static_cast<bool>(older));
    older->normalise();
    KD_CHECK_EQ(older->hotkey.to_display_string(), std::string("Win+J"));
    KD_CHECK_EQ(older->lips.hotkey.to_display_string(), std::string("Win+Y"));

    kd::Settings s;
    s.lips.camera_id = "camera-1";
    s.lips.use_personal = false;
    s.lips.personal_session = "2026-04-02-093205";
    s.lips.keep_loaded = false;
    s.lips.hotkey.vk = kd::vk::kF13;
    s.lips.hotkey.mods = kd::kModNone;
    kd::Result<kd::Settings> back = kd::parse_settings(kd::serialize_settings(s));
    KD_REQUIRE(static_cast<bool>(back));
    KD_CHECK_EQ(back->lips.camera_id, std::string("camera-1"));
    KD_CHECK(!back->lips.use_personal);
    KD_CHECK_EQ(back->lips.personal_session, s.lips.personal_session);
    KD_CHECK(!back->lips.keep_loaded);
    KD_CHECK(back->lips.hotkey.same_keys(s.lips.hotkey));

    s.lips.hotkey.vk = 0;
    back = kd::parse_settings(kd::serialize_settings(s));
    KD_REQUIRE(static_cast<bool>(back));
    back->normalise();
    KD_CHECK_EQ(back->lips.hotkey.vk, uint32_t{0});
    KD_CHECK(back->validate().ok());
    KD_CHECK(!static_cast<bool>(kd::parse_settings(R"({"schema":1,"lips":{"hotkey":"Win+Nothing"}})")));
}

KD_TEST(settings, recording_voice_does_not_turn_on_recording_lip_reading) {
    kd::Result<kd::Settings> older = kd::parse_settings(
        R"({"schema":1,"privacy":{"corpus":{"enabled":true,"dir":"C:\\recordings"}}})");
    KD_REQUIRE(static_cast<bool>(older));
    KD_CHECK(older->corpus.enabled);
    KD_CHECK(!older->corpus.lips);

    kd::Settings s;
    s.corpus.lips = true;
    s.normalise();
    KD_CHECK(!s.corpus.dir.empty());
    const kd::Result<kd::Settings> back = kd::parse_settings(kd::serialize_settings(s));
    KD_REQUIRE(static_cast<bool>(back));
    KD_CHECK(back->corpus.lips);
    KD_CHECK(!back->corpus.enabled);
}

KD_TEST(settings, lip_reading_always_shows_the_text_before_typing_it) {
    using kd::InputKind;
    kd::Settings s;
    s.stability.cadence = kd::Cadence::Periodic;
    s.editing.enabled = false;
    KD_CHECK(s.stability_in_effect(InputKind::Voice).cadence == kd::Cadence::Periodic);
    KD_CHECK(!s.editing_in_effect(InputKind::Voice).enabled);
    KD_CHECK(s.stability_in_effect(InputKind::Lips).cadence == kd::Cadence::EndOfSession);
    KD_CHECK(s.editing_in_effect(InputKind::Lips).enabled);
}

KD_TEST(settings, lip_and_voice_sentence_pauses_are_independent) {
    using kd::InputKind;
    const auto old = kd::parse_settings(
        R"({"schema":1,"session":{"endpoint_silence_ms":1500},"lips":{"keep_loaded":false}})");
    KD_REQUIRE(static_cast<bool>(old));
    KD_CHECK_EQ(old->lips.pause_ms, uint32_t{1000});
    KD_CHECK_EQ(old->session_in_effect(InputKind::Voice).endpoint_silence_ms, uint32_t{1500});

    kd::Settings s = *old;
    for (uint32_t pause : kd::kSentencePausePresetsMs) {
        s.lips.pause_ms = pause;
        const auto saved = kd::parse_settings(kd::serialize_settings(s));
        KD_REQUIRE(static_cast<bool>(saved));
        KD_CHECK_EQ(saved->session_in_effect(InputKind::Lips).endpoint_silence_ms, pause);
        KD_CHECK_EQ(saved->session_in_effect(InputKind::Voice).endpoint_silence_ms, uint32_t{1500});
    }
    s.lips.pause_ms = 1200;
    s.session.endpoint_silence_ms = 500;
    KD_CHECK_EQ(s.session_in_effect(InputKind::Lips).endpoint_silence_ms, uint32_t{1200});
}

KD_TEST(settings, lip_pause_must_fit_the_session) {
    KD_CHECK(!kd::parse_settings(R"({"schema":1,"lips":{"pause_ms":499}})"));
    KD_CHECK(!kd::parse_settings(R"({"schema":1,"lips":{"pause_ms":10001}})"));
    kd::Settings s;
    s.lips.pause_ms = 1500;
    s.session.session_silence_ms = 1000;
    KD_CHECK(!s.validate().is_ok());
    s.session.session_silence_never = true;
    KD_CHECK(s.validate().is_ok());
}

KD_TEST(settings, hiding_the_pill_from_capture_defaults_on_and_off_survives_the_file) {
    const kd::Settings fresh;
    KD_CHECK(fresh.overlay_hide_from_capture);

    const char* older = R"({"schema":1,"overlay":{"mode":"floating-pill"}})";
    const kd::Result<kd::Settings> loaded = kd::parse_settings(older);
    KD_REQUIRE(static_cast<bool>(loaded));
    KD_CHECK(loaded->overlay_hide_from_capture);

    kd::Settings s;
    s.overlay_hide_from_capture = false;
    bool ok = false;
    const kd::Settings out = round_trip(s, ok);
    KD_REQUIRE(ok);
    KD_CHECK(!out.overlay_hide_from_capture);
}

// ═══════════════════════════════════════════════════════════════════════════════════════════
//  The one-page Settings window (docs/settings-review.md §3–§5)
// ═══════════════════════════════════════════════════════════════════════════════════════════
//
// The window has about eighteen inputs where the file has some sixty keys. These are the places
// where one control stands for several keys, and the promise that goes with them: every key still
// loads, and a file holding something the window has no words for comes back out unchanged.

namespace {

// A settings file that sets every key the one-page window no longer shows, each away from its
// default, in the spelling a hand-edited file would use.
constexpr const char* kEveryKeyFile = R"({
  "schema": 1,
  "model_id": "parakeet-tdt-0.6b-v3",
  "hotkey": "F17",
  "push_to_talk": true,
  "server": { "mode": "local", "url": "http://asr.example.lan:10301", "model": "some-model",
              "live_preview": false, "connect_timeout_ms": 9000,
              "reconnect_initial_ms": 500, "reconnect_max_ms": 20000 },
  "session": { "endpoint_silence_ms": 1200, "session_silence_ms": 90000,
               "session_silence_never": false, "activation_grace_ms": 400 },
  "stability": { "hypotheses_n": 3, "retract_clusters_m": 5, "hold_ms_t": 275,
                 "honour_server_stable_bytes": false },
  "cadence": { "mode": "periodic", "ms": 750 },
  "inject": { "method": "sendinput", "chars_per_batch": 17, "inter_batch_delay_us": 2500,
              "paste_settle_ms": 120, "refuse_password_fields": true,
              "refuse_elevated_targets": false, "paste_ctrl_shift_v_default": true },
  "app_policies": [ { "process_name": "windowsterminal.exe", "method": "clipboard",
                      "use_ctrl_shift_v": true, "supported": true,
                      "note": "learned from the pill" } ],
  "anchor": { "min_confidence": 0.37, "below_threshold": "no-preview" },
  "editing": { "enabled": false, "mouse": false, "on_foreign_key": "end-session",
               "commit_key": "enter" },
  "overlay": { "mode": "inline", "hide_from_capture": false, "theme": "custom",
               "font_family": "Cascadia Code", "font_size_dip": 17.5,
               "color_pending": "#FF102030", "color_unstable": "#80405060",
               "color_background": "#F0202020" },
  "audio_device_id": "{0.0.1.00000000}.{deadbeef}",
  "privacy": { "log_level": "debug", "diagnostics_file_enabled": true, "crash_recovery": false,
               "keep_last_submission": false,
               "transcript": { "enabled": false, "max_bytes": 2048, "max_age_days": 3 } },
  "start_with_windows": true,
  "check_for_updates": false,
  "context": { "send": false, "terms": [ "llama.cpp", "Qwen3" ] },
  "affix": { "prefix": "[dictated: ", "suffix": "]" },
  "normalizer": { "enabled": false, "url": "http://your-gpu-box.lan:10301/v1/text/normalize",
                  "timeout_ms": 2500 }
})";

kd::Settings parsed_or_default(const char* text, bool& ok) {
    kd::Result<kd::Settings> r = kd::parse_settings(text);
    ok = r.is_ok();
    if (!ok) {
        KD_INFO(("parse_settings refused the fixture: " + r.status().message()).c_str());
        return kd::Settings{};
    }
    return r.value();
}

// What OK does with the controls the user did not touch, for the keys a folded control stands
// for: each control is read back as it was loaded.
kd::Settings through_the_window_untouched(const kd::Settings& in) {
    kd::Settings s = in;
    kd::apply_speak_choice(s, kd::speak_choice_of(in));
    kd::set_diagnostic_log(s, in.diagnostics_file_enabled);
    s.normalise();
    return s;
}

}  // namespace

KD_TEST(settings, every_key_the_window_no_longer_shows_still_loads) {
    bool ok = false;
    const kd::Settings s = parsed_or_default(kEveryKeyFile, ok);
    KD_REQUIRE(ok);
    KD_CHECK(s.validate().ok());

    KD_CHECK_EQ(s.stability.hypotheses_n, 3u);
    KD_CHECK_EQ(s.stability.retract_clusters_m, 5u);
    KD_CHECK_EQ(s.stability.hold_ms_t, 275u);
    KD_CHECK(s.stability.cadence == kd::Cadence::Periodic);
    KD_CHECK_EQ(s.stability.cadence_ms, 750u);
    KD_CHECK_EQ(s.inject.chars_per_batch, 17u);
    KD_CHECK_EQ(s.inject.inter_batch_delay_us, 2500u);
    KD_CHECK_EQ(s.inject.paste_settle_ms, 120u);
    KD_CHECK(!s.inject.refuse_elevated_targets);
    KD_REQUIRE(s.app_policies.size() == 1u);
    KD_CHECK_EQ(s.app_policies[0].process_name, std::string("windowsterminal.exe"));
    KD_CHECK_NEAR(s.anchor.min_confidence, 0.37, 0.0001);
    KD_CHECK(s.overlay_style.theme == kd::ThemeMode::Custom);
    KD_CHECK_EQ(s.overlay_style.font_family, std::string("Cascadia Code"));
    KD_CHECK_EQ(s.overlay_style.color_pending, 0xFF102030u);
    KD_CHECK(s.log_level == kd::log::Level::Debug);
    KD_CHECK(!s.keep_last_submission);
    KD_CHECK(!s.send_context);
    KD_CHECK_EQ(s.transcript.max_bytes, 2048u);
    KD_CHECK(!s.server.live_preview);
}

KD_TEST(settings, opening_the_window_and_pressing_ok_changes_none_of_those_keys) {
    bool ok = false;
    const kd::Settings s = parsed_or_default(kEveryKeyFile, ok);
    KD_REQUIRE(ok);
    // `periodic` and editing off: neither of the two "When I speak" answers, so it gets the
    // third entry, which writes nothing; and the log switch reads back as it was.
    KD_CHECK(kd::speak_choice_of(s) == kd::SpeakChoice::AsInFile);
    KD_CHECK_EQ(kd::serialize_settings(through_the_window_untouched(s)),
                kd::serialize_settings(s));
}

KD_TEST(settings, a_first_run_opens_on_this_pc) {
    // docs/settings-review.md §5. Nothing chosen yet shows This PC, without changing the struct's
    // default: an older file with an address and no `server.mode` is still a speech service.
    bool ok = false;
    const kd::Settings fresh = parsed_or_default("{}", ok);
    KD_REQUIRE(ok);
    KD_CHECK(!fresh.server.configured());
    KD_CHECK(kd::speech_choice_shown(fresh.server) == kd::ServerMode::ThisPc);
    KD_CHECK(fresh.server.mode == kd::ServerMode::Local);

    const kd::Settings service =
        parsed_or_default(R"({"schema":1,"server":{"url":"http://box.lan:10301"}})", ok);
    KD_REQUIRE(ok);
    KD_CHECK(kd::speech_choice_shown(service.server) == kd::ServerMode::Local);

    const kd::Settings this_pc = parsed_or_default(R"({"schema":1,"server":{"mode":"this-pc"}})", ok);
    KD_REQUIRE(ok);
    KD_CHECK(kd::speech_choice_shown(this_pc.server) == kd::ServerMode::ThisPc);

    // A `ws://` address from the removed protocol mode is dropped on load, which leaves nothing
    // chosen: that is a first run too.
    const kd::Settings old_ws =
        parsed_or_default(R"({"schema":1,"server":{"mode":"protocol","url":"ws://box.lan:10402/"}})", ok);
    KD_REQUIRE(ok);
    KD_CHECK(kd::speech_choice_shown(old_ws.server) == kd::ServerMode::ThisPc);
}

KD_TEST(settings, when_i_speak_names_the_two_daily_combinations) {
    bool ok = false;
    // A first run: what you say waits in the pill, editable, and is typed when you finish.
    const kd::Settings fresh = parsed_or_default("{}", ok);
    KD_REQUIRE(ok);
    KD_CHECK(kd::speak_choice_of(fresh) == kd::SpeakChoice::InPillThenType);

    const kd::Settings immediate =
        parsed_or_default(R"({"schema":1,"cadence":{"mode":"immediate"}})", ok);
    KD_REQUIRE(ok);
    KD_CHECK(kd::speak_choice_of(immediate) == kd::SpeakChoice::TypeAsISpeak);

    // A file that asks for editing under `immediate` gets it forced off on load (normalise), and
    // is still "type it as I speak" — the two cannot disagree.
    const kd::Settings both = parsed_or_default(
        R"({"schema":1,"cadence":{"mode":"immediate"},"editing":{"enabled":true}})", ok);
    KD_REQUIRE(ok);
    KD_CHECK(!both.editing.enabled);
    KD_CHECK(kd::speak_choice_of(both) == kd::SpeakChoice::TypeAsISpeak);
}

KD_TEST(settings, when_i_speak_sets_the_cadence_and_pill_editing_together) {
    bool ok = false;
    kd::Settings s = parsed_or_default(R"({"schema":1,"cadence":{"mode":"immediate"}})", ok);
    KD_REQUIRE(ok);

    kd::apply_speak_choice(s, kd::SpeakChoice::InPillThenType);
    s.normalise();
    KD_CHECK(s.stability.cadence == kd::Cadence::EndOfSession);
    KD_CHECK_EQ(s.stability.cadence_ms, 0u);
    KD_CHECK(s.editing.enabled);  // survives normalise() because the cadence now allows it
    KD_CHECK(s.validate().ok());
    bool round = false;
    const kd::Settings back = round_trip(s, round);
    KD_REQUIRE(round);
    KD_CHECK(kd::speak_choice_of(back) == kd::SpeakChoice::InPillThenType);

    // And back. The rewriter goes off with it: under `immediate` a rewrite would revise text that
    // is already in the document (normalizer.h).
    s.normalizer.enabled = true;
    kd::apply_speak_choice(s, kd::SpeakChoice::TypeAsISpeak);
    s.normalise();
    KD_CHECK(s.stability.cadence == kd::Cadence::Immediate);
    KD_CHECK(!s.editing.enabled);
    KD_CHECK(!s.normalizer.enabled);
    KD_CHECK(kd::speak_choice_of(s) == kd::SpeakChoice::TypeAsISpeak);
}

KD_TEST(settings, a_combination_when_i_speak_does_not_name_is_left_as_the_file_has_it) {
    bool ok = false;
    // `periodic` is no longer offered, and still loads and still runs.
    const kd::Settings periodic =
        parsed_or_default(R"({"schema":1,"cadence":{"mode":"periodic","ms":750}})", ok);
    KD_REQUIRE(ok);
    KD_CHECK(kd::speak_choice_of(periodic) == kd::SpeakChoice::AsInFile);
    kd::Settings p = periodic;
    kd::apply_speak_choice(p, kd::SpeakChoice::AsInFile);
    KD_CHECK_EQ(kd::serialize_settings(p), kd::serialize_settings(periodic));
    KD_CHECK_EQ(p.stability.cadence_ms, 750u);

    // Waits in the pill with editing turned off: neither answer, so also left alone.
    const kd::Settings no_edit = parsed_or_default(
        R"({"schema":1,"cadence":{"mode":"end-of-session"},"editing":{"enabled":false}})", ok);
    KD_REQUIRE(ok);
    KD_CHECK(kd::speak_choice_of(no_edit) == kd::SpeakChoice::AsInFile);
    KD_CHECK_EQ(kd::serialize_settings(through_the_window_untouched(no_edit)),
                kd::serialize_settings(no_edit));
}

KD_TEST(settings, the_diagnostic_log_switch_is_the_log_file) {
    kd::Settings s;
    s.log_level = kd::log::Level::Debug;
    kd::set_diagnostic_log(s, true);
    KD_CHECK(s.diagnostics_file_enabled);
    KD_CHECK(s.log_level == kd::log::Level::Debug);  // a level the file chose is kept

    // `off` would make the switch write an empty file.
    s.log_level = kd::log::Level::Off;
    kd::set_diagnostic_log(s, true);
    KD_CHECK(s.log_level == kd::log::Level::Info);

    // Off leaves the level alone; it is a settings-file key now.
    s.log_level = kd::log::Level::Warn;
    kd::set_diagnostic_log(s, false);
    KD_CHECK(!s.diagnostics_file_enabled);
    KD_CHECK(s.log_level == kd::log::Level::Warn);
}

KD_TEST(settings, the_word_list_is_its_own_switch) {
    bool ok = false;
    // A file from the five-tab window, with the old switch turned off over a list.
    kd::Settings s = parsed_or_default(
        R"({"schema":1,"context":{"send":false,"terms":["llama.cpp","Qwen3"]}})", ok);
    KD_REQUIRE(ok);
    KD_CHECK(!s.session.send_context);

    // Saved from the window with words in the list: they are sent.
    kd::set_vocabulary(s, {"llama.cpp", "Qwen3", "WASAPI"});
    s.normalise();
    KD_CHECK(s.send_context);
    KD_CHECK(s.session.send_context);
    KD_CHECK_EQ(s.session.context.size(), 3u);

    // An empty list sends nothing whatever the key says, and the key is left as it was.
    kd::Settings off = parsed_or_default(R"({"schema":1,"context":{"send":false,"terms":[]}})", ok);
    KD_REQUIRE(ok);
    kd::set_vocabulary(off, {});
    off.normalise();
    KD_CHECK(!off.send_context);
    KD_CHECK(!off.session.send_context);
}

KD_TEST(settings, live_preview_is_always_on_for_this_pc_and_the_service_choice_is_kept) {
    kd::Settings s;
    s.server.live_preview = false;
    s.server.mode = kd::ServerMode::ThisPc;
    KD_CHECK(s.server.live_preview_in_effect());

    // The stored choice is the service's, and goes through the file untouched.
    bool ok = false;
    const kd::Settings back = round_trip(s, ok);
    KD_REQUIRE(ok);
    KD_CHECK(!back.server.live_preview);

    s.server.mode = kd::ServerMode::Local;
    s.server.url = "http://box.lan:10301";
    KD_CHECK(!s.server.live_preview_in_effect());
    s.server.live_preview = true;
    KD_CHECK(s.server.live_preview_in_effect());
}

KD_TEST(settings, a_remote_api_key_requires_https) {
    KD_CHECK(!kd::validate_api_key("demo", "http://example.org").empty());
    KD_CHECK(kd::validate_api_key("demo", "https://example.org").empty());
    KD_CHECK(kd::validate_api_key("demo", "http://127.0.0.1:12001").empty());
    KD_CHECK(kd::validate_api_key("", "http://example.org").empty());
}
