// rf.emitters — passive emitter-class registry and frequency-allocation matcher.
//
// A class is a named set of half-open frequency allocations with a prior
// weight. The registry is built on the control plane before workers start
// and is immutable while they run; matching is allocation-free and noexcept.
//
// What a match means: the event's band overlaps that class's allocation.
// The posterior assumes the source is one of the registered classes and that
// a class's emitters sit uniformly across its allocation:
//
//     posterior(c) ∝ prior_weight(c) * overlap_hz(c) / allocated_hz(c)
//
// so a narrow allocation (NOAA weather) outranks a broad one (VHF high-band
// land mobile) at the same frequency unless the prior says otherwise. It is
// not a probability that a transmitter of that class is present: there is no
// "unregistered source" mass, no modulation evidence and no field calibration.
// Default prior weights are untuned placeholders until labeled recordings exist.
module;
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#ifndef RF_IMPORT_STD
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#endif
export module rf.emitters;
#ifdef RF_IMPORT_STD
import std;
#endif
import rf.core;
import rf.signal;

export namespace rf::emitters {

using ClassId = std::uint16_t;
inline constexpr ClassId     NoClass       = rf::signal::NoEmitterClass;
inline constexpr std::size_t MaxClasses    = 128;
inline constexpr std::size_t MaxRanges     = 8;
inline constexpr std::size_t KeyBytes      = 40;   // including the terminator
inline constexpr std::size_t LabelBytes    = 112;  // including the terminator
inline constexpr std::size_t MaxCandidates = rf::signal::MaxEmitterCandidates;
inline constexpr std::size_t MaxLineBytes  = 512;  // pack-file line, including newline

// Tier orders presentation and breaks posterior ties; it does not change scores.
enum class Tier : std::uint8_t { primary, secondary, background };
enum class Family : std::uint8_t {
    land_mobile_radio, public_safety_broadband, speed_radar, cellular,
    short_range_device, vehicle_telematics, aviation, marine, broadcast,
    amateur, satellite_navigation, weather, other
};

struct FrequencyRange { double begin_hz; double end_hz; };   // half-open [begin, end)

struct EmitterClass {
    char           key[KeyBytes];       // [a-z0-9._-]+, unique, stable across runs
    char           label[LabelBytes];   // human-readable, printable ASCII
    FrequencyRange ranges[MaxRanges];   // disjoint within one class
    std::uint32_t  range_count;
    float          prior_weight;        // > 0, relative
    Tier           tier;
    Family         family;
    std::uint8_t   reserved[2];
    double         allocated_hz;        // derived by Registry::add
};
static_assert(rf::core::OverwriteRecord<EmitterClass>);

enum class RegistryError : std::uint8_t {
    none, full, invalid_key, duplicate_key, invalid_label, no_ranges,
    too_many_ranges, invalid_range, overlapping_ranges, invalid_weight,
    invalid_tier, invalid_family, parse_error, line_too_long, io_error
};

[[nodiscard]] constexpr const char* name(RegistryError e) noexcept {
    switch (e) {
    case RegistryError::none: return "none";
    case RegistryError::full: return "registry full";
    case RegistryError::invalid_key: return "invalid key";
    case RegistryError::duplicate_key: return "duplicate key";
    case RegistryError::invalid_label: return "invalid label";
    case RegistryError::no_ranges: return "no frequency ranges";
    case RegistryError::too_many_ranges: return "too many frequency ranges";
    case RegistryError::invalid_range: return "invalid frequency range";
    case RegistryError::overlapping_ranges: return "overlapping ranges within a class";
    case RegistryError::invalid_weight: return "invalid prior weight";
    case RegistryError::invalid_tier: return "invalid tier";
    case RegistryError::invalid_family: return "invalid family";
    case RegistryError::parse_error: return "parse error";
    case RegistryError::line_too_long: return "line too long";
    case RegistryError::io_error: return "I/O error";
    }
    return "unknown";
}

inline constexpr const char* TierNames[] = {"primary", "secondary", "background"};
inline constexpr const char* FamilyNames[] = {
    "land_mobile_radio", "public_safety_broadband", "speed_radar", "cellular",
    "short_range_device", "vehicle_telematics", "aviation", "marine", "broadcast",
    "amateur", "satellite_navigation", "weather", "other"
};
[[nodiscard]] constexpr const char* name(Tier t) noexcept { return TierNames[static_cast<std::size_t>(t)]; }
[[nodiscard]] constexpr const char* name(Family f) noexcept { return FamilyNames[static_cast<std::size_t>(f)]; }

namespace detail {
[[nodiscard]] inline bool key_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}
// Length of a NUL-terminated string inside a fixed buffer, or `cap` if unterminated.
[[nodiscard]] inline std::size_t bounded_len(const char* s, std::size_t cap) noexcept {
    std::size_t n = 0;
    while (n < cap && s[n] != '\0') ++n;
    return n;
}
[[nodiscard]] inline bool same_key(const char* a, const char* b) noexcept {
    return std::strncmp(a, b, KeyBytes) == 0;
}
} // namespace detail

class Registry {
public:
    Registry() noexcept = default;
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    // Control plane only. Validates, derives allocated_hz and appends.
    [[nodiscard]] RegistryError add(const EmitterClass& in, ClassId* id = nullptr) noexcept {
        if (count_ >= MaxClasses) return RegistryError::full;
        const std::size_t klen = detail::bounded_len(in.key, KeyBytes);
        if (klen == 0 || klen >= KeyBytes) return RegistryError::invalid_key;
        for (std::size_t i = 0; i < klen; ++i)
            if (!detail::key_char(in.key[i])) return RegistryError::invalid_key;
        if (find(in.key) != NoClass) return RegistryError::duplicate_key;
        const std::size_t llen = detail::bounded_len(in.label, LabelBytes);
        if (llen == 0 || llen >= LabelBytes) return RegistryError::invalid_label;
        for (std::size_t i = 0; i < llen; ++i)
            if (in.label[i] < 0x20 || in.label[i] > 0x7e) return RegistryError::invalid_label;
        if (in.range_count == 0) return RegistryError::no_ranges;
        if (in.range_count > MaxRanges) return RegistryError::too_many_ranges;
        double total = 0;
        for (std::uint32_t r = 0; r < in.range_count; ++r) {
            const auto& a = in.ranges[r];
            if (!std::isfinite(a.begin_hz) || !std::isfinite(a.end_hz) || a.begin_hz < 0 || !(a.end_hz > a.begin_hz))
                return RegistryError::invalid_range;
            for (std::uint32_t s = 0; s < r; ++s) {
                const auto& b = in.ranges[s];
                if (a.begin_hz < b.end_hz && b.begin_hz < a.end_hz) return RegistryError::overlapping_ranges;
            }
            total += a.end_hz - a.begin_hz;
        }
        if (!std::isfinite(in.prior_weight) || !(in.prior_weight > 0)) return RegistryError::invalid_weight;
        if (static_cast<std::size_t>(in.tier) > static_cast<std::size_t>(Tier::background)) return RegistryError::invalid_tier;
        if (static_cast<std::size_t>(in.family) > static_cast<std::size_t>(Family::other)) return RegistryError::invalid_family;

        EmitterClass& c = classes_[count_];
        c = in;
        // Normalize the unused tails so a registry dump is deterministic.
        for (std::size_t i = klen; i < KeyBytes; ++i) c.key[i] = '\0';
        for (std::size_t i = llen; i < LabelBytes; ++i) c.label[i] = '\0';
        for (std::uint32_t r = c.range_count; r < MaxRanges; ++r) c.ranges[r] = FrequencyRange{0, 0};
        c.reserved[0] = c.reserved[1] = 0;
        c.allocated_hz = total;
        if (id) *id = static_cast<ClassId>(count_);
        ++count_;
        return RegistryError::none;
    }

    [[nodiscard]] ClassId find(const char* key) const noexcept {
        for (std::uint32_t i = 0; i < count_; ++i)
            if (detail::same_key(classes_[i].key, key)) return static_cast<ClassId>(i);
        return NoClass;
    }
    [[nodiscard]] const EmitterClass* get(ClassId id) const noexcept {
        return id < count_ ? &classes_[id] : nullptr;
    }
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    // Control plane only. Truncation keeps classes [0, n): used to roll back a failed pack load.
    void truncate(std::size_t n) noexcept { if (n < count_) count_ = static_cast<std::uint32_t>(n); }
    void clear() noexcept { count_ = 0; }

    // Any thread, while the registry is not being modified. [begin_hz, end_hz)
    // is the event's absolute band; a zero-width band is matched as a point.
    [[nodiscard]] rf::signal::EmitterLabels classify(double begin_hz, double end_hz) const noexcept {
        auto out = rf::signal::EmitterLabels::zero();
        for (auto& c : out.candidates) c.class_id = NoClass;
        if (!std::isfinite(begin_hz) || !std::isfinite(end_hz) || end_hz < begin_hz) return out;
        const bool point = end_hz == begin_hz;
        double score[MaxCandidates] = {};
        double total = 0;
        for (std::uint32_t i = 0; i < count_; ++i) {
            const auto& c = classes_[i];
            double overlap = 0;
            for (std::uint32_t r = 0; r < c.range_count; ++r) {
                const auto& a = c.ranges[r];
                if (point) {
                    if (begin_hz >= a.begin_hz && begin_hz < a.end_hz) overlap = 1;
                } else {
                    const double lo = begin_hz > a.begin_hz ? begin_hz : a.begin_hz;
                    const double hi = end_hz < a.end_hz ? end_hz : a.end_hz;
                    if (hi > lo) overlap += hi - lo;
                }
            }
            if (overlap <= 0) continue;
            const double s = double(c.prior_weight) * overlap / c.allocated_hz;
            total += s;
            ++out.matched_classes;
            insert(out, score, static_cast<ClassId>(i), s);
        }
        if (total > 0)
            for (std::uint32_t k = 0; k < out.count; ++k)
                out.candidates[k].posterior = static_cast<float>(score[k] / total);
        return out;
    }

private:
    // Keep the best MaxCandidates by score; ties prefer the higher tier,
    // then the earlier registration, so ranking is deterministic.
    [[nodiscard]] bool better(double s, ClassId id, double t, ClassId other) const noexcept {
        if (s != t) return s > t;
        const auto ta = classes_[id].tier, tb = classes_[other].tier;
        if (ta != tb) return ta < tb;
        return id < other;
    }
    void insert(rf::signal::EmitterLabels& out, double* score, ClassId id, double s) const noexcept {
        std::size_t pos = out.count;
        while (pos > 0 && better(s, id, score[pos - 1], out.candidates[pos - 1].class_id)) --pos;
        if (pos >= MaxCandidates) return;
        const std::size_t last = out.count < MaxCandidates ? out.count : MaxCandidates - 1;
        for (std::size_t k = last; k > pos; --k) {
            score[k] = score[k - 1];
            out.candidates[k] = out.candidates[k - 1];
        }
        score[pos] = s;
        out.candidates[pos] = rf::signal::EmitterCandidate{id, {0, 0}, 0.0f};
        if (out.count < MaxCandidates) ++out.count;
    }

    EmitterClass  classes_[MaxClasses];
    std::uint32_t count_{0};
};

// ---- pack format -----------------------------------------------------------
//
// One class per line; '#' starts a comment line; blank lines are ignored.
//
//     key  tier  family  prior_weight  ranges  label...
//
// ranges is a comma-separated list of begin:end in Hz, each with an optional
// k, M or G suffix, e.g. 769M:775M,799M:805M. The label is the rest of the line.

namespace detail {
[[nodiscard]] inline bool space(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
[[nodiscard]] inline const char* skip(const char* p) noexcept { while (*p && space(*p)) ++p; return p; }
// Copies one token into `dst` (cap includes the terminator); false if it does not fit.
[[nodiscard]] inline bool token(const char*& p, char* dst, std::size_t cap) noexcept {
    p = skip(p);
    std::size_t n = 0;
    while (*p && !space(*p)) {
        if (n + 1 >= cap) return false;
        dst[n++] = *p++;
    }
    dst[n] = '\0';
    return n > 0;
}
[[nodiscard]] inline bool frequency(const char*& p, double& hz) noexcept {
    if (*p < '0' || *p > '9') return false;     // no sign, no leading space
    char* end = nullptr;
    errno = 0;
    double v = std::strtod(p, &end);
    if (end == p || errno != 0) return false;
    p = end;
    if (*p == 'k') { v *= 1e3; ++p; }
    else if (*p == 'M') { v *= 1e6; ++p; }
    else if (*p == 'G') { v *= 1e9; ++p; }
    hz = v;
    return std::isfinite(v);
}
template <std::size_t N>
[[nodiscard]] inline bool lookup(const char* text, const char* const (&names)[N], std::size_t& out) noexcept {
    for (std::size_t i = 0; i < N; ++i)
        if (std::strcmp(text, names[i]) == 0) { out = i; return true; }
    return false;
}
} // namespace detail

// Parses one non-comment line. Returns parse_error for comment/blank lines too;
// callers skip those first (see is_blank_or_comment).
[[nodiscard]] inline bool is_blank_or_comment(const char* line) noexcept {
    const char* p = detail::skip(line);
    return *p == '\0' || *p == '#';
}

[[nodiscard]] inline RegistryError parse_line(const char* line, EmitterClass& out) noexcept {
    out = EmitterClass{};
    const char* p = line;
    if (!detail::token(p, out.key, KeyBytes)) return RegistryError::invalid_key;
    char word[64];
    std::size_t idx = 0;
    if (!detail::token(p, word, sizeof(word)) || !detail::lookup(word, TierNames, idx)) return RegistryError::invalid_tier;
    out.tier = static_cast<Tier>(idx);
    if (!detail::token(p, word, sizeof(word)) || !detail::lookup(word, FamilyNames, idx)) return RegistryError::invalid_family;
    out.family = static_cast<Family>(idx);
    if (!detail::token(p, word, sizeof(word))) return RegistryError::invalid_weight;
    {
        char* end = nullptr;
        errno = 0;
        const double w = std::strtod(word, &end);
        if (end == word || *end != '\0' || errno != 0 || !std::isfinite(w) || !(w > 0) || w > 1e6)
            return RegistryError::invalid_weight;
        out.prior_weight = static_cast<float>(w);
    }
    p = detail::skip(p);
    if (*p == '\0') return RegistryError::no_ranges;
    for (;;) {
        if (out.range_count >= MaxRanges) return RegistryError::too_many_ranges;
        FrequencyRange r{};
        if (!detail::frequency(p, r.begin_hz) || *p++ != ':' || !detail::frequency(p, r.end_hz))
            return RegistryError::invalid_range;
        out.ranges[out.range_count++] = r;
        if (*p == ',') { ++p; continue; }
        if (*p == '\0' || detail::space(*p)) break;
        return RegistryError::invalid_range;
    }
    p = detail::skip(p);
    std::size_t n = 0;
    while (p[n] != '\0') {
        if (n + 1 >= LabelBytes) return RegistryError::invalid_label;
        out.label[n] = p[n];
        ++n;
    }
    while (n > 0 && detail::space(out.label[n - 1])) --n;
    out.label[n] = '\0';
    if (n == 0) return RegistryError::invalid_label;
    return RegistryError::none;
}

// Transactional: on any error the registry is restored to its prior contents.
// `error_line` receives the 1-based failing line (0 for open/read errors).
// Control plane only; stdio may allocate internally.
[[nodiscard]] inline RegistryError load_text(Registry& reg, const char* text, std::uint32_t* error_line = nullptr) noexcept {
    const std::size_t before = reg.size();
    std::uint32_t lineno = 0;
    char line[MaxLineBytes];
    const char* p = text;
    while (*p) {
        ++lineno;
        std::size_t n = 0;
        while (p[n] && p[n] != '\n') ++n;
        if (n + 1 > sizeof(line)) { reg.truncate(before); if (error_line) *error_line = lineno; return RegistryError::line_too_long; }
        std::memcpy(line, p, n);
        line[n] = '\0';
        p += n + (p[n] == '\n');
        if (is_blank_or_comment(line)) continue;
        EmitterClass c;
        auto e = parse_line(line, c);
        if (e == RegistryError::none) e = reg.add(c);
        if (e != RegistryError::none) { reg.truncate(before); if (error_line) *error_line = lineno; return e; }
    }
    if (error_line) *error_line = 0;
    return RegistryError::none;
}

[[nodiscard]] inline RegistryError load_file(Registry& reg, const char* path, std::uint32_t* error_line = nullptr) noexcept {
    if (error_line) *error_line = 0;
    FILE* f = std::fopen(path, "r");
    if (!f) return RegistryError::io_error;
    const std::size_t before = reg.size();
    std::uint32_t lineno = 0;
    char line[MaxLineBytes];
    auto fail = [&](RegistryError e) { reg.truncate(before); std::fclose(f); if (error_line) *error_line = lineno; return e; };
    while (std::fgets(line, sizeof(line), f)) {
        ++lineno;
        const std::size_t n = std::strlen(line);
        if (n + 1 == sizeof(line) && line[n - 1] != '\n' && !std::feof(f)) return fail(RegistryError::line_too_long);
        if (is_blank_or_comment(line)) continue;
        EmitterClass c;
        auto e = parse_line(line, c);
        if (e == RegistryError::none) e = reg.add(c);
        if (e != RegistryError::none) return fail(e);
    }
    if (std::ferror(f)) { lineno = 0; return fail(RegistryError::io_error); }
    std::fclose(f);
    return RegistryError::none;
}

// Writes the registry in pack format; load_text/load_file read it back.
[[nodiscard]] inline bool write_pack(FILE* out, const Registry& reg) noexcept {
    if (std::fputs("# key tier family prior_weight ranges label\n", out) < 0) return false;
    for (std::size_t i = 0; i < reg.size(); ++i) {
        const auto& c = *reg.get(static_cast<ClassId>(i));
        if (std::fprintf(out, "%s %s %s %.9g ", c.key, name(c.tier), name(c.family), double(c.prior_weight)) < 0) return false;
        for (std::uint32_t r = 0; r < c.range_count; ++r)
            if (std::fprintf(out, "%s%.17g:%.17g", r ? "," : "", c.ranges[r].begin_hz, c.ranges[r].end_hz) < 0) return false;
        if (std::fprintf(out, " %s\n", c.label) < 0) return false;
    }
    return std::fflush(out) == 0;
}

// ---- default class pack ----------------------------------------------------
//
// United States allocations (47 CFR Part 2 table, Parts 15/22/24/27/80/87/90/95/96).
// Primary tier: law enforcement and public-safety allocations, the classes this
// project is built around. Secondary: other emitters common on the road.
// Background: fixed or wide-area emitters that explain energy away.
// An allocation is shared spectrum; a match says where the energy is, not who
// transmitted it. The X/K/Ka radar and 4.9 GHz entries need a front end that
// reaches them; the stock receiver path does not.
inline constexpr const char DefaultPack[] =
    "# Primary: law enforcement and public safety\n"
    "le.lmr.vhf_low primary land_mobile_radio 1 30M:50M VHF low-band land mobile, including public safety pools\n"
    "le.lmr.vhf_high primary land_mobile_radio 1 150.8M:174M VHF high-band land mobile, including police and federal law enforcement\n"
    "le.lmr.federal_uhf primary land_mobile_radio 1 406.1M:420M Federal government land mobile, including federal law enforcement\n"
    "le.lmr.uhf primary land_mobile_radio 1 450M:470M UHF land mobile, including public safety pool channels\n"
    "le.lmr.t_band primary land_mobile_radio 1 470M:512M UHF T-band land mobile in some metropolitan areas\n"
    "le.broadband.band14 primary public_safety_broadband 1 758M:768M,788M:798M FirstNet public safety LTE (band 14)\n"
    "le.lmr.700 primary land_mobile_radio 1 769M:775M,799M:805M 700 MHz public safety narrowband\n"
    "le.lmr.800 primary land_mobile_radio 1 806M:824M,851M:869M 800 MHz land mobile, including NPSPAC public safety\n"
    "le.broadband.4900 primary public_safety_broadband 1 4940M:4990M 4.9 GHz public safety broadband\n"
    "le.radar.x primary speed_radar 1 10.5G:10.55G X-band traffic radar\n"
    "le.radar.k primary speed_radar 1 24.05G:24.25G K-band traffic radar\n"
    "le.radar.ka primary speed_radar 1 33.4G:36G Ka-band traffic radar\n"
    "# Secondary: other road emitters\n"
    "cell.600 secondary cellular 0.5 617M:652M,663M:698M Cellular 600 MHz (band 71)\n"
    "cell.700_lower secondary cellular 0.5 699M:716M,729M:746M Cellular lower 700 MHz (bands 12 and 17)\n"
    "cell.700_upper secondary cellular 0.5 746M:756M,777M:787M Cellular upper 700 MHz (band 13)\n"
    "cell.850 secondary cellular 0.5 824M:849M,869M:894M Cellular 850 MHz (band 5)\n"
    "cell.aws secondary cellular 0.5 1710M:1780M,2110M:2200M Cellular AWS (bands 4 and 66)\n"
    "cell.pcs secondary cellular 0.5 1850M:1915M,1930M:1995M Cellular PCS (bands 2 and 25)\n"
    "cell.2500 secondary cellular 0.5 2496M:2690M Cellular 2.5 GHz (band 41)\n"
    "cell.cbrs secondary cellular 0.5 3550M:3700M CBRS (band 48)\n"
    "cell.c_band secondary cellular 0.5 3700M:3980M Cellular C-band (n77)\n"
    "srd.315 secondary short_range_device 0.5 314.5M:315.5M 315 MHz key fobs and tire-pressure sensors\n"
    "srd.433 secondary short_range_device 0.5 433.05M:434.79M 433 MHz short-range devices and tire-pressure sensors\n"
    "ism.915 secondary short_range_device 0.5 902M:928M 915 MHz ISM, including toll tags and LoRa\n"
    "ism.2400 secondary short_range_device 0.5 2400M:2483.5M 2.4 GHz ISM, including Wi-Fi and Bluetooth\n"
    "ism.5800 secondary short_range_device 0.5 5725M:5850M 5.8 GHz U-NII-3 and ISM\n"
    "its.c_v2x secondary vehicle_telematics 0.5 5895M:5925M 5.9 GHz C-V2X vehicle communications\n"
    "gnss.l1 secondary satellite_navigation 0.5 1559M:1610M GNSS L1/E1/B1; detected energy indicates interference\n"
    "gnss.l2_l5 secondary satellite_navigation 0.5 1164M:1240M GNSS L5/E5 and L2; detected energy indicates interference\n"
    "# Background: fixed or wide-area emitters\n"
    "bcast.fm background broadcast 0.25 88M:108M FM broadcast\n"
    "bcast.tv_vhf background broadcast 0.25 174M:216M VHF high-band television\n"
    "bcast.tv_uhf background broadcast 0.25 470M:608M UHF television\n"
    "air.vhf background aviation 0.25 118M:137M Aeronautical VHF voice\n"
    "air.uat background aviation 0.25 977M:979M 978 MHz UAT\n"
    "air.mode_s background aviation 0.25 1087M:1093M 1090 MHz Mode S and ADS-B\n"
    "marine.vhf background marine 0.25 156M:162.025M Marine VHF\n"
    "wx.noaa background weather 0.25 162.4M:162.55M NOAA Weather Radio\n"
    "ham.2m background amateur 0.25 144M:148M Amateur 2 m\n"
    "ham.70cm background amateur 0.25 420M:450M Amateur 70 cm\n"
    "srd.frs_gmrs background land_mobile_radio 0.25 462.54M:462.73M,467.54M:467.73M FRS and GMRS personal radio\n";

[[nodiscard]] inline RegistryError load_default_pack(Registry& reg, std::uint32_t* error_line = nullptr) noexcept {
    return load_text(reg, DefaultPack, error_line);
}

// Absolute event band from a detection and its capture metadata.
[[nodiscard]] inline FrequencyRange event_band(const rf::signal::SpectralCandidate& d,
                                               const rf::signal::CaptureMetadata& m) noexcept {
    const double center = m.center_frequency_hz + double(d.center_offset_hz);
    const double half = double(d.bandwidth_hz) * 0.5;
    return FrequencyRange{center - half, center + half};
}

} // namespace rf::emitters
