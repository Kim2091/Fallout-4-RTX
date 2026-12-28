// Material table format 1: parser, layering, matcher. See material_table.h.
// Mirrors tools/material_table/table.py; keep the two in step (tests/material_table checks it).

#include "material_table.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace MaterialTable {

    const char* const kFlagNames[kFlagCount] = {
        "specflag", "specmap", "metal", "envmap", "dielectricenv", "alphatest", "alphablend", "decal",
        "twosided", "skinned", "emissive", "skin", "hair", "eye", "effect", "water", "glass", "terrain",
        "foliage",
    };

    uint32_t FlagFromName(const std::string& name) {
        for (int i = 0; i < kFlagCount; ++i) {
            if (name == kFlagNames[i]) return 1u << i;
        }
        return 0;
    }

    namespace {

        // The embedded base table: one string per line of data/materials/00-base.txt.
#include "material_table_data.inc"

        const char* const kFieldNames[detail::kFieldCount] = { "tex", "mat", "mesh", "shape", "root", "env", "any" };
        const char* const kNumCondNames[] = { "smooth", "speclevel", "gloss.p10", "gloss.p50" };
        constexpr float kFallbackRampSmooth = 0.95f;
        constexpr uint32_t kFallbackFxFlags = kFlagSkin | kFlagDecal | kFlagAlphaBlend | kFlagEffect | kFlagHair;

        // A content error: the file is rejected at this line.
        struct ParseError {
            int         line;
            std::string message;
        };
        // A value error inside one key; becomes a ParseError at the key's line.
        struct ValueError {
            std::string message;
        };

        std::string Lower(std::string s) {
            for (char& c : s) {
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
            }
            return s;
        }

        bool IsWs(char c) { return c == ' ' || c == '\t'; }

        std::string Strip(const std::string& s, const char* chars) {
            const size_t b = s.find_first_not_of(chars);
            if (b == std::string::npos) return std::string();
            const size_t e = s.find_last_not_of(chars);
            return s.substr(b, e - b + 1);
        }

        std::string StripWs(const std::string& s) { return Strip(s, " \t"); }

        std::vector<std::string> SplitWs(const std::string& s) {
            std::vector<std::string> out;
            size_t i = 0;
            while (i < s.size()) {
                while (i < s.size() && IsWs(s[i])) ++i;
                size_t j = i;
                while (j < s.size() && !IsWs(s[j])) ++j;
                if (j > i) out.push_back(s.substr(i, j - i));
                i = j;
            }
            return out;
        }

        bool StartsWith(const std::string& s, const std::string& p) {
            return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
        }

        bool EndsWith(const std::string& s, const std::string& p) {
            return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
        }

        bool IsDigit(char c) { return c >= '0' && c <= '9'; }

        // [a-z0-9][a-z0-9._-]*
        bool IsName(const std::string& s) {
            if (s.empty()) return false;
            for (size_t i = 0; i < s.size(); ++i) {
                const char c = s[i];
                const bool alnum = (c >= 'a' && c <= 'z') || IsDigit(c);
                if (!alnum && (i == 0 || (c != '.' && c != '_' && c != '-'))) return false;
            }
            return true;
        }

        // -?[0-9]+ ; the value is clamped to +-1e9 so it cannot overflow (callers range-check below that).
        bool ParseInt(const std::string& s, long long& out) {
            size_t i = 0;
            bool neg = false;
            if (i < s.size() && s[i] == '-') { neg = true; ++i; }
            if (i >= s.size()) return false;
            long long v = 0;
            for (; i < s.size(); ++i) {
                if (!IsDigit(s[i])) return false;
                if (v < 1000000000LL) v = v * 10 + (s[i] - '0');
            }
            if (v > 1000000000LL) v = 1000000000LL;
            out = neg ? -v : v;
            return true;
        }

        std::string Fmt3(float x) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.3f", static_cast<double>(x));
            return buf;
        }

        std::string FmtG(double x) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%g", x);
            return buf;
        }

        float Number(const std::string& tok, bool ranged, double lo, double hi, const std::string& what) {
            float v = 0.0f;
            if (!ParseNumber(tok, v)) throw ValueError{ "bad number \"" + tok + "\" for " + what };
            if (ranged && (v < static_cast<float>(lo) || v > static_cast<float>(hi))) {
                throw ValueError{ what + " " + tok + " out of range [" + FmtG(lo) + ", " + FmtG(hi) + "]" };
            }
            return v;
        }

        // Exactly n numbers in [lo, hi] (table.py _nums).
        std::vector<float> Numbers(const std::vector<std::string>& tok, size_t n, double lo, double hi,
                                   const std::string& key) {
            if (tok.size() != n) throw ValueError{ key + " takes " + std::to_string(n) + " numbers" };
            std::vector<float> out;
            for (const std::string& t : tok) out.push_back(Number(t, true, lo, hi, key));
            return out;
        }

        void SetRgb(float* dst, const std::vector<float>& v) {
            dst[0] = v[0];
            dst[1] = v[1];
            dst[2] = v[2];
        }

        // Parses one class key into v. Returns false if key is not a class key. Throws ValueError.
        bool SetClassKey(ClassValues& v, const std::string& key, const std::string& value) {
            const std::vector<std::string> tok = SplitWs(value);
            if (key == "coat") {
                const auto n = Numbers(tok, 2, 0, 1, key);
                v.hasCoat = true;
                v.coatWeight = n[0];
                v.coatRoughness = n[1];
            } else if (key == "ramp") {
                const auto n = Numbers(tok, 2, 0, 1, key);
                if (!(n[0] < n[1])) throw ValueError{ "ramp needs lo < hi" };
                v.hasRamp = true;
                v.rampMin = n[0];
                v.rampMax = n[1];
            } else if (key == "coat.noramp") {
                if (tok.size() == 1 && Lower(tok[0]) == "none") {
                    v.noRamp = ClassValues::NoRamp::Off;
                } else {
                    const auto n = Numbers(tok, 2, 0, 1, key);
                    v.noRamp = ClassValues::NoRamp::Values;
                    v.noRampWeight = n[0];
                    v.noRampRoughness = n[1];
                }
            } else if (key == "coat.ior") {
                v.hasCoatIor = true;
                v.coatIor = Numbers(tok, 1, 1, 3, key)[0];
            } else if (key == "coat.color") {
                v.hasCoatColor = true;
                SetRgb(v.coatColor, Numbers(tok, 3, 0, 1, key));
            } else if (key == "coat.darkening") {
                v.hasCoatDarkening = true;
                v.coatDarkening = Numbers(tok, 1, 0, 1, key)[0];
            } else if (key == "fuzz") {
                const auto n = Numbers(tok, 2, 0, 1, key);
                v.hasFuzz = true;
                v.fuzzWeight = n[0];
                v.fuzzRoughness = n[1];
            } else if (key == "fuzz.color") {
                if (!tok.empty() && Lower(tok[0]) == "albedo") {
                    const std::vector<std::string> rest(tok.begin() + 1, tok.end());
                    v.fuzzAlbedoMix = Numbers(rest, 1, 0, 1, "fuzz.color albedo")[0];
                    v.fuzzColorMode = ClassValues::FuzzColor::Albedo;
                } else {
                    SetRgb(v.fuzzColor, Numbers(tok, 3, 0, 1, key));
                    v.fuzzColorMode = ClassValues::FuzzColor::Rgb;
                }
            } else if (key == "diffuse.roughness") {
                v.hasDiffuseRoughness = true;
                v.diffuseRoughness = Numbers(tok, 1, 0, 1, key)[0];
            } else if (key == "specular") {
                const size_t n = tok.size();
                if (n != 1 && n != 2 && n != 4 && n != 5) throw ValueError{ "specular takes weight [ior] [r g b]" };
                v.specularWeight = Number(tok[0], true, 0, 1, "specular weight");
                v.hasSpecular = true;
                if (n == 2 || n == 5) {
                    v.specularIor = Number(tok[1], true, 1, 3, "specular ior");
                    v.hasSpecularIor = true;
                }
                if (n >= 4) {
                    for (int i = 0; i < 3; ++i) {
                        v.specularColor[i] = Number(tok[n - 3 + i], true, 0, 1, "specular color");
                    }
                    v.hasSpecularColor = true;
                }
            } else if (key == "metal.tint") {
                v.hasMetalTint = true;
                SetRgb(v.metalTint, Numbers(tok, 3, 0, 1, key));
            } else if (key == "film") {
                if (tok.size() != 1 && tok.size() != 2) throw ValueError{ "film takes 1 or 2 numbers" };
                for (const std::string& t : tok) Number(t, false, 0, 0, key);
                v.filmThickness = Number(tok[0], true, 0, 2000, "film thickness");
                v.hasFilm = true;
                if (tok.size() == 2) {
                    v.filmIor = Number(tok[1], true, 1, 3, "film ior");
                    v.hasFilmIor = true;
                }
            } else {
                return false;
            }
            return true;
        }

        int LineOf(const std::unordered_map<std::string, int>& lines, const char* key) {
            const auto it = lines.find(key);
            return it == lines.end() ? 0 : it->second;
        }

        // Section-end checks of a class or an inline [material] (table.py check_class).
        void CheckClass(const ClassValues& v, const std::unordered_map<std::string, int>& lines) {
            if (v.hasRamp && !v.hasCoat) throw ParseError{ LineOf(lines, "ramp"), "ramp without coat" };
            if (v.noRamp != ClassValues::NoRamp::Same && !v.hasRamp) {
                throw ParseError{ LineOf(lines, "coat.noramp"), "coat.noramp without ramp" };
            }
            for (const char* k : { "coat.ior", "coat.color", "coat.darkening" }) {
                if (lines.count(k) && !v.hasCoat) throw ParseError{ LineOf(lines, k), std::string(k) + " without coat" };
            }
            if (lines.count("fuzz.color") && !v.hasFuzz) {
                throw ParseError{ LineOf(lines, "fuzz.color"), "fuzz.color without fuzz" };
            }
        }

        detail::Pattern MakePattern(const std::string& normalized) {
            detail::Pattern p;
            p.text = normalized;
            std::string s = normalized;
            p.anchorStart = !s.empty() && s[0] == '^';
            if (p.anchorStart) s.erase(0, 1);
            p.anchorEnd = !s.empty() && s.back() == '$';
            if (p.anchorEnd) s.pop_back();
            size_t start = 0;
            for (;;) {
                const size_t star = s.find('*', start);
                if (star == std::string::npos) {
                    p.parts.push_back(s.substr(start));
                    break;
                }
                p.parts.push_back(s.substr(start, star - start));
                start = star + 1;
            }
            bool allEmpty = true;
            for (const std::string& part : p.parts) {
                if (!part.empty()) allEmpty = false;
            }
            if (allEmpty && !(p.anchorStart && p.anchorEnd && p.parts.size() == 1)) {
                throw ValueError{ "pattern \"" + normalized + "\" matches everything" };
            }
            return p;
        }

        void AddPatterns(std::vector<detail::Pattern>& dst, const std::string& value) {
            size_t added = 0;
            size_t start = 0;
            for (;;) {
                const size_t bar = value.find('|', start);
                const std::string item = StripWs(value.substr(start, bar == std::string::npos ? std::string::npos : bar - start));
                if (!item.empty()) {
                    dst.push_back(MakePattern(Normalize(item)));
                    ++added;
                }
                if (bar == std::string::npos) break;
                start = bar + 1;
            }
            if (added == 0) throw ValueError{ "empty pattern list" };
        }

        int FieldIndex(const std::string& key) {
            for (int i = 0; i < detail::kFieldCount; ++i) {
                if (key == kFieldNames[i]) return i;
            }
            return -1;
        }

        bool IsFallbackKey(const std::string& k) {
            return k == "gloss.coat" || k == "gloss.ramp" || k == "smooth.min" || k == "speclevel.min";
        }

    }  // namespace

    // ------------------------------------------------------------------------------------------ public helpers

    std::string Normalize(const std::string& s) {
        std::string out = Lower(s);
        std::replace(out.begin(), out.end(), '/', '\\');
        return out;
    }

    bool ParseNumber(const std::string& tok, float& out) {
        // -?([0-9]+\.?[0-9]*|\.[0-9]+)
        size_t i = 0;
        const size_t n = tok.size();
        if (i < n && tok[i] == '-') ++i;
        size_t before = 0, after = 0;
        bool dot = false;
        while (i < n && IsDigit(tok[i])) { ++i; ++before; }
        if (i < n && tok[i] == '.') {
            dot = true;
            ++i;
            while (i < n && IsDigit(tok[i])) { ++i; ++after; }
        }
        if (i != n || !(before > 0 || (dot && after > 0))) return false;
        // Decimal -> double -> float, as table.py's f32(float(tok)). from_chars ignores the locale.
        // It does not take "5." (a trailing dot), so the dot is dropped first.
        std::string t = tok;
        if (dot && after == 0) t.pop_back();
        double d = 0.0;
        const auto res = std::from_chars(t.data(), t.data() + t.size(), d);
        if (res.ec != std::errc() || res.ptr != t.data() + t.size()) return false;
        out = static_cast<float>(d);
        return true;
    }

    std::string FormatValues(const ClassValues& v) {
        std::vector<std::string> o;
        auto f2 = [](float a, float b) { return Fmt3(a) + "," + Fmt3(b); };
        auto f3 = [](const float* c) { return Fmt3(c[0]) + "," + Fmt3(c[1]) + "," + Fmt3(c[2]); };
        if (v.hasCoat) {
            o.push_back("coat=" + f2(v.coatWeight, v.coatRoughness));
            if (v.hasRamp) o.push_back("ramp=" + f2(v.rampMin, v.rampMax));
            if (v.noRamp == ClassValues::NoRamp::Off) o.push_back("noramp=none");
            else if (v.noRamp == ClassValues::NoRamp::Values) o.push_back("noramp=" + f2(v.noRampWeight, v.noRampRoughness));
            if (v.hasCoatIor) o.push_back("coat.ior=" + Fmt3(v.coatIor));
            if (v.hasCoatColor) o.push_back("coat.color=" + f3(v.coatColor));
            o.push_back("coat.darkening=" + Fmt3(v.hasCoatDarkening ? v.coatDarkening : 0.0f));
        }
        if (v.hasFuzz) {
            o.push_back("fuzz=" + f2(v.fuzzWeight, v.fuzzRoughness));
            if (v.fuzzColorMode == ClassValues::FuzzColor::Rgb) o.push_back("fuzz.color=" + f3(v.fuzzColor));
            if (v.fuzzColorMode == ClassValues::FuzzColor::Albedo) o.push_back("fuzz.color=albedo:" + Fmt3(v.fuzzAlbedoMix));
        }
        if (v.hasDiffuseRoughness) o.push_back("diffuse.roughness=" + Fmt3(v.diffuseRoughness));
        if (v.hasSpecular) {
            o.push_back("specular=" + Fmt3(v.specularWeight));
            if (v.hasSpecularIor) o.push_back("specular.ior=" + Fmt3(v.specularIor));
            if (v.hasSpecularColor) o.push_back("specular.color=" + f3(v.specularColor));
        }
        if (v.hasMetalTint) o.push_back("metal.tint=" + f3(v.metalTint));
        if (v.hasFilm) {
            o.push_back("film=" + Fmt3(v.filmThickness));
            if (v.hasFilmIor) o.push_back("film.ior=" + Fmt3(v.filmIor));
        }
        if (o.empty()) return "-";
        std::string s = o[0];
        for (size_t i = 1; i < o.size(); ++i) s += " " + o[i];
        return s;
    }

    std::string FormatResult(const Result& r) {
        std::string tag;
        switch (r.source) {
            case Source::Nothing:  tag = "-"; break;
            case Source::Material: tag = "material:" + r.name; break;
            case Source::Rule:     tag = "rule:" + r.name; break;
            case Source::Fallback: tag = "fallback:" + r.name; break;
        }
        const std::string cls = r.source == Source::Nothing ? std::string("-") : r.className;
        return tag + "\t" + cls + "\t" + FormatValues(r.values);
    }

    bool LoadResult::HasErrors() const {
        for (const Diagnostic& d : diagnostics) {
            if (d.error) return true;
        }
        return false;
    }

    const std::string& EmbeddedBaseText() {
        static const std::string text = [] {
            std::string s;
            const size_t n = sizeof(kEmbeddedBaseLines) / sizeof(kEmbeddedBaseLines[0]);
            for (size_t i = 0; i < n; ++i) {
                if (i) s += '\n';
                s += kEmbeddedBaseLines[i];
            }
            return s;
        }();
        return text;
    }

    // ------------------------------------------------------------------------------------------ matching

    namespace detail {

        bool Pattern::Match(const std::string& s) const {
            if (parts.size() == 1) {
                const std::string& t = parts[0];
                if (anchorStart && anchorEnd) return s == t;
                if (anchorStart) return StartsWith(s, t);
                if (anchorEnd) return EndsWith(s, t);
                return s.find(t) != std::string::npos;
            }
            const std::string& first = parts.front();
            const std::string& last = parts.back();
            size_t pos = 0;
            if (anchorStart) {
                if (!StartsWith(s, first)) return false;
                pos = first.size();
            } else {
                const size_t i = s.find(first);
                if (i == std::string::npos) return false;
                pos = i + first.size();
            }
            size_t end = s.size();
            if (anchorEnd) {
                if (s.size() - pos < last.size() || !EndsWith(s, last)) return false;
                end = s.size() - last.size();
            }
            for (size_t m = 1; m + 1 < parts.size(); ++m) {
                const std::string& mid = parts[m];
                const size_t i = s.find(mid, pos);
                if (i == std::string::npos || i + mid.size() > end) return false;
                pos = i + mid.size();
            }
            if (!anchorEnd) return s.find(last, pos) != std::string::npos;
            return true;
        }

    }  // namespace detail

    const ClassValues* Table::FindClass(const std::string& name) const {
        const auto it = classes_.find(name);
        return it == classes_.end() ? nullptr : &it->second.values;
    }

    bool Table::RuleMatches(const detail::Rule& r, const std::string* fields, const Query& q) const {
        for (int f = 0; f < detail::kFieldCount; ++f) {
            if (r.inc[f].empty()) continue;
            bool hit = false;
            for (const detail::Pattern& p : r.inc[f]) {
                if (p.Match(fields[f])) { hit = true; break; }
            }
            if (!hit) return false;
        }
        for (int f = 0; f < detail::kFieldCount; ++f) {
            for (const detail::Pattern& p : r.exc[f]) {
                if (p.Match(fields[f])) return false;
            }
        }
        for (const detail::Condition& c : r.when) {
            bool ok = false;
            if (c.flag) {
                ok = ((q.flags & c.flag) != 0) != c.negate;
            } else {
                float v = 0.0f;
                if (c.num == detail::kNumGlossP10 || c.num == detail::kNumGlossP50) {
                    if (!q.hasGloss) return false;   // unknown never satisfies, negated or not
                    v = c.num == detail::kNumGlossP10 ? q.glossP10 : q.glossP50;
                } else {
                    v = c.num == detail::kNumSmooth ? q.smoothness : q.specLevel;
                }
                const bool r2 = c.greaterEqual ? (v >= c.x) : (v < c.x);
                ok = r2 != c.negate;
            }
            if (!ok) return false;
        }
        return true;
    }

    const char* Table::FallbackClass(const Query& q) const {
        if (q.flags & kFallbackFxFlags) return "fb-none-fx";
        if (!(q.flags & kFlagSpecMap)) return "fb-none-nomap";
        if (!(q.flags & kFlagSpecFlag) || q.specLevel < fallback_.specLevelMin) return "fb-none-dull";
        if (q.flags & kFlagMetal) return "fb-none-metal";
        if (q.smoothness < fallback_.smoothMin) return "fb-rough";
        if (q.smoothness >= kFallbackRampSmooth) return "fb-ramp";
        return "fb-gloss";
    }

    static void FillFields(const Query& q, std::string* fields) {
        fields[detail::kFieldTex] = Normalize(q.tex);
        fields[detail::kFieldMat] = Normalize(q.mat);
        fields[detail::kFieldMesh] = Normalize(q.mesh);
        fields[detail::kFieldShape] = Normalize(q.shape);
        fields[detail::kFieldRoot] = Normalize(q.root);
        fields[detail::kFieldEnv] = Normalize(q.env);
        fields[detail::kFieldAny] = fields[detail::kFieldTex] + "|" + fields[detail::kFieldShape];
    }

    Result Table::Classify(const Query& q, bool useFallback) const {
        Result res;
        std::string fields[detail::kFieldCount];
        FillFields(q, fields);
        const std::string stableKey = Lower(q.stableKey);

        const detail::MaterialEntry* m = nullptr;
        if (!stableKey.empty()) {
            const auto it = materials_.find(stableKey);
            if (it != materials_.end()) m = &it->second;
        }
        if (!m && !fields[detail::kFieldTex].empty()) {
            const auto it = materials_.find(fields[detail::kFieldTex]);
            if (it != materials_.end()) m = &it->second;
        }
        if (m) {
            res.source = Source::Material;
            res.name = m->key;
            res.file = m->file;
            res.line = m->line;
            if (!m->cls.empty()) {
                res.className = m->cls;
                const ClassValues* v = FindClass(m->cls);
                if (v) res.values = *v;
            } else {
                res.className = "(inline)";
                res.values = m->values;
            }
            return res;
        }
        for (const detail::Rule& r : rules_) {
            if (!RuleMatches(r, fields, q)) continue;
            res.source = Source::Rule;
            res.name = r.name;
            res.className = r.cls;
            res.file = r.file;
            res.line = r.line;
            const ClassValues* v = FindClass(r.cls);
            if (v) res.values = *v;
            return res;
        }
        if (useFallback) {
            const char* fb = FallbackClass(q);
            res.source = Source::Fallback;
            res.name = fb;
            res.className = "-";
            const std::string s = fb;
            if (s == "fb-gloss" || s == "fb-ramp") res.values = fallbackValues_;
            return res;
        }
        res.className = "-";
        return res;
    }

    // ------------------------------------------------------------------------------------------ parsing

    namespace detail {

        struct ParsedFile {
            std::string                name;
            std::string                origin;
            int                        format = 0;
            bool                       tooNew = false;
            bool                       hasError = false;
            int                        errorLine = 0;
            std::string                errorMessage;
            std::vector<std::pair<std::string, int>> deletes;
            std::vector<ClassEntry>    classes;       // file order
            std::vector<Rule>          rules;         // file order
            std::vector<MaterialEntry> materials;     // file order
            std::vector<std::pair<std::string, float>> fallbackScalars;
            bool                       hasGlossCoat = false, hasGlossRamp = false;
            float                      glossCoat[2] = { 0, 0 }, glossRamp[2] = { 0, 0 };

            bool HasClass(const std::string& n) const {
                for (const ClassEntry& c : classes) {
                    if (c.name == n) return true;
                }
                return false;
            }
        };

        class Builder {
        public:
            static ParsedFile Parse(const std::string& name, const std::string& text, const std::string& origin);
            static LoadResult BuildParsed(std::vector<ParsedFile> files);

        private:
            enum class Kind { None, Class, Rule, Material, Fallback };
            static void ParseInto(ParsedFile& pf, const std::string& text);
            static void Close(ParsedFile& pf, Kind kind);
        };

        void Builder::Close(ParsedFile& pf, Kind kind) {
            switch (kind) {
                case Kind::None:
                case Kind::Fallback:
                    return;
                case Kind::Class: {
                    const ClassEntry& c = pf.classes.back();
                    if (c.name == "none" && !c.values.Empty()) throw ParseError{ c.line, "class none cannot have values" };
                    CheckClass(c.values, c.keyLines);
                    return;
                }
                case Kind::Rule: {
                    const Rule& r = pf.rules.back();
                    if (r.cls.empty()) throw ParseError{ r.line, "rule " + r.name + " has no class" };
                    if (!r.hasInclude && r.when.empty()) {
                        throw ParseError{ r.line, "rule " + r.name + " has no tex, mat, mesh, shape, any or when" };
                    }
                    return;
                }
                case Kind::Material: {
                    const MaterialEntry& m = pf.materials.back();
                    if (m.cls.empty() && m.values.Empty()) {
                        throw ParseError{ m.line, "material " + m.key + " needs a class or values" };
                    }
                    if (!m.cls.empty() && !m.values.Empty()) {
                        throw ParseError{ m.classLine, "material " + m.key + " has a class and values" };
                    }
                    CheckClass(m.values, m.keyLines);
                    return;
                }
            }
        }

        void Builder::ParseInto(ParsedFile& pf, const std::string& textIn) {
            std::string text = textIn;
            if (StartsWith(text, "\xEF\xBB\xBF")) text.erase(0, 3);
            Kind kind = Kind::None;
            // (kind, name) -> first line, for duplicates within the file
            std::unordered_map<std::string, int> seen;

            int lineno = 0;
            size_t start = 0;
            bool more = true;
            while (more) {
                const size_t nl = text.find('\n', start);
                std::string line;
                if (nl == std::string::npos) {
                    line = text.substr(start);
                    more = false;
                } else {
                    line = text.substr(start, nl - start);
                    start = nl + 1;
                }
                ++lineno;
                const size_t cmt = line.find_first_of(";#");
                if (cmt != std::string::npos) line.erase(cmt);
                line = Strip(line, " \t\r");
                if (line.empty()) continue;

                if (line[0] == '[') {
                    if (pf.format == 0) {
                        throw ParseError{ lineno, "missing \"format = " + std::to_string(kFormat) + "\" line before the first section" };
                    }
                    if (line.back() != ']') throw ParseError{ lineno, "section header without \"]\"" };
                    const std::string inner = StripWs(line.substr(1, line.size() - 2));
                    size_t sp = std::string::npos;
                    for (size_t i = 0; i < inner.size(); ++i) {
                        if (IsWs(inner[i])) { sp = i; break; }
                    }
                    const std::string sectionKind = Lower(sp == std::string::npos ? inner : inner.substr(0, sp));
                    std::string sname = sp == std::string::npos ? std::string() : StripWs(inner.substr(sp));
                    Close(pf, kind);
                    kind = Kind::None;
                    if (sectionKind == "class" || sectionKind == "rule") {
                        sname = Lower(sname);
                        if (!IsName(sname)) throw ParseError{ lineno, "bad " + sectionKind + " name \"" + sname + "\"" };
                    } else if (sectionKind == "material") {
                        sname = Normalize(sname);
                        if (sname.empty()) throw ParseError{ lineno, "material section without a key" };
                    } else if (sectionKind == "fallback") {
                        if (!sname.empty()) throw ParseError{ lineno, "[fallback] takes no name" };
                    } else {
                        throw ParseError{ lineno, "unknown section [" + sectionKind + "]" };
                    }
                    const std::string seenKey = sectionKind + "\n" + sname;
                    const auto dup = seen.find(seenKey);
                    if (dup != seen.end()) {
                        throw ParseError{ lineno, "duplicate section [" + sectionKind + (sname.empty() ? "" : " " + sname) +
                                                  "] (first at line " + std::to_string(dup->second) + ")" };
                    }
                    seen.emplace(seenKey, lineno);
                    if (sectionKind == "class") {
                        ClassEntry c;
                        c.name = sname;
                        c.file = pf.name;
                        c.line = lineno;
                        pf.classes.push_back(std::move(c));
                        kind = Kind::Class;
                    } else if (sectionKind == "rule") {
                        Rule r;
                        r.name = sname;
                        r.file = pf.name;
                        r.line = lineno;
                        pf.rules.push_back(std::move(r));
                        kind = Kind::Rule;
                    } else if (sectionKind == "material") {
                        MaterialEntry m;
                        m.key = sname;
                        m.file = pf.name;
                        m.line = lineno;
                        pf.materials.push_back(std::move(m));
                        kind = Kind::Material;
                    } else {
                        kind = Kind::Fallback;
                    }
                    continue;
                }

                const size_t eq = line.find('=');
                if (eq == std::string::npos) throw ParseError{ lineno, "expected \"key = value\"" };
                const std::string key = Lower(StripWs(line.substr(0, eq)));
                const std::string value = StripWs(line.substr(eq + 1));
                if (pf.format == 0) {
                    if (key != "format") {
                        throw ParseError{ lineno, "missing \"format = " + std::to_string(kFormat) + "\" line before \"" + key + "\"" };
                    }
                    long long f = 0;
                    if (!ParseInt(value, f) || f < 1) throw ParseError{ lineno, "bad format \"" + value + "\"" };
                    pf.format = static_cast<int>(f);
                    if (pf.format > kFormat) {
                        pf.tooNew = true;
                        throw ParseError{ lineno, "format " + std::to_string(pf.format) + " is newer than this reader (" +
                                                  std::to_string(kFormat) + ")" };
                    }
                    continue;
                }
                if (value.empty()) throw ParseError{ lineno, "key \"" + key + "\" without a value" };
                try {
                    if (kind == Kind::None) {
                        if (key == "delete") {
                            const std::string n = Lower(value);
                            if (!IsName(n)) throw ValueError{ "bad rule name \"" + value + "\"" };
                            pf.deletes.emplace_back(n, lineno);
                        } else if (key == "format") {
                            throw ValueError{ "second format line" };
                        } else {
                            throw ValueError{ "unknown key \"" + key + "\" outside a section" };
                        }
                    } else if (kind == Kind::Class || kind == Kind::Material) {
                        ClassValues* values = nullptr;
                        std::unordered_map<std::string, int>* keyLines = nullptr;
                        if (kind == Kind::Class) {
                            values = &pf.classes.back().values;
                            keyLines = &pf.classes.back().keyLines;
                        } else {
                            values = &pf.materials.back().values;
                            keyLines = &pf.materials.back().keyLines;
                        }
                        if (kind == Kind::Material && key == "class") {
                            MaterialEntry& m = pf.materials.back();
                            if (!m.cls.empty()) throw ValueError{ "duplicate key \"class\"" };
                            const std::string n = Lower(value);
                            if (!IsName(n)) throw ValueError{ "bad class name \"" + value + "\"" };
                            m.cls = n;
                            m.classLine = lineno;
                        } else {
                            if (keyLines->count(key)) throw ValueError{ "duplicate key \"" + key + "\"" };
                            if (!SetClassKey(*values, key, value)) {
                                throw ValueError{ "unknown key \"" + key + "\" in [" +
                                                  (kind == Kind::Class ? "class" : "material") + "]" };
                            }
                            (*keyLines)[key] = lineno;
                        }
                    } else if (kind == Kind::Rule) {
                        Rule& r = pf.rules.back();
                        const int field = FieldIndex(key);
                        const int notField = StartsWith(key, "not.") ? FieldIndex(key.substr(4)) : -1;
                        if (key == "class") {
                            if (!r.cls.empty()) throw ValueError{ "duplicate key \"class\"" };
                            const std::string n = Lower(value);
                            if (!IsName(n)) throw ValueError{ "bad class name \"" + value + "\"" };
                            r.cls = n;
                            r.classLine = lineno;
                        } else if (field >= 0) {
                            AddPatterns(r.inc[field], value);
                            r.hasInclude = true;
                        } else if (notField >= 0) {
                            AddPatterns(r.exc[notField], value);
                        } else if (key == "when") {
                            for (const std::string& t : SplitWs(Lower(value))) {
                                Condition c;
                                c.negate = !t.empty() && t[0] == '!';
                                const std::string b = c.negate ? t.substr(1) : t;
                                c.flag = FlagFromName(b);
                                if (c.flag) {
                                    r.when.push_back(c);
                                    continue;
                                }
                                bool known = false;
                                for (int i = 0; i < 4 && !known; ++i) {
                                    const std::string nm = kNumCondNames[i];
                                    if (!StartsWith(b, nm)) continue;
                                    const std::string rest = b.substr(nm.size());
                                    std::string x;
                                    if (StartsWith(rest, ">=")) {
                                        c.greaterEqual = true;
                                        x = rest.substr(2);
                                    } else if (StartsWith(rest, "<")) {
                                        c.greaterEqual = false;
                                        x = rest.substr(1);
                                    } else {
                                        continue;
                                    }
                                    c.num = i;
                                    c.x = Number(x, false, 0, 0, std::string("condition ") + nm);
                                    known = true;
                                }
                                if (!known) throw ValueError{ "unknown condition \"" + t + "\"" };
                                r.when.push_back(c);
                            }
                        } else if (key == "priority") {
                            if (r.hasPriority) throw ValueError{ "duplicate key \"priority\"" };
                            long long p = 0;
                            if (!ParseInt(value, p) || p < -1000 || p > 1000) {
                                throw ValueError{ "bad priority \"" + value + "\" (integer -1000..1000)" };
                            }
                            r.priority = static_cast<int>(p);
                            r.hasPriority = true;
                        } else {
                            throw ValueError{ "unknown key \"" + key + "\" in [rule]" };
                        }
                    } else {   // fallback
                        if (!IsFallbackKey(key)) throw ValueError{ "unknown key \"" + key + "\" in [fallback]" };
                        bool dup = (key == "gloss.coat" && pf.hasGlossCoat) || (key == "gloss.ramp" && pf.hasGlossRamp);
                        for (const auto& s : pf.fallbackScalars) {
                            if (s.first == key) dup = true;
                        }
                        if (dup) throw ValueError{ "duplicate key \"" + key + "\"" };
                        const std::vector<std::string> tok = SplitWs(value);
                        if (key == "gloss.coat" || key == "gloss.ramp") {
                            const auto n = Numbers(tok, 2, 0, 1, key);
                            if (key == "gloss.ramp" && !(n[0] < n[1])) throw ValueError{ "gloss.ramp needs lo < hi" };
                            float* dst = key == "gloss.coat" ? pf.glossCoat : pf.glossRamp;
                            dst[0] = n[0];
                            dst[1] = n[1];
                            (key == "gloss.coat" ? pf.hasGlossCoat : pf.hasGlossRamp) = true;
                        } else {
                            pf.fallbackScalars.emplace_back(key, Numbers(tok, 1, 0, 1, key)[0]);
                        }
                    }
                } catch (const ValueError& e) {
                    throw ParseError{ lineno, e.message };
                }
            }
            if (pf.format == 0) {
                throw ParseError{ lineno ? lineno : 1, "missing \"format = " + std::to_string(kFormat) + "\" line" };
            }
            Close(pf, kind);
        }

        ParsedFile Builder::Parse(const std::string& name, const std::string& text, const std::string& origin) {
            ParsedFile pf;
            pf.name = name;
            pf.origin = origin;
            try {
                ParseInto(pf, text);
            } catch (const ParseError& e) {
                pf.hasError = true;
                pf.errorLine = e.line;
                pf.errorMessage = e.message;
            }
            return pf;
        }

        LoadResult Builder::BuildParsed(std::vector<ParsedFile> files) {
            LoadResult out;
            for (const ParsedFile& p : files) {
                if (p.hasError) out.diagnostics.push_back({ p.name, p.errorLine, p.errorMessage, true });
            }
            std::vector<ParsedFile*> acc;
            for (ParsedFile& p : files) {
                if (!p.hasError) acc.push_back(&p);
            }
            // A rule or override that names a class no accepted file defines rejects its file; repeat until stable.
            for (;;) {
                std::unordered_set<std::string> names{ "none" };
                for (const ParsedFile* p : acc) {
                    for (const ClassEntry& c : p->classes) names.insert(c.name);
                }
                bool any = false;
                for (ParsedFile* p : acc) {
                    for (const Rule& r : p->rules) {
                        if (!names.count(r.cls)) {
                            p->hasError = true;
                            p->errorLine = r.classLine;
                            p->errorMessage = "unknown class \"" + r.cls + "\"";
                            break;
                        }
                    }
                    if (!p->hasError) {
                        for (const MaterialEntry& m : p->materials) {
                            if (!m.cls.empty() && !names.count(m.cls)) {
                                p->hasError = true;
                                p->errorLine = m.classLine;
                                p->errorMessage = "unknown class \"" + m.cls + "\"";
                                break;
                            }
                        }
                    }
                    if (p->hasError) {
                        out.diagnostics.push_back({ p->name, p->errorLine, p->errorMessage, true });
                        any = true;
                    }
                }
                if (!any) break;
                acc.erase(std::remove_if(acc.begin(), acc.end(), [](const ParsedFile* p) { return p->hasError; }),
                          acc.end());
            }

            auto table = std::make_shared<Table>();
            {
                ClassEntry none;
                none.name = "none";
                none.file = "built-in";
                table->classes_.emplace("none", std::move(none));
            }
            struct Entry {
                int  priority;
                int  layer;
                int  index;
                Rule rule;
            };
            std::vector<Entry> entries;
            int layer = 0;
            for (ParsedFile* p : acc) {
                for (const auto& d : p->deletes) {
                    const auto before = entries.size();
                    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                                 [&](const Entry& e) { return e.rule.name == d.first; }),
                                  entries.end());
                    if (entries.size() == before) {
                        out.diagnostics.push_back({ p->name, d.second, "delete: no rule \"" + d.first + "\" in an earlier file", false });
                    }
                }
                for (const ClassEntry& c : p->classes) table->classes_[c.name] = c;
                int index = 0;
                for (const Rule& r : p->rules) {
                    bool replaced = false;
                    for (Entry& e : entries) {
                        if (e.rule.name == r.name) {   // whole-section replacement, in the original place
                            e.priority = r.priority;
                            e.rule = r;
                            replaced = true;
                            break;
                        }
                    }
                    if (!replaced) entries.push_back(Entry{ r.priority, layer, index, r });
                    ++index;
                }
                for (const MaterialEntry& m : p->materials) table->materials_[m.key] = m;
                if (p->hasGlossCoat) {
                    table->fallback_.glossCoat[0] = p->glossCoat[0];
                    table->fallback_.glossCoat[1] = p->glossCoat[1];
                }
                if (p->hasGlossRamp) {
                    table->fallback_.glossRamp[0] = p->glossRamp[0];
                    table->fallback_.glossRamp[1] = p->glossRamp[1];
                }
                for (const auto& s : p->fallbackScalars) {
                    if (s.first == "smooth.min") table->fallback_.smoothMin = s.second;
                    if (s.first == "speclevel.min") table->fallback_.specLevelMin = s.second;
                }
                FileInfo fi;
                fi.name = p->name;
                fi.origin = p->origin;
                fi.rules = static_cast<int>(p->rules.size());
                fi.classes = static_cast<int>(p->classes.size());
                fi.materials = static_cast<int>(p->materials.size());
                table->files_.push_back(fi);
                ++layer;
            }
            std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
                if (a.priority != b.priority) return a.priority > b.priority;
                if (a.layer != b.layer) return a.layer > b.layer;
                return a.index < b.index;
            });
            for (Entry& e : entries) table->rules_.push_back(std::move(e.rule));

            ClassValues& fv = table->fallbackValues_;
            fv.hasCoat = true;
            fv.coatWeight = table->fallback_.glossCoat[0];
            fv.coatRoughness = table->fallback_.glossCoat[1];
            fv.hasRamp = true;
            fv.rampMin = table->fallback_.glossRamp[0];
            fv.rampMax = table->fallback_.glossRamp[1];
            fv.noRamp = ClassValues::NoRamp::Off;

            out.table = std::move(table);
            return out;
        }

    }  // namespace detail

    LoadResult Build(const std::vector<SourceFile>& files) {
        std::vector<detail::ParsedFile> parsed;
        parsed.reserve(files.size());
        for (const SourceFile& f : files) parsed.push_back(detail::Builder::Parse(f.name, f.text, f.origin));
        return detail::Builder::BuildParsed(std::move(parsed));
    }

    LoadResult LoadFolder(const std::filesystem::path& folder) {
        const std::string kBaseName = "00-base.txt";
        std::vector<std::pair<std::string, std::filesystem::path>> found;   // (lower-case name, path)
        std::vector<Diagnostic> notes;
        std::error_code ec;
        std::filesystem::directory_iterator it(folder, ec);
        const std::filesystem::directory_iterator end;
        if (ec) {
            notes.push_back({ folder.u8string(), 0, "cannot read the folder: " + ec.message(), false });
        }
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code ec2;
            if (!it->is_regular_file(ec2)) continue;
            const std::string name = it->path().filename().u8string();
            if (!EndsWith(Lower(name), ".txt")) continue;
            found.emplace_back(Lower(name), it->path());
        }
        std::stable_sort(found.begin(), found.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });

        std::vector<detail::ParsedFile> parsed;
        bool haveBase = false;
        bool usedEmbedded = false;
        for (const auto& f : found) {
            const std::string name = f.second.filename().u8string();
            std::ifstream in(f.second, std::ios::binary);
            if (!in) {
                notes.push_back({ name, 0, "cannot open the file", true });
                continue;
            }
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            detail::ParsedFile pf = detail::Builder::Parse(name, text, "file");
            if (f.first == kBaseName) {
                haveBase = true;
                if (pf.hasError) {
                    // Keep the reason (malformed or too new), then let the embedded copy stand in for it.
                    notes.push_back({ name, pf.errorLine, pf.errorMessage, true });
                    notes.push_back({ name, 0, "using the embedded base table instead", false });
                    pf = detail::Builder::Parse(kBaseName + " (embedded)", EmbeddedBaseText(), "embedded");
                    usedEmbedded = true;
                }
            }
            parsed.push_back(std::move(pf));
        }
        if (!haveBase) {
            notes.push_back({ kBaseName, 0, "missing; using the embedded base table", false });
            // Insert where 00-base.txt sorts among the files read.
            size_t at = 0;
            for (const detail::ParsedFile& p : parsed) {
                if (Lower(p.name) < kBaseName) ++at;
            }
            parsed.insert(parsed.begin() + static_cast<std::ptrdiff_t>(at),
                          detail::Builder::Parse(kBaseName + " (embedded)", EmbeddedBaseText(), "embedded"));
            usedEmbedded = true;
        }
        LoadResult res = detail::Builder::BuildParsed(std::move(parsed));
        // The base's own error is already in notes (its stand-in parsed fine); file errors follow.
        notes.insert(notes.end(), res.diagnostics.begin(), res.diagnostics.end());
        res.diagnostics = std::move(notes);
        res.embeddedBase = usedEmbedded;
        return res;
    }

}  // namespace MaterialTable
