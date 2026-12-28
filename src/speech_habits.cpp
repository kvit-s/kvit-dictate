// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// The speech habits page — see speech_habits.h for what it measures and why.

#define KD_LOG_MODULE "speech_habits"

#include "speech_habits.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <sstream>
#include <utility>

#include "history.h"
#include "util/json.h"
#include "util/log.h"

namespace kd {
namespace {

// ─── bench/speech_habits.py's lists ─────────────────────────────────────────────────────────

constexpr std::string_view kFilled[] = {"um", "umm", "uh", "uhh", "er",
                                        "erm", "ah", "hmm", "mm", "mhm"};
// Words a sentence cannot end on. The script's comment: conservative, because "that.", "it.",
// "in.", "on." and "so." can all end a real sentence.
constexpr std::string_view kDangling[] = {
    "the", "a",  "an", "of",  "with", "and",   "or",      "but",   "if",   "for",    "from",
    "to",  "i",  "we", "my",  "your", "our",   "their",   "because", "which", "than", "whether"};
// "you know" is a filler only when it does not go on into a clause: "you know what I mean" and
// "you know the one" are not counted. The script checks these as prefixes of the next word, with
// no word boundary after them, so "you know there" is not counted either; kept as it is.
constexpr std::string_view kYouKnowGoesOn[] = {"what", "how", "that", "why", "where", "when",
                                               "who",  "if",  "the",  "it",  "about"};
// The script's literal patterns, each between word boundaries. "like," is not here: it is the
// one pattern with a different shape (count_like_comma).
constexpr std::string_view kDiscourseLiterals[] = {"you know", "i mean",    "kind of",   "sort of",
                                                   "basically", "actually", "literally"};
static_assert(std::size(kDiscourseLiterals) == kDiscourseKinds - 1);

// A week with fewer words than this has rates one session can swing by a whole point, so the
// chart leaves it out of the lines (the table still lists it).
constexpr uint64_t kMinWordsPerWeek = 500;
constexpr size_t kExamplesPerKind = 40;
// Words either side of an example's highlighted part.
constexpr size_t kContextWords = 6;

template <size_t N>
bool one_of(std::string_view w, const std::string_view (&list)[N]) {
    return std::find(std::begin(list), std::end(list), w) != std::end(list);
}

// ─── Character classes, as Python's re module has them for a str pattern ────────────────────

bool is_letter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_word_letter(char c) { return is_letter(c) || c == '\''; }  // [A-Za-z']
char lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lower(c);
    return out;
}

unsigned char byte_at(std::string_view s, size_t i) {
    return i < s.size() ? static_cast<unsigned char>(s[i]) : 0;
}

// Python's \s (and str.strip's idea of whitespace): ASCII whitespace, the four separator
// controls, and Unicode's spaces. The byte length of the one at `i`, or 0 when there is none.
size_t space_len(std::string_view s, size_t i) {
    if (i >= s.size()) return 0;
    const unsigned char c = byte_at(s, i);
    if (c == ' ' || (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F)) return 1;
    if (c < 0x80) return 0;
    const unsigned char c1 = byte_at(s, i + 1);
    const unsigned char c2 = byte_at(s, i + 2);
    if (c == 0xC2 && (c1 == 0x85 || c1 == 0xA0)) return 2;  // U+0085, U+00A0
    if (c == 0xE1 && c1 == 0x9A && c2 == 0x80) return 3;    // U+1680
    if (c == 0xE2 && c1 == 0x80 &&                          // U+2000-200A, 2028, 2029, 202F
        ((c2 >= 0x80 && c2 <= 0x8A) || c2 == 0xA8 || c2 == 0xA9 || c2 == 0xAF)) {
        return 3;
    }
    if (c == 0xE2 && c1 == 0x81 && c2 == 0x9F) return 3;  // U+205F
    if (c == 0xE3 && c1 == 0x80 && c2 == 0x80) return 3;  // U+3000
    return 0;
}

// Where `s` ends once trailing whitespace is stripped (Python's len(s.rstrip()), in bytes).
size_t content_end(std::string_view s) {
    size_t end = 0;
    size_t i = 0;
    while (i < s.size()) {
        if (const size_t n = space_len(s, i)) {
            i += n;
        } else {
            end = ++i;
        }
    }
    return end;
}

std::string_view strip(std::string_view s) {
    size_t b = 0;
    while (const size_t n = space_len(s, b)) b += n;
    s.remove_prefix(b);
    return s.substr(0, content_end(s));
}

// Python's \w, near enough for a word boundary: ASCII letters, digits and underscore, and the
// letters of the two-byte UTF-8 range (Latin with accents, Greek, Cyrillic). Anything else
// outside ASCII counts as not a word, which only matters when it touches an English pattern
// with no space between them.
bool word_code_point(uint32_t cp) {
    if (cp < 0x80) {
        const char c = static_cast<char>(cp);
        return is_letter(c) || is_digit(c) || c == '_';
    }
    if (cp == 0xAA || cp == 0xB5 || cp == 0xBA) return true;
    return cp >= 0xC0 && cp <= 0x52F && cp != 0xD7 && cp != 0xF7;
}

bool word_at(std::string_view s, size_t i) {
    if (i >= s.size()) return false;
    const unsigned char c = byte_at(s, i);
    if (c < 0x80) return word_code_point(c);
    if ((c & 0xE0) == 0xC0 && (byte_at(s, i + 1) & 0xC0) == 0x80) {
        return word_code_point(((c & 0x1Fu) << 6) | (byte_at(s, i + 1) & 0x3Fu));
    }
    return false;
}

bool word_before(std::string_view s, size_t i) {
    if (i == 0) return false;
    const unsigned char c = byte_at(s, i - 1);
    if (c < 0x80) return word_code_point(c);
    if (i >= 2 && (c & 0xC0) == 0x80 && (byte_at(s, i - 2) & 0xE0) == 0xC0) {
        return word_at(s, i - 2);
    }
    return false;
}

// ─── The script's measures ──────────────────────────────────────────────────────────────────

// WORD = [A-Za-z][A-Za-z']*|\d+, lower-cased.
struct Token {
    size_t begin = 0;
    size_t end = 0;
    std::string word;
    bool digits = false;
};

std::vector<Token> tokenize(std::string_view text) {
    std::vector<Token> out;
    size_t i = 0;
    while (i < text.size()) {
        size_t j = i;
        if (is_letter(text[i])) {
            while (j < text.size() && is_word_letter(text[j])) ++j;
        } else if (is_digit(text[i])) {
            while (j < text.size() && is_digit(text[j])) ++j;
        } else {
            ++i;
            continue;
        }
        out.push_back(Token{i, j, lower(text.substr(i, j - i)), is_digit(text[i])});
        i = j;
    }
    return out;
}

// re.findall(r"\b<literal>\b", low): left to right, not overlapping. `goes_on` is the "you know"
// lookahead.
uint64_t count_bounded(std::string_view low, std::string_view literal, bool you_know = false) {
    uint64_t n = 0;
    size_t from = 0;
    for (;;) {
        const size_t at = low.find(literal, from);
        if (at == std::string_view::npos) return n;
        const size_t end = at + literal.size();
        bool counted = !word_before(low, at) && !word_at(low, end);
        if (counted && you_know) {
            for (const std::string_view next : kYouKnowGoesOn) {
                if (low.size() > end + next.size() && low[end] == ' ' &&
                    low.substr(end + 1, next.size()) == next) {
                    counted = false;
                    break;
                }
            }
        }
        if (counted) {
            ++n;
            from = end;
        } else {
            from = at + 1;
        }
    }
}

// re.findall(r"(?:,\s*like\b|\blike,)", low).
uint64_t count_like_comma(std::string_view low) {
    uint64_t n = 0;
    size_t i = 0;
    while (i < low.size()) {
        if (low[i] == ',') {
            size_t j = i + 1;
            while (const size_t s = space_len(low, j)) j += s;
            if (low.substr(j, 4) == "like" && !word_at(low, j + 4)) {
                ++n;
                i = j + 4;
                continue;
            }
        } else if (low.substr(i, 5) == "like," && !word_before(low, i)) {
            ++n;
            i += 5;
            continue;
        }
        ++i;
    }
    return n;
}

bool is_sentence_mark(char c) { return c == '.' || c == '?' || c == '!'; }

std::string with_commas(uint64_t n) {
    std::string digits = std::to_string(n);
    std::string out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return out;
}

std::string fixed(double v, int decimals) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    return buf;
}

double per100(uint64_t n, uint64_t words) {
    return words == 0 ? 0.0 : 100.0 * static_cast<double>(n) / static_cast<double>(words);
}

// ─── Dates ──────────────────────────────────────────────────────────────────────────────────

constexpr const char* kMonthsShort[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

// Days since 1970-01-01 of the date "YYYY-MM-DD..." begins with.
bool day_number(std::string_view wall, int64_t& out) {
    if (wall.size() < 10 || wall[4] != '-' || wall[7] != '-') return false;
    int y = 0;
    unsigned m = 0;
    unsigned d = 0;
    if (std::sscanf(std::string(wall.substr(0, 10)).c_str(), "%4d-%2u-%2u", &y, &m, &d) != 3) {
        return false;
    }
    const std::chrono::year_month_day ymd{std::chrono::year{y}, std::chrono::month{m},
                                          std::chrono::day{d}};
    if (!ymd.ok()) return false;
    out = std::chrono::sys_days{ymd}.time_since_epoch().count();
    return true;
}

std::chrono::year_month_day ymd_of(int64_t day) {
    return std::chrono::year_month_day{std::chrono::sys_days{std::chrono::days{day}}};
}

// The Monday that begins the ISO week holding `day`. 1970-01-01 was a Thursday.
int64_t monday_of(int64_t day) { return day - (((day + 3) % 7) + 7) % 7; }

// "7 Dec", or "7 Dec 2026" with the year.
std::string day_label(int64_t day, bool with_year) {
    const auto ymd = ymd_of(day);
    std::string s = std::to_string(static_cast<unsigned>(ymd.day())) + " " +
                    kMonthsShort[static_cast<unsigned>(ymd.month()) - 1];
    if (with_year) s += " " + std::to_string(static_cast<int>(ymd.year()));
    return s;
}

// "2026-W50", the label bench/speech_habits.py --by week prints.
std::string iso_week_label(int64_t monday) {
    const int64_t thursday = monday + 3;
    const std::chrono::year y = ymd_of(thursday).year();
    const int64_t jan1 =
        std::chrono::sys_days{y / std::chrono::January / 1}.time_since_epoch().count();
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d-W%02d", static_cast<int>(y),
                  static_cast<int>((thursday - jan1) / 7 + 1));
    return buf;
}

std::string minutes_seconds(int64_t ms) {
    const int64_t s = std::max<int64_t>(0, ms) / 1000;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%lld:%02lld", static_cast<long long>(s / 60),
                  static_cast<long long>(s % 60));
    return buf;
}

// The integer after `key` (`"utt":`) in a line the corpus wrote, without parsing the line. Only
// used to decide a line can be skipped; a line it cannot read is parsed in full. A string value
// in compact JSON cannot contain the key's pattern, because its quotes are escaped.
bool int_after(std::string_view line, std::string_view key, int64_t& out) {
    size_t p = line.find(key);
    if (p == std::string_view::npos) return false;
    p += key.size();
    const bool negative = p < line.size() && line[p] == '-';
    if (negative) ++p;
    if (p >= line.size() || !is_digit(line[p])) return false;
    int64_t v = 0;
    for (; p < line.size() && is_digit(line[p]); ++p) {
        if (v > 1'000'000'000'000) return false;
        v = v * 10 + (line[p] - '0');
    }
    out = negative ? -v : v;
    return true;
}

// ─── The page ───────────────────────────────────────────────────────────────────────────────

// What this page adds to corpus_page_style(). The two series colours are the first two slots of
// the data-viz reference palette, checked for colour-blind separation on both page backgrounds;
// on the light page the orange is below 3:1, which is why the lines also carry end labels and
// the weeks are offered as a table.
constexpr const char* kStyle = R"(
:root { --s1:#257de0; --s2:#f47230; --grid:#eaeef2; --axisline:#d0d7de; --mark:#fff1a8; }
@media (prefers-color-scheme: dark) {
  :root { --s1:#338ced; --s2:#e76624; --grid:#21262d; --axisline:#3d444d;
          --mark:rgba(187,128,9,0.45); } }
header { position:static; }
.lead { margin:18px 0 6px; }
.note { color:var(--muted); font-size:13px; margin:6px 0 0; }
table { border-collapse:collapse; width:100%; font-size:14px; }
th, td { padding:5px 10px; border-bottom:1px solid var(--line); text-align:right;
         font-variant-numeric:tabular-nums; vertical-align:baseline; }
th:first-child, td:first-child { text-align:left; padding-left:0; }
thead th { font-weight:600; color:var(--muted); font-size:12.5px; }
thead th small { display:block; font-weight:400; }
td small { display:block; color:var(--muted); font-size:12px; }
td .n { color:var(--muted); font-size:12px; margin-left:6px; }
.legend { display:flex; gap:20px; font-size:12.5px; color:var(--muted); margin:4px 0 0; }
.key { display:inline-block; width:16px; border-top:2px solid; border-radius:1px;
       vertical-align:middle; margin-right:6px; }
.key.s1 { border-color:var(--s1); }
.key.s2 { border-color:var(--s2); }
.chart { position:relative; margin:4px 0 0; }
.chart svg { display:block; width:100%; height:auto; overflow:visible; }
.chart svg:focus { outline:none; }
.chart svg:focus-visible { outline:2px solid var(--accent); outline-offset:4px; border-radius:4px; }
.chart text { font:11px "Segoe UI", system-ui, sans-serif; fill:var(--muted);
              font-variant-numeric:tabular-nums; }
.chart text.end { fill:var(--fg); font-size:12px; }
.chart .grid { stroke:var(--grid); stroke-width:1; vector-effect:non-scaling-stroke; }
.chart .axis { stroke:var(--axisline); stroke-width:1; vector-effect:non-scaling-stroke; }
.chart .line { fill:none; stroke-width:2; stroke-linejoin:round; stroke-linecap:round;
               vector-effect:non-scaling-stroke; }
.chart .line.s1 { stroke:var(--s1); }
.chart .line.s2 { stroke:var(--s2); }
.chart .dot.s1 { fill:var(--s1); }
.chart .dot.s2 { fill:var(--s2); }
.chart .ring { fill:var(--bg); }
.chart .cross { stroke:var(--muted); stroke-width:1; vector-effect:non-scaling-stroke;
                visibility:hidden; }
.tip { position:absolute; top:8px; pointer-events:none; background:var(--bg);
       border:1px solid var(--line); border-radius:6px; padding:6px 10px; font-size:12.5px;
       box-shadow:0 2px 8px rgba(0,0,0,0.12); white-space:nowrap; }
.tip .th, .tip .tf { color:var(--muted); }
.tip b { font-variant-numeric:tabular-nums; margin-right:4px; }
details { margin:8px 0 0; font-size:13px; }
summary { color:var(--accent); cursor:pointer; }
details table { font-size:13px; margin-top:6px; }
tr.thin td { color:var(--muted); }
ol.top { list-style:none; padding:0; margin:0; display:grid; gap:0 20px;
         grid-template-columns:repeat(auto-fill, minmax(150px, 1fr)); }
ol.top li { display:flex; justify-content:space-between; border-bottom:1px solid var(--line);
            padding:4px 0; }
ol.top .c { color:var(--muted); font-variant-numeric:tabular-nums; }
.kind { color:var(--muted); font-size:13px; margin:-4px 0 10px; }
mark { background:var(--mark); color:inherit; border-radius:3px; padding:0 2px; }
)";

constexpr const char* kScript = R"(
let player = null, playing = null;
function stop() {
  if (player) { player.pause(); player = null; }
  if (playing) { playing.textContent = 'Play'; playing = null; }
}
document.addEventListener('click', e => {
  const b = e.target.closest('button.play');
  if (!b) return;
  if (playing === b) { stop(); return; }
  stop();
  const a = b.closest('article');
  const at = parseFloat(a.dataset.at) || 0;
  const p = new Audio(encodeURIComponent(a.dataset.dir) + '/audio.wav#t=' + at);
  player = p;
  playing = b;
  b.textContent = 'Stop';
  const fail = () => { if (player !== p) return; stop(); b.textContent = 'No audio'; };
  // The #t= fragment starts it in the right place where the browser honours it; this covers
  // the case where it does not.
  p.addEventListener('loadedmetadata', () => {
    if (Math.abs(p.currentTime - at) > 0.5) p.currentTime = at;
  });
  p.addEventListener('ended', () => { if (player === p) stop(); });
  p.addEventListener('error', fail);
  p.play().catch(fail);
});

(function () {
  const box = document.getElementById('chart');
  if (!box || typeof kWeeks === 'undefined' || !kWeeks.length) return;
  const svg = box.querySelector('svg');
  const tip = box.querySelector('.tip');
  const cross = svg.querySelector('.cross');
  const width = svg.viewBox.baseVal.width;
  let cur = -1;
  function line(cls, value, name) {
    const row = document.createElement('div');
    const key = document.createElement('span');
    key.className = 'key ' + cls;
    const b = document.createElement('b');
    b.textContent = value.toFixed(2);
    row.append(key, b, document.createTextNode(name));
    tip.appendChild(row);
  }
  function show(i) {
    cur = i;
    const w = kWeeks[i];
    cross.setAttribute('x1', w.x);
    cross.setAttribute('x2', w.x);
    cross.style.visibility = 'visible';
    tip.replaceChildren();
    const head = document.createElement('div');
    head.className = 'th';
    head.textContent = 'Week of ' + w.d;
    tip.appendChild(head);
    if (w.ok) {
      line('s1', w.r, 'repeated words');
      line('s2', w.b, 'broken sentences');
    }
    const foot = document.createElement('div');
    foot.className = 'tf';
    const words = w.n.toLocaleString('en-GB');
    foot.textContent = w.ok ? 'per 100 of ' + words + ' words' : words + ' words: too few to plot';
    tip.appendChild(foot);
    tip.hidden = false;
    const r = svg.getBoundingClientRect(), br = box.getBoundingClientRect();
    const x = r.left - br.left + w.x * r.width / width;
    const left = x + 14 + tip.offsetWidth > br.width ? x - 14 - tip.offsetWidth : x + 14;
    tip.style.left = Math.max(0, left) + 'px';
  }
  function hide() { cur = -1; tip.hidden = true; cross.style.visibility = 'hidden'; }
  svg.addEventListener('pointermove', e => {
    const r = svg.getBoundingClientRect();
    const x = (e.clientX - r.left) * width / r.width;
    let best = 0;
    kWeeks.forEach((w, i) => { if (Math.abs(w.x - x) < Math.abs(kWeeks[best].x - x)) best = i; });
    show(best);
  });
  svg.addEventListener('pointerleave', hide);
  svg.addEventListener('focus', () => show(cur >= 0 ? cur : kWeeks.length - 1));
  svg.addEventListener('blur', hide);
  svg.addEventListener('keydown', e => {
    if (e.key === 'ArrowLeft' && cur > 0) { show(cur - 1); e.preventDefault(); }
    if (e.key === 'ArrowRight' && cur < kWeeks.length - 1) { show(cur + 1); e.preventDefault(); }
  });
})();
)";

struct Example {
    const SpeechSession* session = nullptr;
    HabitSpan span;
};

struct Week {
    int64_t monday = 0;
    HabitCounts counts;
};

// The example's text: about kContextWords words either side of the highlighted part, the part
// itself in <mark>, all of it escaped.
std::string example_html(std::string_view text, const HabitSpan& span) {
    const std::vector<Token> tokens = tokenize(text);
    size_t first = 0;
    while (first < tokens.size() && tokens[first].end <= span.begin) ++first;
    size_t last = first;
    while (last + 1 < tokens.size() && tokens[last + 1].begin < span.end) ++last;

    size_t from = span.begin;
    size_t to = span.end;
    if (!tokens.empty()) {
        from = std::min(from, tokens[first >= kContextWords ? first - kContextWords : 0].begin);
        to = std::max(to, tokens[std::min(tokens.size() - 1, last + kContextWords)].end);
    }
    // Carry the punctuation that follows the last word, up to the next space or word.
    while (to < text.size() && space_len(text, to) == 0 && !is_letter(text[to]) &&
           !is_digit(text[to])) {
        ++to;
    }
    auto flat = [](std::string_view s) {
        std::string out(s);
        std::replace(out.begin(), out.end(), '\n', ' ');
        std::replace(out.begin(), out.end(), '\r', ' ');
        return html_escape(out);
    };
    std::string out;
    if (from > 0) out += "&hellip;";
    out += flat(text.substr(from, span.begin - from));
    out += "<mark>" + flat(text.substr(span.begin, span.end - span.begin)) + "</mark>";
    out += flat(text.substr(span.end, to - span.end));
    if (to < content_end(text)) out += "&hellip;";
    return out;
}

int64_t play_from(const SpeechSession& s, size_t offset) {
    const auto it = std::upper_bound(
        s.utterances.begin(), s.utterances.end(), offset,
        [](size_t off, const SpeechSession::Utterance& u) { return off < u.begin; });
    return it == s.utterances.begin() ? 0 : std::prev(it)->play_from_ms;
}

void rate_cell(std::ostringstream& o, uint64_t n, uint64_t words) {
    if (words == 0) {
        o << "<td>&ndash;</td>";
        return;
    }
    o << "<td>" << fixed(per100(n, words), 2) << "<span class=\"n\">" << with_commas(n)
      << "</span></td>";
}

// The date ranges are HTML, made from this file's own labels.
void render_summary(std::ostringstream& o, const HabitCounts& recent, const HabitCounts& before,
                    const HabitCounts& all, const std::string& recent_dates,
                    const std::string& before_dates) {
    const HabitCounts* cols[] = {&recent, &before, &all};
    o << "<table class=\"summary\"><thead><tr><th>Per 100 words</th><th>Last 7 days<small>"
      << recent_dates << "</small></th><th>The 4 weeks before<small>"
      << before_dates << "</small></th><th>All time<small>&nbsp;</small></th></tr>"
      << "</thead><tbody>\n";
    struct Row {
        const char* name;
        const char* what;
        uint64_t (*pick)(const HabitCounts&);
    };
    const Row rows[] = {
        {"Repeated words", "the same word twice or more in a row: &ldquo;I I&rdquo;",
         [](const HabitCounts& c) { return c.repeats; }},
        {"Repeated phrases", "two words said twice: &ldquo;I don&#39;t I don&#39;t&rdquo;",
         [](const HabitCounts& c) { return c.phrase_repeats; }},
        {"Broken sentences",
         "a sentence that stops on a word like &ldquo;the&rdquo; or &ldquo;to&rdquo;: a pause "
         "in mid-phrase, or a sentence given up",
         [](const HabitCounts& c) { return c.broken; }},
        {"Hedges", "&ldquo;I think&rdquo;, &ldquo;maybe&rdquo;, &ldquo;probably&rdquo;, "
                   "&ldquo;I don&#39;t know&rdquo;",
         [](const HabitCounts& c) { return c.hedge_total(); }},
        {"Filler phrases", "&ldquo;kind of&rdquo;, &ldquo;actually&rdquo;, &ldquo;I mean&rdquo;, "
                           "&ldquo;like&rdquo; between commas",
         [](const HabitCounts& c) { return c.discourse_total(); }},
        {"Um and uh", "mostly not written down by the speech model, so far too low",
         [](const HabitCounts& c) { return c.filled; }},
    };
    for (const Row& r : rows) {
        o << "<tr><td>" << r.name << "<small>" << r.what << "</small></td>";
        for (const HabitCounts* c : cols) rate_cell(o, r.pick(*c), c->words);
        o << "</tr>\n";
    }
    o << "<tr><td>Words</td>";
    for (const HabitCounts* c : cols) o << "<td>" << with_commas(c->words) << "</td>";
    o << "</tr>\n<tr><td>Sessions</td>";
    for (const HabitCounts* c : cols) o << "<td>" << with_commas(c->sessions) << "</td>";
    o << "</tr>\n</tbody></table>\n";
}

// "maybe 0.33 · I think 0.32 · …", most frequent first, leaving out the kinds too rare to show
// as anything but 0.00.
template <size_t N>
std::string breakdown(const std::array<uint64_t, N>& counts,
                      const std::array<const char*, N>& names, uint64_t words) {
    std::vector<size_t> order;
    for (size_t i = 0; i < N; ++i) {
        if (per100(counts[i], words) >= 0.005) order.push_back(i);
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return counts[a] > counts[b]; });
    std::string out;
    for (const size_t i : order) {
        if (!out.empty()) out += " &middot; ";
        out += "&ldquo;" + html_escape(names[i]) + "&rdquo; " + fixed(per100(counts[i], words), 2);
    }
    return out;
}

// A line chart of two weekly rates on one axis, as inline SVG.
void render_chart(std::ostringstream& o, const std::vector<Week>& weeks) {
    constexpr double kWidth = 860;
    constexpr double kHeight = 250;
    constexpr double kLeft = 36;
    constexpr double kRight = 150;  // room for the end labels
    constexpr double kTop = 22;
    constexpr double kBottom = 28;
    const double plot_w = kWidth - kLeft - kRight;
    const double plot_h = kHeight - kTop - kBottom;

    const int64_t first = weeks.front().monday;
    const int64_t span_weeks = (weeks.back().monday - first) / 7;
    auto x_of = [&](int64_t monday) {
        if (span_weeks == 0) return kLeft + plot_w / 2;
        return kLeft + plot_w * static_cast<double>((monday - first) / 7) /
                           static_cast<double>(span_weeks);
    };
    auto solid = [](const Week& w) { return w.counts.words >= kMinWordsPerWeek; };
    auto rate = [](const Week& w, int series) {
        return per100(series == 0 ? w.counts.repeats : w.counts.broken, w.counts.words);
    };

    double top_value = 0;
    for (const Week& w : weeks) {
        if (solid(w)) top_value = std::max({top_value, rate(w, 0), rate(w, 1)});
    }
    // A step that gives three to six gridlines.
    double step = 0.1;
    for (const double s : {0.1, 0.2, 0.25, 0.5, 1.0, 2.0, 2.5, 5.0, 10.0, 20.0, 25.0, 50.0}) {
        step = s;
        if (top_value / s <= 5) break;
    }
    const double y_max = std::max(step, std::ceil(top_value / step) * step);
    const int decimals = step >= 1 ? 0 : (std::fmod(step * 10, 1.0) == 0 ? 1 : 2);
    auto y_of = [&](double v) { return kTop + plot_h * (1 - v / y_max); };

    o << "<div class=\"legend\"><span><span class=\"key s1\"></span>Repeated words</span>"
      << "<span><span class=\"key s2\"></span>Broken sentences</span></div>\n"
      << "<div class=\"chart\" id=\"chart\"><svg viewBox=\"0 0 " << kWidth << " " << kHeight
      << "\" tabindex=\"0\" role=\"img\" aria-label=\"Repeated words and broken sentences per 100 "
         "words, by week. The same numbers are in the table below.\">\n";
    o << "<text x=\"0\" y=\"10\">per 100 words</text>\n";
    for (int k = 0; k * step <= y_max + step / 2; ++k) {
        const double v = k * step;
        const double y = y_of(v);
        o << "<line class=\"" << (k == 0 ? "axis" : "grid") << "\" x1=\"" << fixed(kLeft, 1)
          << "\" x2=\"" << fixed(kLeft + plot_w, 1) << "\" y1=\"" << fixed(y, 1) << "\" y2=\""
          << fixed(y, 1) << "\"/><text x=\"" << fixed(kLeft - 8, 1) << "\" y=\""
          << fixed(y + 4, 1) << "\" text-anchor=\"end\">" << fixed(v, decimals) << "</text>\n";
    }
    // Week labels: as many as fit, counted back from the latest so the latest is always named.
    const double px_per_week = span_weeks == 0 ? plot_w : plot_w / static_cast<double>(span_weeks);
    const int64_t every = std::max<int64_t>(1, static_cast<int64_t>(std::ceil(56 / px_per_week)));
    for (int64_t m = weeks.back().monday; m >= first; m -= 7 * every) {
        o << "<text x=\"" << fixed(x_of(m), 1) << "\" y=\"" << fixed(kHeight - 8, 1)
          << "\" text-anchor=\"middle\">" << day_label(m, false) << "</text>\n";
    }

    o << "<line class=\"cross\" x1=\"0\" x2=\"0\" y1=\"" << fixed(kTop, 1) << "\" y2=\""
      << fixed(kTop + plot_h, 1) << "\"/>\n";
    const bool dots = px_per_week >= 12;
    double end_y[2] = {-1, -1};
    double end_v[2] = {0, 0};
    for (int series = 0; series < 2; ++series) {
        const char* cls = series == 0 ? "s1" : "s2";
        // The line breaks where a week is missing or too thin, rather than drawing across it.
        std::string d;
        int64_t prev = INT64_MIN;
        for (const Week& w : weeks) {
            if (!solid(w)) continue;
            d += (prev == w.monday - 7 ? " L" : " M") + fixed(x_of(w.monday), 1) + " " +
                 fixed(y_of(rate(w, series)), 1);
            prev = w.monday;
            end_y[series] = y_of(rate(w, series));
            end_v[series] = rate(w, series);
        }
        if (!d.empty()) o << "<path class=\"line " << cls << "\" d=\"" << d.substr(1) << "\"/>\n";
        for (const Week& w : weeks) {
            if (!solid(w)) continue;
            const bool alone = std::none_of(weeks.begin(), weeks.end(), [&](const Week& o2) {
                return solid(o2) && (o2.monday == w.monday - 7 || o2.monday == w.monday + 7);
            });
            if (!dots && !alone) continue;
            const std::string cx = fixed(x_of(w.monday), 1);
            const std::string cy = fixed(y_of(rate(w, series)), 1);
            o << "<circle class=\"ring\" cx=\"" << cx << "\" cy=\"" << cy << "\" r=\"6\"/>"
              << "<circle class=\"dot " << cls << "\" cx=\"" << cx << "\" cy=\"" << cy
              << "\" r=\"4\"/>\n";
        }
    }
    // End labels name each line at its latest value, unless the two would collide; the legend
    // and the tooltip carry the names then.
    if (end_y[0] >= 0 && end_y[1] >= 0 && std::abs(end_y[0] - end_y[1]) >= 16) {
        const char* names[] = {"repeated words", "broken sentences"};
        for (int series = 0; series < 2; ++series) {
            o << "<text class=\"end\" x=\"" << fixed(kLeft + plot_w + 12, 1) << "\" y=\""
              << fixed(end_y[series] + 4, 1) << "\"><tspan font-weight=\"600\">"
              << fixed(end_v[series], 2) << "</tspan> " << names[series] << "</text>\n";
        }
    }
    o << "</svg><div class=\"tip\" hidden></div></div>\n";

    o << "<script>const kWeeks = [";
    for (size_t i = 0; i < weeks.size(); ++i) {
        const Week& w = weeks[i];
        o << (i ? ",\n" : "\n") << "{\"x\":" << fixed(x_of(w.monday), 1) << ",\"d\":\""
          << day_label(w.monday, true) << "\",\"n\":" << w.counts.words
          << ",\"ok\":" << (solid(w) ? "true" : "false") << ",\"r\":" << fixed(rate(w, 0), 4)
          << ",\"b\":" << fixed(rate(w, 1), 4) << "}";
    }
    o << "];</script>\n";

    o << "<p class=\"note\">Weeks with fewer than " << kMinWordsPerWeek
      << " words are left out of the lines; one short session can move their rates by a whole "
         "point.</p>\n"
      << "<details><summary>Show the weeks as a table</summary><table><thead><tr><th>Week of</th>"
      << "<th>ISO week</th><th>Sessions</th><th>Words</th><th>Repeated words</th>"
      << "<th>Repeated phrases</th><th>Broken sentences</th><th>Hedges</th>"
      << "<th>Filler phrases</th><th>Um and uh</th></tr></thead><tbody>\n";
    for (auto it = weeks.rbegin(); it != weeks.rend(); ++it) {
        const HabitCounts& c = it->counts;
        o << "<tr" << (solid(*it) ? "" : " class=\"thin\"") << "><td>"
          << day_label(it->monday, true) << "</td><td>" << iso_week_label(it->monday) << "</td><td>"
          << with_commas(c.sessions) << "</td><td>" << with_commas(c.words) << "</td>";
        for (const uint64_t n : {c.repeats, c.phrase_repeats, c.broken, c.hedge_total(),
                                 c.discourse_total(), c.filled}) {
            o << "<td>" << fixed(per100(n, c.words), 2) << "</td>";
        }
        o << "</tr>\n";
    }
    o << "</tbody></table></details>\n";
}

}  // namespace

// ─── HabitCounts ────────────────────────────────────────────────────────────────────────────

void HabitCounts::add(const HabitCounts& o) {
    sessions += o.sessions;
    words += o.words;
    filled += o.filled;
    repeats += o.repeats;
    phrase_repeats += o.phrase_repeats;
    sentences += o.sentences;
    broken += o.broken;
    for (size_t i = 0; i < kDiscourseKinds; ++i) discourse[i] += o.discourse[i];
    for (size_t i = 0; i < kHedgeKinds; ++i) hedges[i] += o.hedges[i];
}

uint64_t HabitCounts::discourse_total() const {
    uint64_t n = 0;
    for (const uint64_t v : discourse) n += v;
    return n;
}

uint64_t HabitCounts::hedge_total() const {
    uint64_t n = 0;
    for (const uint64_t v : hedges) n += v;
    return n;
}

// ─── count_speech_habits: bench/speech_habits.py's count_text ───────────────────────────────

TextHabits count_speech_habits(std::string_view text) {
    TextHabits out;
    HabitCounts& c = out.counts;
    const std::vector<Token> words = tokenize(text);
    c.words = words.size();
    for (const Token& w : words) {
        if (one_of(w.word, kFilled)) ++c.filled;
    }

    std::vector<HabitSpan> repeats;
    size_t last_repeat = 0;
    for (size_t i = 1; i < words.size(); ++i) {
        if (words[i].word != words[i - 1].word || words[i].digits ||
            one_of(words[i].word, kFilled)) {
            continue;
        }
        ++c.repeats;
        ++out.repeated_words[words[i].word];
        if (!repeats.empty() && last_repeat == i - 1) {
            repeats.back().end = words[i].end;
        } else {
            repeats.push_back({HabitKind::RepeatedWord, words[i - 1].begin, words[i].end});
        }
        last_repeat = i;
    }

    std::vector<HabitSpan> phrases;
    size_t last_phrase = 0;
    for (size_t i = 3; i < words.size(); ++i) {
        if (words[i - 1].word != words[i - 3].word || words[i].word != words[i - 2].word ||
            words[i].word == words[i - 1].word) {
            continue;
        }
        ++c.phrase_repeats;
        if (!phrases.empty() && last_phrase >= i - 3) {
            phrases.back().end = words[i].end;
        } else {
            phrases.push_back({HabitKind::RepeatedPhrase, words[i - 3].begin, words[i].end});
        }
        last_phrase = i;
    }

    // SENTENCE_END = ([A-Za-z']+)\s*[.?!]+(?=\s|$), scanned as re.finditer does. Once a run of
    // [A-Za-z'] fails to match from its start it fails from every later start inside it too,
    // so each run is tried once.
    std::vector<HabitSpan> broken;
    const size_t text_end = content_end(text);
    size_t i = 0;
    while (i < text.size()) {
        if (!is_word_letter(text[i])) {
            ++i;
            continue;
        }
        const size_t word_begin = i;
        size_t word_end = i;
        while (word_end < text.size() && is_word_letter(text[word_end])) ++word_end;
        size_t marks = word_end;
        while (const size_t s = space_len(text, marks)) marks += s;
        size_t end = marks;
        while (end < text.size() && is_sentence_mark(text[end])) ++end;
        if (end > marks && (end == text.size() || space_len(text, end) > 0)) {
            ++c.sentences;
            // The end of the whole text is left out: the last sentence of a session is closed
            // by stopping, not by a pause.
            if (one_of(lower(text.substr(word_begin, word_end - word_begin)), kDangling) &&
                end < text_end) {
                ++c.broken;
                broken.push_back({HabitKind::BrokenSentence, word_begin, end});
            }
            i = end;
        } else {
            i = word_end;
        }
    }

    const std::string low = lower(text);
    for (size_t k = 0; k + 1 < kDiscourseKinds; ++k) {
        c.discourse[k] = count_bounded(low, kDiscourseLiterals[k], k == 0);
    }
    c.discourse[kDiscourseKinds - 1] = count_like_comma(low);
    c.hedges[0] = count_bounded(low, "i think");
    c.hedges[1] = count_bounded(low, "i guess");
    c.hedges[2] = count_bounded(low, "maybe");
    c.hedges[3] = count_bounded(low, "probably");
    c.hedges[4] = count_bounded(low, "i don't know") + count_bounded(low, "i do not know");
    c.hedges[5] = count_bounded(low, "i'm not sure") + count_bounded(low, "im not sure");

    out.spans = std::move(repeats);
    out.spans.insert(out.spans.end(), phrases.begin(), phrases.end());
    out.spans.insert(out.spans.end(), broken.begin(), broken.end());
    std::stable_sort(out.spans.begin(), out.spans.end(),
                     [](const HabitSpan& a, const HabitSpan& b) { return a.begin < b.begin; });
    return out;
}

// ─── Sessions ───────────────────────────────────────────────────────────────────────────────

int64_t utterance_play_from_ms(int64_t first_event_pos_ms) {
    return std::max<int64_t>(0, first_event_pos_ms - 1500);
}

SpeechSession parse_speech_session(std::string session, std::string_view events) {
    SpeechSession s;
    s.session = std::move(session);

    struct Utt {
        std::string text;
        bool has_final = false;
        bool has_partial = false;
        int64_t first_partial_ms = 0;
        int64_t first_final_ms = 0;
    };
    std::map<int64_t, Utt> utts;  // ordered by utterance number, as the script sorts them

    size_t pos = 0;
    while (pos < events.size()) {
        size_t nl = events.find('\n', pos);
        if (nl == std::string_view::npos) nl = events.size();
        std::string_view line = events.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        // Partials are most of every file, and only the first of each utterance is needed.
        if (line.find("\"t\":\"partial\"") != std::string_view::npos) {
            int64_t u = 0;
            if (int_after(line, "\"utt\":", u)) {
                const auto it = utts.find(u);
                if (it != utts.end() && it->second.has_partial) continue;
            }
        }

        json::Value v;
        json::Error err;
        json::Options opts;
        opts.max_bytes = line.size();
        if (!json::parse_object(line, v, err, opts)) continue;
        const json::Value* type = v.find("t");
        const std::string_view t = type != nullptr ? type->as_string() : "";
        if (t == "start") {
            // Nothing was heard in a lip reading session: its words are the model's guesses, and it
            // cannot see an "um".
            if (const json::Value* in = v.find("input"); in != nullptr && in->as_string() == "lips") return s;
            if (const json::Value* w = v.find("wall")) s.started = std::string(w->as_string());
        } else if (t == "partial" || t == "final") {
            const json::Value* u = v.find("utt");
            Utt& utt = utts[u != nullptr ? u->as_int(0) : 0];
            const json::Value* at = v.find("audio_pos_ms");
            const int64_t at_ms = at != nullptr ? at->as_int(0) : 0;
            if (t == "partial") {
                if (!utt.has_partial) utt.first_partial_ms = at_ms;
                utt.has_partial = true;
            } else {
                if (!utt.has_final) utt.first_final_ms = at_ms;
                utt.has_final = true;
                const json::Value* tx = v.find("text");
                utt.text = std::string(tx != nullptr ? tx->as_string() : "");
            }
        }
    }

    // " ".join(text.strip() for each utterance's last final), empty ones included.
    for (const auto& [number, utt] : utts) {
        if (!utt.has_final) continue;
        if (!s.utterances.empty()) s.text += ' ';
        s.utterances.push_back({s.text.size(), utterance_play_from_ms(utt.has_partial
                                                                           ? utt.first_partial_ms
                                                                           : utt.first_final_ms)});
        s.text += strip(utt.text);
    }
    if (s.started.empty()) s.started = started_from_folder(s.session);
    return s;
}

std::vector<SpeechSession> read_speech_sessions(const std::filesystem::path& root) {
    std::vector<SpeechSession> out;
    for_each_session_events(root, [&out](std::string session, std::string_view events) {
        SpeechSession s = parse_speech_session(std::move(session), events);
        if (!s.utterances.empty()) out.push_back(std::move(s));
    });
    std::sort(out.begin(), out.end(), [](const SpeechSession& a, const SpeechSession& b) {
        return a.session > b.session;
    });
    return out;
}

// ─── The page ───────────────────────────────────────────────────────────────────────────────

std::string render_speech_habits_html(const std::vector<SpeechSession>& sessions,
                                      std::string_view generated) {
    // Newest first, whatever order they came in: the examples are the most recent ones.
    std::vector<const SpeechSession*> order;
    order.reserve(sessions.size());
    for (const SpeechSession& s : sessions) order.push_back(&s);
    std::stable_sort(order.begin(), order.end(),
                     [](const SpeechSession* a, const SpeechSession* b) {
                         return a->started != b->started ? a->started > b->started
                                                         : a->session > b->session;
                     });

    int64_t today = 0;
    const bool dated = day_number(generated, today);
    HabitCounts recent;
    HabitCounts before;
    HabitCounts all;
    std::map<int64_t, HabitCounts> by_week;
    std::map<std::string, uint64_t> repeated;
    std::vector<Example> examples[3];
    std::string newest;
    std::string oldest;

    for (const SpeechSession* s : order) {
        TextHabits h = count_speech_habits(s->text);
        if (h.counts.words == 0) continue;
        h.counts.sessions = 1;
        all.add(h.counts);
        if (newest.empty()) newest = s->started;
        oldest = s->started;
        int64_t day = 0;
        if (day_number(s->started, day)) {
            by_week[monday_of(day)].add(h.counts);
            if (dated && day <= today && day > today - 7) {
                recent.add(h.counts);
            } else if (dated && day <= today - 7 && day > today - 35) {
                before.add(h.counts);
            }
        }
        for (const auto& [word, n] : h.repeated_words) repeated[word] += n;
        for (auto it = h.spans.rbegin(); it != h.spans.rend(); ++it) {
            std::vector<Example>& list = examples[static_cast<size_t>(it->kind)];
            if (list.size() < kExamplesPerKind) list.push_back({s, *it});
        }
    }

    std::ostringstream o;
    o << "<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">\n"
      << "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
      << "<title>Speech habits</title>\n<style>" << corpus_page_style() << kStyle
      << "</style></head><body>\n"
      << "<header><div class=\"wrap\"><h1>Speech habits</h1><div class=\"sub\">"
      << with_commas(all.sessions) << (all.sessions == 1 ? " session, " : " sessions, ")
      << with_commas(all.words) << " words";
    const std::string from = short_date(oldest);
    const std::string to = short_date(newest);
    if (!from.empty() && !to.empty()) {
        o << ", " << html_escape(from);
        if (from != to) o << " &ndash; " << html_escape(to);
    }
    o << " &middot; snapshot at "
      << html_escape(generated.size() >= 16 ? generated.substr(11, 5) : std::string_view())
      << "; choose Speech habits again to refresh</div></div></header>\n<main class=\"wrap\">\n";

    o << "<p class=\"lead\">How often you repeat a word, say a phrase twice, stop a sentence in "
         "the middle, hedge or pad, counted in what the speech model wrote down while you "
         "dictated, per 100 words. The examples at the bottom play your own recording of each "
         "one; in studies, people who practised noticing a habit in recordings of their own "
         "speech used it less afterwards. "
         "&ldquo;Um&rdquo; and &ldquo;uh&rdquo; are counted too, but the current speech model, "
         "Qwen3-ASR, leaves most of them out of its text, so their count here is far lower than "
         "what you said.</p>\n";

    if (all.words == 0) {
        o << "<p class=\"empty\">Nothing has been dictated into the corpus yet.</p>\n";
    } else {
        o << "<h2>The last 7 days and the 4 weeks before</h2>\n";
        std::string recent_dates;
        std::string before_dates;
        if (dated) {
            recent_dates = day_label(today - 6, false) + " &ndash; " + day_label(today, false);
            before_dates = day_label(today - 34, false) + " &ndash; " + day_label(today - 7, false);
        }
        render_summary(o, recent, before, all, recent_dates, before_dates);
        const std::string hedges = breakdown(all.hedges, kHedgeNames, all.words);
        const std::string fillers = breakdown(all.discourse, kDiscourseNames, all.words);
        if (!hedges.empty() || !fillers.empty()) {
            o << "<p class=\"note\">";
            if (!hedges.empty()) o << "Hedges, all time: " << hedges << ".";
            if (!hedges.empty() && !fillers.empty()) o << "<br>";
            if (!fillers.empty()) o << "Filler phrases, all time: " << fillers << ".";
            o << "</p>\n";
        }

        std::vector<Week> weeks;
        for (const auto& [monday, counts] : by_week) weeks.push_back({monday, counts});
        if (!weeks.empty()) {
            o << "<h2>Week by week</h2>\n";
            render_chart(o, weeks);
        }

        if (!repeated.empty()) {
            std::vector<std::pair<std::string, uint64_t>> top(repeated.begin(), repeated.end());
            std::stable_sort(top.begin(), top.end(),
                             [](const auto& a, const auto& b) { return a.second > b.second; });
            if (top.size() > 15) top.resize(15);
            o << "<h2>Words you most often say twice in a row</h2>\n<ol class=\"top\">";
            for (const auto& [word, n] : top) {
                o << "<li><span>" << html_escape(word) << "</span><span class=\"c\">"
                  << with_commas(n) << "</span></li>";
            }
            o << "</ol>\n";
        }

        const char* headings[] = {"Repeated words", "Repeated phrases", "Broken sentences"};
        const char* explain[] = {
            "The same word twice or more in a row.",
            "Two words, then the same two words again.",
            "A sentence the speech model closed on a word that cannot end one. It closes a "
            "sentence where you paused, so this is usually a pause in the middle of a phrase."};
        for (size_t k = 0; k < 3; ++k) {
            o << "<section><h2>" << headings[k] << ": the latest " << examples[k].size()
              << "</h2>\n<p class=\"kind\">" << explain[k]
              << " Play starts the recording just before the stretch of speech it is in, so it "
                 "may take a few seconds to come.</p>\n";
            if (examples[k].empty()) o << "<p class=\"note\">None found.</p>\n";
            for (const Example& e : examples[k]) {
                const int64_t at = play_from(*e.session, e.span.begin);
                const std::string& when = e.session->started;
                o << "<article data-dir=\"" << html_escape(e.session->session) << "\" data-at=\""
                  << fixed(static_cast<double>(at) / 1000.0, 1) << "\"><div class=\"meta\"><span>"
                  << html_escape(short_date(when));
                if (when.size() >= 16) o << ", " << html_escape(when.substr(11, 5));
                o << "</span><span>from " << minutes_seconds(at) << "</span>"
                  << "<span class=\"sp\"></span><button class=\"play\">Play</button></div>"
                  << "<div class=\"text\">" << example_html(e.session->text, e.span)
                  << "</div></article>\n";
            }
            o << "</section>\n";
        }
    }
    o << "</main>\n<script>" << kScript << "</script>\n</body></html>\n";
    return o.str();
}

Result<std::filesystem::path> write_speech_habits_page(const std::filesystem::path& root) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) {
        return Status{StatusCode::NotFound,
                      "the corpus folder " + root.string() + " does not exist"};
    }
    const auto started = std::chrono::steady_clock::now();
    const std::vector<SpeechSession> sessions = read_speech_sessions(root);
    const std::string page = render_speech_habits_html(sessions, local_now());
    auto written = write_corpus_page(root, "speech-habits.html", page);
    if (written.is_ok()) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - started)
                            .count();
        KD_LOG_INFO("wrote the speech habits page: %zu sessions, %zu bytes, %lld ms, to %s",
                    sessions.size(), page.size(), static_cast<long long>(ms),
                    written->string().c_str());
    }
    return written;
}

}  // namespace kd
