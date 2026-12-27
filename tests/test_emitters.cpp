#include <cstdio> // stderr and CHECK diagnostics also require macros with import std.
#include <stdlib.h> // POSIX mkdtemp is not exported by import std.
#include <unistd.h>
#ifndef RF_IMPORT_STD
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#endif
#ifdef RF_IMPORT_STD
import std;
#endif
import rf.emitters;
import rf.signal;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr,"failed: %s:%d %s\n",__FILE__,__LINE__,#c); std::exit(1); } } while (0)

using rf::emitters::EmitterClass;
using rf::emitters::Registry;
using rf::emitters::RegistryError;
using rf::emitters::Tier;
using rf::emitters::Family;

static EmitterClass make(const char* key, double lo, double hi, float weight = 1, Tier tier = Tier::primary) {
    EmitterClass c{};
    std::snprintf(c.key, sizeof(c.key), "%s", key);
    std::snprintf(c.label, sizeof(c.label), "label for %s", key);
    c.ranges[0] = {lo, hi}; c.range_count = 1;
    c.prior_weight = weight; c.tier = tier; c.family = Family::other;
    return c;
}

static bool near(double a, double b) { return std::fabs(a - b) <= 1e-6; }

static void validation() {
    Registry r;
    rf::emitters::ClassId id = 77;
    CHECK(r.add(make("a.b_c-9", 100, 200), &id) == RegistryError::none && id == 0);
    CHECK(r.get(0)->allocated_hz == 100);
    CHECK(r.add(make("a.b_c-9", 300, 400)) == RegistryError::duplicate_key);
    CHECK(r.add(make("", 1, 2)) == RegistryError::invalid_key);
    CHECK(r.add(make("Upper", 1, 2)) == RegistryError::invalid_key);
    CHECK(r.add(make("sp ace", 1, 2)) == RegistryError::invalid_key);
    auto unterminated = make("x", 1, 2); std::memset(unterminated.key, 'k', sizeof(unterminated.key));
    CHECK(r.add(unterminated) == RegistryError::invalid_key);
    auto nolabel = make("nolabel", 1, 2); nolabel.label[0] = '\0';
    CHECK(r.add(nolabel) == RegistryError::invalid_label);
    auto ctl = make("ctl", 1, 2); ctl.label[0] = '\n';
    CHECK(r.add(ctl) == RegistryError::invalid_label);
    CHECK(r.add(make("empty", 5, 5)) == RegistryError::invalid_range);
    CHECK(r.add(make("reversed", 6, 5)) == RegistryError::invalid_range);
    CHECK(r.add(make("negative", -1, 5)) == RegistryError::invalid_range);
    CHECK(r.add(make("nan", NAN, 5)) == RegistryError::invalid_range);
    CHECK(r.add(make("inf", 1, INFINITY)) == RegistryError::invalid_range);
    CHECK(r.add(make("zero", 1, 2, 0)) == RegistryError::invalid_weight);
    CHECK(r.add(make("neg", 1, 2, -1)) == RegistryError::invalid_weight);
    CHECK(r.add(make("wnan", 1, 2, NAN)) == RegistryError::invalid_weight);
    auto none = make("none", 1, 2); none.range_count = 0;
    CHECK(r.add(none) == RegistryError::no_ranges);
    auto many = make("many", 1, 2); many.range_count = rf::emitters::MaxRanges + 1;
    CHECK(r.add(many) == RegistryError::too_many_ranges);
    auto overlap = make("overlap", 0, 10); overlap.ranges[1] = {9, 20}; overlap.range_count = 2;
    CHECK(r.add(overlap) == RegistryError::overlapping_ranges);
    auto adjacent = make("adjacent", 0, 10); adjacent.ranges[1] = {10, 20}; adjacent.range_count = 2;
    CHECK(r.add(adjacent) == RegistryError::none);   // half-open: [0,10) and [10,20) are disjoint
    CHECK(r.get(1)->allocated_hz == 20);
    auto tier = make("tier", 1, 2); tier.tier = static_cast<Tier>(9);
    CHECK(r.add(tier) == RegistryError::invalid_tier);
    auto family = make("family", 1, 2); family.family = static_cast<Family>(99);
    CHECK(r.add(family) == RegistryError::invalid_family);
    CHECK(r.size() == 2);
    CHECK(r.find("adjacent") == 1 && r.find("missing") == rf::emitters::NoClass && r.get(2) == nullptr);

    Registry full;
    char key[16];
    for (std::size_t i = 0; i < rf::emitters::MaxClasses; ++i) {
        std::snprintf(key, sizeof(key), "c%zu", i);
        CHECK(full.add(make(key, double(i), double(i) + 1)) == RegistryError::none);
    }
    CHECK(full.add(make("overflow", 1, 2)) == RegistryError::full);
    full.truncate(3); CHECK(full.size() == 3);
    full.truncate(10); CHECK(full.size() == 3);   // truncate never grows
    full.clear(); CHECK(full.size() == 0);
}

static void matching() {
    Registry r;
    CHECK(r.add(make("broad", 150e6, 174e6, 1.0f, Tier::primary)) == RegistryError::none);
    CHECK(r.add(make("narrow", 162.4e6, 162.55e6, 0.25f, Tier::background)) == RegistryError::none);
    CHECK(r.add(make("far", 900e6, 928e6)) == RegistryError::none);

    // Outside every allocation.
    auto none = r.classify(50e6, 50.1e6);
    CHECK(none.count == 0 && none.matched_classes == 0);
    for (const auto& c : none.candidates) CHECK(c.class_id == rf::emitters::NoClass);

    // Inside broad only.
    auto one = r.classify(155e6, 155.015e6);
    CHECK(one.count == 1 && one.matched_classes == 1 && one.candidates[0].class_id == 0);
    CHECK(near(one.candidates[0].posterior, 1.0));

    // Inside both: the narrow allocation's density outweighs its smaller prior.
    auto both = r.classify(162.45e6, 162.465e6);
    CHECK(both.count == 2 && both.matched_classes == 2);
    CHECK(both.candidates[0].class_id == 1 && both.candidates[1].class_id == 0);
    const double sn = 0.25 * 15e3 / 150e3, sb = 1.0 * 15e3 / 24e6;
    CHECK(near(both.candidates[0].posterior, sn / (sn + sb)));
    CHECK(near(both.candidates[0].posterior + both.candidates[1].posterior, 1.0));

    // Half-open boundaries: an interval ending at begin does not overlap;
    // a point at end does not match; a point at begin does.
    CHECK(r.classify(149e6, 150e6).count == 0);
    CHECK(r.classify(174e6, 174e6).count == 0);
    CHECK(r.classify(150e6, 150e6).count == 1);
    CHECK(r.classify(173.99e6, 174.01e6).count == 1);

    // Invalid inputs produce no labels.
    CHECK(r.classify(NAN, 1).count == 0);
    CHECK(r.classify(2, 1).count == 0);
    CHECK(r.classify(1, INFINITY).count == 0);

    // Multi-range class: overlap sums across its ranges.
    Registry m;
    auto split = make("split", 100, 110); split.ranges[1] = {120, 130}; split.range_count = 2;
    CHECK(m.add(split) == RegistryError::none && m.get(0)->allocated_hz == 20);
    CHECK(m.add(make("whole", 100, 130)) == RegistryError::none);
    auto spans = m.classify(105, 125);   // 10 Hz inside split, 20 Hz inside whole
    const double s0 = 10.0 / 20, s1 = 20.0 / 30;   // whole scores higher, so it ranks first
    CHECK(spans.count == 2 && spans.candidates[0].class_id == 1 && spans.candidates[1].class_id == 0);
    CHECK(near(spans.candidates[0].posterior, s1 / (s0 + s1)));
    CHECK(near(spans.candidates[1].posterior, s0 / (s0 + s1)));
}

static void ranking_and_truncation() {
    // Six identical classes: equal scores, tiers decide, then registration order.
    Registry r;
    CHECK(r.add(make("bg0", 0, 100, 1, Tier::background)) == RegistryError::none);
    CHECK(r.add(make("sec0", 0, 100, 1, Tier::secondary)) == RegistryError::none);
    CHECK(r.add(make("pri0", 0, 100, 1, Tier::primary)) == RegistryError::none);
    CHECK(r.add(make("pri1", 0, 100, 1, Tier::primary)) == RegistryError::none);
    CHECK(r.add(make("sec1", 0, 100, 1, Tier::secondary)) == RegistryError::none);
    CHECK(r.add(make("bg1", 0, 100, 1, Tier::background)) == RegistryError::none);
    const auto l = r.classify(10, 20);
    CHECK(l.count == rf::signal::MaxEmitterCandidates && l.matched_classes == 6);
    CHECK(l.candidates[0].class_id == 2 && l.candidates[1].class_id == 3);
    CHECK(l.candidates[2].class_id == 1 && l.candidates[3].class_id == 4);
    // Posteriors normalize over every matched class, so a truncated list sums below one.
    double sum = 0; for (const auto& c : l.candidates) { CHECK(near(c.posterior, 1.0 / 6)); sum += c.posterior; }
    CHECK(near(sum, 4.0 / 6));

    // Strictly descending scores are kept best-first regardless of insertion order.
    Registry d;
    const float weights[] = {0.1f, 0.9f, 0.5f, 0.7f, 0.3f};
    char key[8];
    for (int i = 0; i < 5; ++i) { std::snprintf(key, sizeof(key), "w%d", i); CHECK(d.add(make(key, 0, 100, weights[i])) == RegistryError::none); }
    const auto o = d.classify(0, 100);
    CHECK(o.count == 4 && o.matched_classes == 5);
    CHECK(o.candidates[0].class_id == 1 && o.candidates[1].class_id == 3 && o.candidates[2].class_id == 2 && o.candidates[3].class_id == 4);
    for (std::uint32_t k = 1; k < o.count; ++k) CHECK(o.candidates[k - 1].posterior >= o.candidates[k].posterior);
}

static void parsing() {
    EmitterClass c;
    CHECK(rf::emitters::parse_line("le.test primary speed_radar 2.5 10.5G:10.55G,1k:2.5k,3M:4M  Two  words  \r\n", c) == RegistryError::none);
    CHECK(std::strcmp(c.key, "le.test") == 0 && c.tier == Tier::primary && c.family == Family::speed_radar);
    CHECK(c.prior_weight == 2.5f && c.range_count == 3);
    CHECK(c.ranges[0].begin_hz == 10.5e9 && c.ranges[0].end_hz == 10.55e9);
    CHECK(c.ranges[1].begin_hz == 1e3 && c.ranges[1].end_hz == 2.5e3);
    CHECK(c.ranges[2].begin_hz == 3e6 && c.ranges[2].end_hz == 4e6);
    CHECK(std::strcmp(c.label, "Two  words") == 0);
    CHECK(rf::emitters::parse_line("k primary other 1 100:200 plain Hz", c) == RegistryError::none && c.ranges[0].end_hz == 200);

    struct Bad { const char* line; RegistryError error; };
    const Bad bad[] = {
        {"", RegistryError::invalid_key},
        {"key", RegistryError::invalid_tier},
        {"key prime other 1 1:2 x", RegistryError::invalid_tier},
        {"key primary radio 1 1:2 x", RegistryError::invalid_family},
        {"key primary other", RegistryError::invalid_weight},
        {"key primary other zero 1:2 x", RegistryError::invalid_weight},
        {"key primary other 0 1:2 x", RegistryError::invalid_weight},
        {"key primary other 1e9 1:2 x", RegistryError::invalid_weight},
        {"key primary other 1x 1:2 x", RegistryError::invalid_weight},
        {"key primary other 1", RegistryError::no_ranges},
        {"key primary other 1 1-2 x", RegistryError::invalid_range},
        {"key primary other 1 -1:2 x", RegistryError::invalid_range},
        {"key primary other 1 1:2T x", RegistryError::invalid_range},
        {"key primary other 1 1:2, x", RegistryError::invalid_range},
        {"key primary other 1 1:2,3:4,5:6,7:8,9:10,11:12,13:14,15:16,17:18 x", RegistryError::too_many_ranges},
        {"key primary other 1 1:2", RegistryError::invalid_label},
        {"key primary other 1 1:2    ", RegistryError::invalid_label},
    };
    for (const auto& b : bad) {
        const auto e = rf::emitters::parse_line(b.line, c);
        if (e != b.error) std::fprintf(stderr, "line '%s': got %s\n", b.line, rf::emitters::name(e));
        CHECK(e == b.error);
    }
    std::string longkey(rf::emitters::KeyBytes, 'k');
    CHECK(rf::emitters::parse_line((longkey + " primary other 1 1:2 x").c_str(), c) == RegistryError::invalid_key);
    std::string longlabel(rf::emitters::LabelBytes, 'x');
    CHECK(rf::emitters::parse_line(("k primary other 1 1:2 " + longlabel).c_str(), c) == RegistryError::invalid_label);
    CHECK(rf::emitters::is_blank_or_comment("   \t\n") && rf::emitters::is_blank_or_comment("  # note"));
    CHECK(!rf::emitters::is_blank_or_comment("k primary"));
    for (auto e = RegistryError::none; e <= RegistryError::io_error; e = static_cast<RegistryError>(int(e) + 1))
        CHECK(std::strcmp(rf::emitters::name(e), "unknown") != 0);
}

static void default_pack() {
    Registry r;
    std::uint32_t line = 99;
    CHECK(rf::emitters::load_default_pack(r, &line) == RegistryError::none && line == 0);
    CHECK(r.size() > 30);
    // Primary classes come first and are law-enforcement/public-safety allocations.
    std::size_t primaries = 0;
    for (std::size_t i = 0; i < r.size(); ++i) {
        const auto* c = r.get(static_cast<rf::emitters::ClassId>(i));
        if (c->tier == Tier::primary) { CHECK(i == primaries); ++primaries; CHECK(std::strncmp(c->key, "le.", 3) == 0); }
    }
    CHECK(primaries >= 10);
    auto top = [&](double f) {
        const auto l = r.classify(f - 7.5e3, f + 7.5e3);
        return l.count ? r.get(l.candidates[0].class_id)->key : "";
    };
    CHECK(std::strcmp(top(801.92e6), "le.lmr.700") == 0);
    CHECK(std::strcmp(top(763e6), "le.broadband.band14") == 0);
    CHECK(std::strcmp(top(855e6), "le.lmr.800") == 0);
    CHECK(std::strcmp(top(155.5e6), "le.lmr.vhf_high") == 0);
    CHECK(std::strcmp(top(162.475e6), "wx.noaa") == 0);   // narrow allocation explains it
    CHECK(std::strcmp(top(1090e6), "air.mode_s") == 0);
    CHECK(std::strcmp(top(915e6), "ism.915") == 0);
    CHECK(std::strcmp(top(24.125e9), "le.radar.k") == 0);
    CHECK(std::strcmp(top(1575.42e6), "gnss.l1") == 0);
    CHECK(std::strcmp(top(10e6), "") == 0);
    // A second copy of the pack conflicts on every key and leaves the registry unchanged.
    const auto before = r.size();
    CHECK(rf::emitters::load_default_pack(r, &line) == RegistryError::duplicate_key && line > 0);
    CHECK(r.size() == before);
}

static void files() {
    char directory[] = "/tmp/rf-emitters-XXXXXX"; CHECK(::mkdtemp(directory));
    const std::string dir(directory);
    auto write = [](const std::string& path, const char* text) {
        FILE* f = std::fopen(path.c_str(), "w"); CHECK(f); CHECK(std::fputs(text, f) >= 0); CHECK(std::fclose(f) == 0);
    };
    Registry r;
    std::uint32_t line = 0;
    const auto good = dir + "/good.pack";
    write(good, "# custom\n\nmy.one secondary other 1 1M:2M First custom\nmy.two background other 0.5 3M:4M,5M:6M Second\n");
    CHECK(rf::emitters::load_file(r, good.c_str(), &line) == RegistryError::none && line == 0 && r.size() == 2);
    CHECK(r.get(1)->range_count == 2 && r.get(1)->allocated_hz == 2e6);

    // A bad line rolls back every class the file added.
    const auto bad = dir + "/bad.pack";
    write(bad, "my.three primary other 1 7M:8M fine\nmy.four primary other 1 9M:8M reversed\n");
    CHECK(rf::emitters::load_file(r, bad.c_str(), &line) == RegistryError::invalid_range && line == 2 && r.size() == 2);
    CHECK(r.find("my.three") == rf::emitters::NoClass);

    const auto dup = dir + "/dup.pack";
    write(dup, "my.one primary other 1 7M:8M duplicate\n");
    CHECK(rf::emitters::load_file(r, dup.c_str(), &line) == RegistryError::duplicate_key && line == 1 && r.size() == 2);

    std::string huge(rf::emitters::MaxLineBytes + 10, 'x'); huge += "\n";
    const auto toolong = dir + "/long.pack";
    write(toolong, ("my.ok primary other 1 1:2 fine\n" + huge).c_str());
    CHECK(rf::emitters::load_file(r, toolong.c_str(), &line) == RegistryError::line_too_long && line == 2 && r.size() == 2);
    CHECK(rf::emitters::load_text(r, ("my.ok primary other 1 1:2 fine\n" + huge).c_str(), &line) == RegistryError::line_too_long && line == 2);
    CHECK(r.size() == 2);

    // Final line without a newline still loads.
    const auto tail = dir + "/tail.pack";
    write(tail, "my.tail primary other 1 10M:11M no newline");
    CHECK(rf::emitters::load_file(r, tail.c_str(), &line) == RegistryError::none && r.size() == 3);

    CHECK(rf::emitters::load_file(r, (dir + "/missing.pack").c_str(), &line) == RegistryError::io_error && line == 0);
    CHECK(rf::emitters::load_file(r, dir.c_str(), &line) == RegistryError::io_error);   // directory: read fails

    // Round trip: the default pack written out and read back is identical.
    Registry a, b;
    CHECK(rf::emitters::load_default_pack(a) == RegistryError::none);
    const auto dump = dir + "/dump.pack";
    FILE* f = std::fopen(dump.c_str(), "w"); CHECK(f); CHECK(rf::emitters::write_pack(f, a)); CHECK(std::fclose(f) == 0);
    CHECK(rf::emitters::load_file(b, dump.c_str(), &line) == RegistryError::none && b.size() == a.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto* x = a.get(static_cast<rf::emitters::ClassId>(i)); const auto* y = b.get(static_cast<rf::emitters::ClassId>(i));
        CHECK(std::memcmp(x, y, sizeof(EmitterClass)) == 0);
    }
    for (const char* name : {"good.pack", "bad.pack", "dup.pack", "long.pack", "tail.pack", "dump.pack"})
        CHECK(::unlink((dir + "/" + name).c_str()) == 0);
    CHECK(::rmdir(directory) == 0);
}

static void event_band() {
    rf::signal::SpectralCandidate d{}; rf::signal::CaptureMetadata m{};
    m.center_frequency_hz = 800e6; d.center_offset_hz = 1.92e6f; d.bandwidth_hz = 15000;
    const auto b = rf::emitters::event_band(d, m);
    CHECK(near(b.begin_hz, 801.9125e6) && near(b.end_hz, 801.9275e6));
}

int main() {
    validation();
    matching();
    ranking_and_truncation();
    parsing();
    default_pack();
    files();
    event_band();
    std::puts("test_emitters: PASS");
}
