// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "training.h"
#include "files.h"
#include "prompts.h"

#include <ATen/Parallel.h>
#include <c10/core/InferenceMode.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>

namespace lips {
namespace {

using kd::json::Value;
using std::string;
using std::vector;

Value number(int n) { return Value::number(int64_t(n)); }

Value read_json(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    Value data;
    kd::json::Error error;
    if (!in || fs::file_size(file) > 1024 * 1024 ||
        !kd::json::parse_object(string(std::istreambuf_iterator<char>(in), {}), data, error))
        throw std::runtime_error("Cannot read the session file.");
    return data;
}

void write_json(const fs::path& file, const Value& data) {
    auto tmp = fs::path(file).replace_extension(".tmp");
    std::ofstream out(tmp, std::ios::binary);
    out << kd::json::serialize_pretty(data) << '\n';
    out.close();
    if (!out) throw std::runtime_error("Could not write the session file.");
    fs::rename(tmp, file);
}

Value plan(const Session& session, const string& mode) {
    if (mode != "Read aloud" && mode != "Whisper" && mode != "Mouth silently")
        throw std::runtime_error("Choose how you will speak.");
    auto result = Value::object(), lines = Value::array(), tests = Value::array();
    for (const auto& s : session.prompts) lines.push_back(Value::string(s));
    for (int i = 3; i < 80; i += 4) tests.push_back(number(i));
    result.set("mode", Value::string(mode));
    result.set("sentences", lines);
    result.set("test_indices", tests);
    auto recipe = Value::object();
    recipe.set("mode", Value::string("front"));
    recipe.set("epochs", number(5));
    recipe.set("lr", Value::number(0.0001));
    recipe.set("seed", number(42));
    result.set("training", recipe);
    result.set("model", Value::string("FLARE large, mouth and face"));
    result.set("beam", number(20));
    return result;
}

// Object field order can differ between versions. Sentence and test order cannot.
bool matches(const Value& a, const Value& b) {
    if (!a.is_object()) return kd::json::serialize(a) == kd::json::serialize(b);
    if (!b.is_object() || a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        auto value = b.find(a.key_at(i));
        if (!value || !matches(*a.value_at(i), *value)) return false;
    }
    return true;
}

// FLARE Large has an English vocabulary. Ignore case and edge punctuation,
// and count "twenty five" and "25" as the same word.
vector<string> words(const string& text) {
    static const vector<string> small{"zero","one","two","three","four","five","six","seven","eight",
        "nine","ten","eleven","twelve","thirteen","fourteen","fifteen","sixteen","seventeen","eighteen","nineteen"};
    static const vector<string> tens{"twenty","thirty","forty","fifty","sixty","seventy","eighty","ninety"};
    vector<string> result;
    std::istringstream in(text);
    bool join = false;
    for (string s; in >> s;) {
        for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c + 32);
        constexpr auto marks = ".,?!\"'();:-";
        auto l = s.find_first_not_of(marks);
        if (l == string::npos) continue;
        s = s.substr(l, s.find_last_not_of(marks) - l + 1);
        auto n = std::find(small.begin(), small.end(), s) - small.begin();
        if (join && n > 0 && n < 10) {
            result.back().back() = char('0' + n);
            join = false;
            continue;
        }
        auto t = std::find(tens.begin(), tens.end(), s) - tens.begin();
        join = t < 8;
        if (n < 20) s = std::to_string(n);
        if (join) s = std::to_string(20 + 10 * t);
        result.push_back(s);
    }
    return result;
}

Labels training_labels(const Model& model, const Session& session) {
    // Only the fixed guided prompts need tokenization. Check each stored
    // sequence against the model's vocabulary and the displayed sentence.
    Labels labels;
    std::istringstream rows(pieces);
    for (const auto& prompt : session.prompts) {
        string line, decoded;
        std::getline(rows, line);
        std::istringstream ids(line);
        auto& out = labels.emplace_back();
        for (int64_t id; ids >> id;) {
            decoded += model.decoder.pieces.at(id);
            out.push_back(id);
        }
        if (out.empty() || words(decoded) != words(prompt))
            throw std::runtime_error("The training labels do not match the guided sentences.");
    }
    return labels;
}

int errors(const vector<string>& reference, const string& prediction) {
    vector<int> costs(reference.size() + 1);
    std::iota(costs.begin(), costs.end(), 0);
    for (const auto& word : words(prediction)) {
        int diagonal = costs[0]++;
        for (size_t j = 1; j < costs.size(); ++j) {
            int prev = costs[j];
            costs[j] = std::min({diagonal + (word != reference[j - 1]), prev + 1, costs[j - 1] + 1});
            diagonal = prev;
        }
    }
    return costs.back();
}

struct Count {
    int length, before, after;
};

}  // namespace

Value report(const Session& session, const vector<string>& before, const vector<string>& after) {
    if (before.size() != 20 || after.size() != 20)
        throw std::runtime_error("Expected two readings of all 20 test sentences.");
    vector<Count> counts;
    auto rows = Value::array();
    int total = 0, first = 0, last = 0, exact_first = 0, exact_last = 0;
    for (size_t i = 0; i < before.size(); ++i) {
        int line = static_cast<int>(4 * i + 3);
        auto& prompt = session.prompts[line];
        auto row = Value::object();
        row.set("number", number(line + 1));
        row.set("prompt", Value::string(prompt));
        row.set("before", Value::string(before[i]));
        row.set("after", Value::string(after[i]));
        rows.push_back(row);
        auto ref = words(prompt);
        Count c{static_cast<int>(ref.size()), errors(ref, before[i]), errors(ref, after[i])};
        counts.push_back(c);
        total += c.length;
        first += c.before;
        last += c.after;
        exact_first += c.before == 0;
        exact_last += c.after == 0;
    }
    // Draw pairs so both scores in each sample use the same sentences.
    std::mt19937 rng(42);
    std::uniform_int_distribution<size_t> pick(0, counts.size() - 1);
    vector<double> changes(5000);
    for (double& sample : changes) {
        int change = 0, length = 0;
        for (size_t i = 0; i < counts.size(); ++i) {
            auto c = counts[pick(rng)];
            length += c.length;
            change += c.before - c.after;
        }
        sample = 100.0 * change / length;
    }
    std::sort(changes.begin(), changes.end());
    auto interval = Value::array();
    for (double p : {0.025, 0.975}) {
        double at = p * (changes.size() - 1);
        auto i = size_t(at);
        interval.push_back(Value::number(std::lerp(changes[i], changes[i + 1], at - i)));
    }
    auto score = Value::object();
    score.set("words", number(total));
    score.set("before", number(first));
    score.set("after", number(last));
    score.set("exact_before", number(exact_first));
    score.set("exact_after", number(exact_last));
    score.set("improvement_points", Value::number(100.0 * (first - last) / total));
    score.set("interval", interval);
    auto result = Value::object();
    result.set("score", score);
    result.set("sentences", rows);
    return result;
}

int Session::next() const {
    for (int i = 0; i < 80; ++i)
        if (!fs::is_regular_file(numbered(folder, L"take", i + 1))) return i;
    return 80;
}

bool Session::finished() const { return fs::exists(folder / L"results.json"); }

Session open_session(const fs::path& folder, const std::string& mode) {
    Session session{folder, {}};
    std::istringstream input(sentences);
    for (string s; std::getline(input, s);) {
        if (s.ends_with('\r')) s.pop_back();
        if (!s.empty()) session.prompts.push_back(s);
    }
    if (session.prompts.size() != 80) throw std::runtime_error("Missing guided sentences.");
    auto expected = plan(session, mode);
    auto file = folder / L"plan.json";
    if (fs::exists(file)) {
        if (!matches(expected, read_json(file)))
            throw std::runtime_error("This session uses a different training plan. Start a new session.");
    } else {
        fs::create_directories(folder);
        if (!fs::is_empty(folder)) throw std::runtime_error("The new session folder is not empty.");
        write_json(file, expected);
    }
    return session;
}

Value train(const fs::path& weights, const fs::path& folder, const Progress& progress) {
    const auto results = folder / L"results.json";
    if (fs::exists(results)) {
        auto existing = read_json(results);
        if (!existing.has("score")) throw std::runtime_error("Cannot read the saved score.");
        return *existing.find("score");
    }
    auto data = read_json(folder / L"plan.json");
    if (!data.has("mode")) throw std::runtime_error("Missing speaking mode.");
    auto session = open_session(folder, string(data.find("mode")->as_string()));
    if (session.next() != 80) throw std::runtime_error("Record all the lines before fine-tuning.");
    at::set_num_threads(5);
    progress("loading", 0, 1);
    for (int i = 0; i < 80; ++i) read_clip(numbered(folder, L"take", i + 1), i);
    auto predict = [&](const Model& model, const char* phase) {
        c10::InferenceMode guard;
        vector<string> guesses;
        for (int i = 3; i < 80; i += 4) {
            progress(phase, i / 4, 20);
            guesses.push_back(model.read(read_clip(numbered(folder, L"take", i + 1), i)));
        }
        return guesses;
    };
    vector<string> before;
    {
        auto model = load_model(weights);
        auto labels = training_labels(model, session);
        before = predict(model, "before");
        fit(model, folder, labels, progress);
    }
    auto after = predict(load_model(weights, folder / L"personal.pt"), "after");
    auto result = report(session, before, after);
    write_json(results, result);
    return *result.find("score");
}

}  // namespace lips
