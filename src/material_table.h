#pragma once

// ---------------------------------------------------------------------------
// Material table (format 1): which OpenPBR layers (coat, fuzz, ...) a lit
// material gets, from data files the user and mod authors can edit.
//
// Files: every *.txt in Data\FO4Remix\Materials\, read in ascending file-name
// order (00-base.txt ships; 10-dlc.txt, 50-<mod>.txt, 90-user.txt). A later
// file may redefine a class or a rule by name, delete a rule, and its rules
// are tried before an earlier file's. A copy of data/materials/00-base.txt is
// embedded (material_table_data.inc, tools/material_table/gen_inc.py) and used
// when 00-base.txt is missing, malformed or newer than this reader.
//
// Format, precedence and matching: MATERIAL-TABLE-PLAN.md 2.3-2.5 and
// docs/material-table.md. tools/material_table/table.py is the reference this
// file mirrors; tests/material_table checks both give the same results.
//
// Standalone: C++17 standard library only, no game or Remix types, no logging
// (diagnostics are returned). The table is immutable once built, so one
// shared_ptr<const Table> can be read from any thread.
// ---------------------------------------------------------------------------

#include "material_class.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace MaterialTable {

    constexpr int kFormat = 1;   // the newest "format = N" this reader understands

    // Engine facts a 'when' condition can test (MATERIAL-TABLE-PLAN.md 2.4). Bit order = the names in
    // kFlagNames (and table.py FLAG_NAMES).
    enum Flag : uint32_t {
        kFlagSpecFlag      = 1u << 0,    // SLSF1 Specular
        kFlagSpecMap       = 1u << 1,    // a real _s map is bound
        kFlagMetal         = 1u << 2,    // non-dielectric envmap leaf, SpecMetal or metallic constant > 0
        kFlagEnvmap        = 1u << 3,
        kFlagDielectricEnv = 1u << 4,    // envmap with a *_Dielectric cubemap
        kFlagAlphaTest     = 1u << 5,
        kFlagAlphaBlend    = 1u << 6,
        kFlagDecal         = 1u << 7,
        kFlagTwoSided      = 1u << 8,
        kFlagSkinned       = 1u << 9,
        kFlagEmissive      = 1u << 10,
        kFlagSkin          = 1u << 11,
        kFlagHair          = 1u << 12,
        kFlagEye           = 1u << 13,
        kFlagEffect        = 1u << 14,
        kFlagWater         = 1u << 15,
        kFlagGlass         = 1u << 16,
        kFlagTerrain       = 1u << 17,
        kFlagFoliage       = 1u << 18,
    };
    constexpr int kFlagCount = 19;
    extern const char* const kFlagNames[kFlagCount];

    // Returns the flag bit for a condition name ("specflag", ...), or 0.
    uint32_t FlagFromName(const std::string& name);

    // What the resolver knows about a material. Strings in any case, '/' or '\'.
    struct Query {
        std::string tex;         // diffuse texture path
        std::string mat;         // BGSM/BGEM path (the shader property's name), "" if none
        std::string mesh;        // model path of the placed object, "" if unknown
        std::string shape;       // shape name
        std::string stableKey;   // "mat_<16 hex>", "" if none
        std::string root;        // the material's template ("template/MetalTemplate_Wet.bgsm"), "" if none
        std::string env;         // environment map texture, "" if none
        float       smoothness = 1.0f;   // fSmoothness
        float       specLevel = 1.0f;    // fSpecularColorScale x max(kSpecularColor)
        uint32_t    flags = 0;           // Flag bits
        bool        hasGloss = false;    // _s map statistics known (WP-T7)
        float       glossP10 = 0.0f;
        float       glossP50 = 0.0f;
    };

    enum class Source : uint8_t {
        Nothing,    // no override, no rule, fallback off
        Material,   // a [material] override (stable key or exact diffuse path)
        Rule,       // a [rule]
        Fallback,   // the engine-data fallback classifier
    };

    struct Result {
        Source      source = Source::Nothing;
        std::string name;        // rule name, material key or fallback class ("fb-gloss", ...)
        std::string className;   // class name; "(inline)" for an override with its own values; "-" otherwise
        std::string file;        // file of the deciding section ("" for the fallback)
        int         line = 0;    // its header line (0 for the fallback)
        ClassValues values;
    };

    struct Diagnostic {
        std::string file;
        int         line = 0;    // 1-based; 0 = the file as a whole
        std::string message;
        bool        error = true;   // false: a warning or a note (the file was used)
    };

    struct FileInfo {
        std::string name;        // file name
        std::string origin;      // "file" or "embedded"
        int         rules = 0;
        int         classes = 0;
        int         materials = 0;
    };

    namespace detail {
        enum Field : int { kFieldTex, kFieldMat, kFieldMesh, kFieldShape, kFieldRoot, kFieldEnv, kFieldAny, kFieldCount };

        // Case-insensitive substring after '/' -> '\'; '*' = any run; leading '^' / trailing '$' anchor.
        struct Pattern {
            std::string              text;
            bool                     anchorStart = false;
            bool                     anchorEnd = false;
            std::vector<std::string> parts;   // text split on '*'
            bool Match(const std::string& s) const;
        };

        enum NumCond : int { kNumSmooth, kNumSpecLevel, kNumGlossP10, kNumGlossP50 };

        struct Condition {
            bool     negate = false;
            uint32_t flag = 0;      // a flag condition when non-zero
            int      num = -1;      // NumCond otherwise
            bool     greaterEqual = true;   // ">=" (else "<")
            float    x = 0.0f;
        };

        struct Rule {
            std::string            name;
            std::string            cls;
            std::string            file;
            int                    line = 0;
            int                    classLine = 0;
            std::vector<Pattern>   inc[kFieldCount];
            std::vector<Pattern>   exc[kFieldCount];
            std::vector<Condition> when;
            int                    priority = 0;
            bool                   hasPriority = false;
            bool                   hasInclude = false;
        };

        struct MaterialEntry {
            std::string                  key;
            std::string                  cls;   // "" = inline values
            std::string                  file;
            int                          line = 0;
            int                          classLine = 0;
            ClassValues                  values;
            std::unordered_map<std::string, int> keyLines;
        };

        struct ClassEntry {
            std::string                  name;
            std::string                  file;
            int                          line = 0;
            ClassValues                  values;
            std::unordered_map<std::string, int> keyLines;
        };

        struct FallbackParams {
            float glossCoat[2] = { 0.25f, 0.20f };
            float glossRamp[2] = { 0.25f, 0.45f };
            float smoothMin = 0.70f;
            float specLevelMin = 0.30f;
        };

        class Builder;
    }  // namespace detail

    class Table {
    public:
        // Precedence (after the resolver's hard exclusions): [material] by stable key, then by exact
        // diffuse path; rules in order; the fallback classifier if useFallback; nothing.
        Result Classify(const Query& q, bool useFallback) const;

        // The fallback class of a query: fb-none-fx, fb-none-nomap, fb-none-dull, fb-none-metal, fb-rough,
        // fb-gloss or fb-ramp (FALLBACK.md). Only fb-gloss and fb-ramp carry values.
        const char* FallbackClass(const Query& q) const;

        const ClassValues* FindClass(const std::string& name) const;   // name in lower case
        const std::vector<FileInfo>& Files() const { return files_; }
        size_t RuleCount() const { return rules_.size(); }
        size_t ClassCount() const { return classes_.size(); }
        size_t MaterialCount() const { return materials_.size(); }

    private:
        friend class detail::Builder;
        bool RuleMatches(const detail::Rule& r, const std::string* fields, const Query& q) const;

        std::unordered_map<std::string, detail::ClassEntry>    classes_;
        std::vector<detail::Rule>                               rules_;       // in match order
        std::unordered_map<std::string, detail::MaterialEntry> materials_;
        detail::FallbackParams                                  fallback_;
        ClassValues                                             fallbackValues_;
        std::vector<FileInfo>                                   files_;
    };

    struct SourceFile {
        std::string name;     // shown in diagnostics
        std::string text;     // file bytes
        std::string origin = "file";
    };

    struct LoadResult {
        std::shared_ptr<const Table> table;          // never null (empty table if nothing loaded)
        std::vector<Diagnostic>      diagnostics;    // errors (that file was skipped whole) and warnings
        bool                         embeddedBase = false;   // the embedded copy stood in for 00-base.txt
        bool HasErrors() const;
    };

    // Parses and layers the files in the order given. A file with an error is skipped whole.
    LoadResult Build(const std::vector<SourceFile>& files);

    // Reads every *.txt in the folder (ascending lower-case name). The embedded base table stands in for
    // 00-base.txt when that file is missing, malformed or too new (the reason is in the diagnostics).
    LoadResult LoadFolder(const std::filesystem::path& folder);

    // The embedded copy of data/materials/00-base.txt.
    const std::string& EmbeddedBaseText();

    // Lower case (ASCII A-Z only) and '/' -> '\'.
    std::string Normalize(const std::string& s);

    // Strict decimal number: -?(digits[.digits]|.digits), no exponent, no '+'. Rounds like table.py.
    bool ParseNumber(const std::string& token, float& out);

    // Canonical text of a class's values (identical to table.py Values.format); "-" when empty.
    std::string FormatValues(const ClassValues& v);

    // "<tag>\t<class>\t<values>", tag = "rule:<name>", "material:<key>", "fallback:<fb class>" or "-"
    // (identical to table.py Result.format). The parity test compares these lines.
    std::string FormatResult(const Result& r);

}  // namespace MaterialTable
