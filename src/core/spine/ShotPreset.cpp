/*
 * ShotPreset.cpp — shot composition data model + persistence.
 */

#include "spine/ShotPreset.h"

#include "PathUtils.h"
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

// ─── Minimal JSON helpers ───────────────────────────────────────────────────
// We use a lightweight approach: manual JSON writing + minimal parsing.
// This avoids pulling in a JSON library dependency.  For reading, we use
// a simple key-value scanner that handles the flat / nested structure
// our presets need.

namespace {

// Map an "Ark Ranger" character name to the canonical spine name where the
// colour comes FIRST ("Black Ark Ranger", "Red Ark Ranger", "Blue Ark Ranger").
// Scripts sometimes write the colour on the other side ("Ark Ranger Black"),
// which otherwise fails to resolve to any shot. Detection is case-insensitive;
// any name containing "ark ranger" plus one of the three colours (in any
// position) is rewritten to the canonical form. Other names pass through
// unchanged.
std::string normalizeArkRangerName(const std::string& name)
{
    auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(::tolower(c)); });
        return s;
    };
    const std::string low = lower(name);
    if (low.find("ark ranger") == std::string::npos)
        return name;

    static const std::pair<const char*, const char*> kColors[] = {
        {"black", "Black Ark Ranger"},
        {"red",   "Red Ark Ranger"},
        {"blue",  "Blue Ark Ranger"},
    };
    for (const auto& [needle, canonical] : kColors) {
        if (low.find(needle) != std::string::npos)
            return canonical;
    }
    return name;
}

// Other names scripts use for a character who keeps their own name on
// screen. An alias (_aliases.json) would rename the character everywhere;
// these only let a line under the extra name find the character's shots.
// Case-insensitive; other names pass through unchanged.
std::string normalizeExtraName(const std::string& name)
{
    static const std::pair<const char*, const char*> kExtraNames[] = {
        {"maria", "Doctor Maria"},
        {"k2f", "K2F"},            // imported speaker labels are title-cased ("K2f")
        {"mirror", "Red Shoes"},   // same character, same spine model
    };
    std::string low = name;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(::tolower(c)); });
    for (const auto& [extra, canonical] : kExtraNames) {
        if (low == extra)
            return canonical;
    }
    return name;
}

// Escape a string for JSON output
std::string jsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:   out += c;      break;
        }
    }
    return out;
}

// ─── Tiny JSON tokenizer / parser (read-only) ──────────────────────────────
// Supports: objects, arrays, strings, numbers, booleans, null

enum class JTok { LBrace, RBrace, LBracket, RBracket, Colon, Comma,
                  String, Number, True, False, Null, End, Error };

struct JLexer {
    const char* p;
    const char* end;
    std::string sval;
    double      nval = 0;

    explicit JLexer(const std::string& src) : p(src.data()), end(p + src.size()) {}

    void skipWS() { while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p; }

    JTok next() {
        skipWS();
        if (p >= end) return JTok::End;
        char c = *p++;
        switch (c) {
        case '{': return JTok::LBrace;
        case '}': return JTok::RBrace;
        case '[': return JTok::LBracket;
        case ']': return JTok::RBracket;
        case ':': return JTok::Colon;
        case ',': return JTok::Comma;
        case '"': {
            sval.clear();
            while (p < end && *p != '"') {
                if (*p == '\\' && p + 1 < end) {
                    ++p;
                    switch (*p) {
                    case '"':  sval += '"';  break;
                    case '\\': sval += '\\'; break;
                    case 'n':  sval += '\n'; break;
                    case 'r':  sval += '\r'; break;
                    case 't':  sval += '\t'; break;
                    default:   sval += *p;   break;
                    }
                } else {
                    sval += *p;
                }
                ++p;
            }
            if (p == end) return JTok::Error;
            ++p;
            return JTok::String;
        }
        case 't':
            if (p + 2 < end && p[0] == 'r' && p[1] == 'u' && p[2] == 'e') { p += 3; return JTok::True; }
            return JTok::Error;
        case 'f':
            if (p + 3 < end && p[0] == 'a' && p[1] == 'l' && p[2] == 's' && p[3] == 'e') { p += 4; return JTok::False; }
            return JTok::Error;
        case 'n':
            if (p + 2 < end && p[0] == 'u' && p[1] == 'l' && p[2] == 'l') { p += 3; return JTok::Null; }
            return JTok::Error;
        default:
            if (c == '-' || (c >= '0' && c <= '9')) {
                const char* start = p - 1;
                while (p < end && ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-'))
                    ++p;
                char* parsed = nullptr;
                nval = std::strtod(start, &parsed);
                if (parsed != p || !std::isfinite(nval)) return JTok::Error;
                return JTok::Number;
            }
            return JTok::Error;
        }
    }

    // Peek at next token type without consuming
    JTok peek() {
        const char* saved = p;
        auto t = next();
        p = saved;
        // Restore sval/nval is not perfect for peek, but works for structure tokens
        return t;
    }
};

// Simple skip: skip one value (object, array, string, number, bool, null)
void skipValue(JLexer& lex) {
    auto t = lex.next();
    if (t == JTok::LBrace) {
        int depth = 1;
        while (depth > 0) {
            auto t2 = lex.next();
            if (t2 == JTok::LBrace) ++depth;
            else if (t2 == JTok::RBrace) --depth;
            else if (t2 == JTok::End || t2 == JTok::Error) break;
        }
    } else if (t == JTok::LBracket) {
        int depth = 1;
        while (depth > 0) {
            auto t2 = lex.next();
            if (t2 == JTok::LBracket) ++depth;
            else if (t2 == JTok::RBracket) --depth;
            else if (t2 == JTok::End || t2 == JTok::Error) break;
        }
    }
    // else: already consumed the single token
}

// The model reader tolerates unknown fields. Check document framing and
// delimiters separately so a truncated sidecar never becomes a writable base.
bool validValue(JLexer& lex, unsigned depth)
{
    if (depth > 64) return false;
    const auto token = lex.next();
    if (token != JTok::LBrace && token != JTok::LBracket)
        return token == JTok::Number || token == JTok::String || token == JTok::True ||
               token == JTok::False || token == JTok::Null;
    const bool object = token == JTok::LBrace;
    const auto end = object ? JTok::RBrace : JTok::RBracket;
    if (lex.peek() == end) { lex.next(); return true; }
    for (;;) {
        if (object && (lex.next() != JTok::String || lex.next() != JTok::Colon))
            return false;
        if (!validValue(lex, depth + 1)) return false;
        const auto delimiter = lex.next();
        if (delimiter == end) return true;
        if (delimiter != JTok::Comma) return false;
    }
}

bool validJson(const std::string& text)
{
#ifdef _WIN32
    if (text.size() > INT_MAX ||
        !::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                               static_cast<int>(text.size()), nullptr, 0)) return false;
#endif
    JLexer lexer(text);
    return validValue(lexer, 0) && lexer.next() == JTok::End;
}

namespace fs = std::filesystem;

std::string asciiLower(std::string value)
{
    for (char& c : value)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return value;
}

bool sameFilename(const std::string& a, const std::string& b)
{
#ifdef _WIN32
    const auto left = rt::utf8ToPath(a);
    const auto right = rt::utf8ToPath(b);
    return ::CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
#else
    return asciiLower(a) == asciiLower(b);
#endif
}

bool validComponent(const std::string& value)
{
#ifdef _WIN32
    if (value.size() > INT_MAX ||
        !::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                               static_cast<int>(value.size()), nullptr, 0)) return false;
#endif
    if (value.empty() || value.front() == '_' || value.front() == ' ' ||
        value.back() == '.' || value.back() == ' ' ||
        value.find_first_of("/\\:*?\"<>|") != std::string::npos ||
        std::any_of(value.begin(), value.end(), [](unsigned char c) { return c < 32; }))
        return false;
    auto base = asciiLower(value.substr(0, value.find('.')));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    if (base == "con" || base == "prn" || base == "aux" || base == "nul" ||
        base == "conin$" || base == "conout$" || base == "clock$") return false;
    if (base.starts_with("com") || base.starts_with("lpt")) {
        const auto suffix = base.substr(3);
        if ((suffix.size() == 1 && suffix[0] >= '0' && suffix[0] <= '9') ||
            suffix == "\xC2\xB9" || suffix == "\xC2\xB2" || suffix == "\xC2\xB3")
            return false;
    }
    return true;
}

bool safeEntry(const fs::path& path, fs::file_type type)
{
    std::error_code ec;
    if (fs::symlink_status(path, ec).type() != type || ec) return false;
#ifdef _WIN32
    const auto attributes = ::GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return false; // junctions also redirect ownership outside this library
#endif
    return true;
}

bool ensureDirectory(const fs::path& path)
{
    if (path.empty()) return false;
    std::error_code ec;
    fs::create_directories(path, ec);
    return !ec && safeEntry(path, fs::file_type::directory);
}

std::optional<std::string> readFile(const fs::path& path)
{
    if (!safeEntry(path.parent_path(), fs::file_type::directory) ||
        !safeEntry(path, fs::file_type::regular)) return std::nullopt;
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    std::error_code ec;
    if (file.bad() || fs::file_size(path, ec) != text.size() || ec) return std::nullopt;
    return text;
}

bool promoteStagedPreset(const fs::path& source, const fs::path& destination,
                         bool overwrite, std::error_code& error)
{
#ifdef _WIN32
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (overwrite ? MOVEFILE_REPLACE_EXISTING : 0);
    if (::MoveFileExW(source.c_str(), destination.c_str(), flags)) return true;
    error = {static_cast<int>(::GetLastError()), std::system_category()};
    return false;
#else
    if (overwrite) {
        fs::rename(source, destination, error);
        return !error;
    }
    fs::create_hard_link(source, destination, error);
    if (error) return false;
    return fs::remove(source, error);
#endif
}

} // anon

namespace rt {

// ─── ShotPreset ──────────────────────────────────────────────────────────────

ShotPreset::ShotPreset(const std::string& name)
    : m_name(name)
{
}

// ── Shows ─────────────────────────────────────────────────────────────────

bool ShotPreset::hasShow(const std::string& show) const
{
    if (m_show.size() != show.size()) return false;
    for (size_t i = 0; i < m_show.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(m_show[i])) !=
            std::tolower(static_cast<unsigned char>(show[i])))
            return false;
    }
    return true;
}

// ── Backgrounds ─────────────────────────────────────────────────────────────

int ShotPreset::addBackground(const BackgroundState& bg)
{
    int idx = static_cast<int>(m_backgrounds.size());
    m_backgrounds.push_back(bg);
    m_layerOrder.push_back({LayerType::Background, idx});
    return idx;
}

bool ShotPreset::removeBackground(int index)
{
    if (index < 0 || index >= static_cast<int>(m_backgrounds.size()))
        return false;

    m_backgrounds.erase(m_backgrounds.begin() + index);

    // Remove from layer order and fix indices
    m_layerOrder.erase(
        std::remove_if(m_layerOrder.begin(), m_layerOrder.end(),
            [index](const LayerRef& r) {
                return r.type == LayerType::Background && r.index == index;
            }),
        m_layerOrder.end());

    for (auto& lr : m_layerOrder) {
        if (lr.type == LayerType::Background && lr.index > index)
            --lr.index;
    }
    return true;
}

BackgroundState* ShotPreset::background(int index)
{
    if (index < 0 || index >= static_cast<int>(m_backgrounds.size()))
        return nullptr;
    return &m_backgrounds[static_cast<size_t>(index)];
}

const BackgroundState* ShotPreset::background(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_backgrounds.size()))
        return nullptr;
    return &m_backgrounds[static_cast<size_t>(index)];
}

// ── Characters ──────────────────────────────────────────────────────────────

int ShotPreset::addCharacter(const CharacterState& ch)
{
    int idx = static_cast<int>(m_characters.size());
    m_characters.push_back(ch);
    m_layerOrder.push_back({LayerType::Character, idx});
    return idx;
}

bool ShotPreset::removeCharacter(int index)
{
    if (index < 0 || index >= static_cast<int>(m_characters.size()))
        return false;

    m_characters.erase(m_characters.begin() + index);

    // Remove from layer order and fix indices
    m_layerOrder.erase(
        std::remove_if(m_layerOrder.begin(), m_layerOrder.end(),
            [index](const LayerRef& r) {
                return r.type == LayerType::Character && r.index == index;
            }),
        m_layerOrder.end());

    for (auto& lr : m_layerOrder) {
        if (lr.type == LayerType::Character && lr.index > index)
            --lr.index;
    }
    return true;
}

CharacterState* ShotPreset::character(int index)
{
    if (index < 0 || index >= static_cast<int>(m_characters.size()))
        return nullptr;
    return &m_characters[static_cast<size_t>(index)];
}

const CharacterState* ShotPreset::character(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_characters.size()))
        return nullptr;
    return &m_characters[static_cast<size_t>(index)];
}

// ── Layer ordering ──────────────────────────────────────────────────────────

bool ShotPreset::swapLayers(int indexA, int indexB)
{
    if (indexA < 0 || indexA >= layerCount() ||
        indexB < 0 || indexB >= layerCount() ||
        indexA == indexB)
        return false;

    std::swap(m_layerOrder[static_cast<size_t>(indexA)],
              m_layerOrder[static_cast<size_t>(indexB)]);
    return true;
}

bool ShotPreset::moveLayerUp(int index)
{
    if (index <= 0 || index >= layerCount())
        return false;
    return swapLayers(index, index - 1);
}

bool ShotPreset::moveLayerDown(int index)
{
    if (index < 0 || index >= layerCount() - 1)
        return false;
    return swapLayers(index, index + 1);
}

bool ShotPreset::moveLayerToFront(int index)
{
    if (index <= 0 || index >= layerCount())
        return false;
    auto ref = m_layerOrder[static_cast<size_t>(index)];
    m_layerOrder.erase(m_layerOrder.begin() + index);
    m_layerOrder.insert(m_layerOrder.begin(), ref);
    return true;
}

bool ShotPreset::moveLayerToBack(int index)
{
    if (index < 0 || index >= layerCount() - 1)
        return false;
    auto ref = m_layerOrder[static_cast<size_t>(index)];
    m_layerOrder.erase(m_layerOrder.begin() + index);
    m_layerOrder.push_back(ref);
    return true;
}

bool ShotPreset::moveLayerTo(int from, int to)
{
    if (from < 0 || from >= layerCount()) return false;
    to = std::clamp(to, 0, layerCount() - 1);
    if (from == to) return true;
    auto ref = m_layerOrder[static_cast<size_t>(from)];
    m_layerOrder.erase(m_layerOrder.begin() + from);
    m_layerOrder.insert(m_layerOrder.begin() + to, ref);
    return true;
}

int ShotPreset::findLayerIndex(LayerRef ref) const
{
    for (int i = 0; i < layerCount(); ++i) {
        if (m_layerOrder[static_cast<size_t>(i)] == ref)
            return i;
    }
    return -1;
}

void ShotPreset::ensureLayerOrder()
{
    // Add any missing layers (backgrounds first, then characters)
    for (int i = 0; i < backgroundCount(); ++i) {
        LayerRef ref{LayerType::Background, i};
        if (findLayerIndex(ref) < 0)
            m_layerOrder.push_back(ref);
    }
    for (int i = 0; i < characterCount(); ++i) {
        LayerRef ref{LayerType::Character, i};
        if (findLayerIndex(ref) < 0)
            m_layerOrder.push_back(ref);
    }

    // Remove stale references
    m_layerOrder.erase(
        std::remove_if(m_layerOrder.begin(), m_layerOrder.end(),
            [this](const LayerRef& r) {
                if (r.type == LayerType::Background)
                    return r.index < 0 || r.index >= backgroundCount();
                else
                    return r.index < 0 || r.index >= characterCount();
            }),
        m_layerOrder.end());
}

// ── Serialization ───────────────────────────────────────────────────────────

static const char* stanceToString(CharacterStance s)
{
    switch (s) {
    case CharacterStance::Aim:   return "aim";
    case CharacterStance::Cover: return "cover";
    default:                     return "default";
    }
}

static CharacterStance stanceFromString(const std::string& s)
{
    if (s == "aim")   return CharacterStance::Aim;
    if (s == "cover") return CharacterStance::Cover;
    return CharacterStance::Default;
}

std::string ShotPreset::toJson() const
{
    std::ostringstream o;
    o << std::fixed;
    o << "{\n";
    o << "  \"name\": \"" << jsonEscape(m_name) << "\",\n";

    // Show (namespace)
    o << "  \"show\": \"" << jsonEscape(m_show) << "\",\n";

    // Camera
    o << "  \"cameraZoom\": " << m_cameraZoom << ",\n";
    o << "  \"cameraX\": " << m_cameraX << ",\n";
    o << "  \"cameraY\": " << m_cameraY << ",\n";

    // Backgrounds
    o << "  \"backgrounds\": [\n";
    for (size_t i = 0; i < m_backgrounds.size(); ++i) {
        const auto& bg = m_backgrounds[i];
        o << "    {\n";
        o << "      \"path\": \"" << jsonEscape(bg.path) << "\",\n";
        o << "      \"posX\": " << bg.posX << ",\n";
        o << "      \"posY\": " << bg.posY << ",\n";
        o << "      \"scale\": " << bg.scale << ",\n";
        o << "      \"opacity\": " << bg.opacity << ",\n";
        o << "      \"nativeWidth\": " << bg.nativeWidth << ",\n";
        o << "      \"nativeHeight\": " << bg.nativeHeight << ",\n";
        o << "      \"visible\": " << (bg.visible ? "true" : "false") << ",\n";
        o << "      \"layerType\": \"" << jsonEscape(bg.layerType) << "\",\n";
        o << "      \"inPoint\": " << bg.inPoint << ",\n";
        o << "      \"outPoint\": " << bg.outPoint << ",\n";
        o << "      \"cropLeft\": " << bg.cropLeft << ",\n";
        o << "      \"cropRight\": " << bg.cropRight << ",\n";
        o << "      \"cropTop\": " << bg.cropTop << ",\n";
        o << "      \"cropBottom\": " << bg.cropBottom << ",\n";
        o << "      \"blur\": " << bg.blur << "\n";
        o << "    }" << (i + 1 < m_backgrounds.size() ? "," : "") << "\n";
    }
    o << "  ],\n";

    // Characters
    o << "  \"characters\": [\n";
    for (size_t i = 0; i < m_characters.size(); ++i) {
        const auto& ch = m_characters[i];
        o << "    {\n";
        o << "      \"characterName\": \"" << jsonEscape(ch.characterName) << "\",\n";
        o << "      \"outfit\": \"" << jsonEscape(ch.outfit) << "\",\n";
        o << "      \"stance\": \"" << stanceToString(ch.stance) << "\",\n";
        o << "      \"animation\": \"" << jsonEscape(ch.animation) << "\",\n";
        o << "      \"isTalking\": " << (ch.isTalking ? "true" : "false") << ",\n";
        if (!ch.videoMutePath.empty())
            o << "      \"videoMutePath\": \"" << jsonEscape(ch.videoMutePath) << "\",\n";
        if (!ch.videoTalkPath.empty())
            o << "      \"videoTalkPath\": \"" << jsonEscape(ch.videoTalkPath) << "\",\n";
        if (!ch.puppetFolder.empty()) {
            o << "      \"puppetFolder\": \"" << jsonEscape(ch.puppetFolder) << "\",\n";
            o << "      \"puppetVariant\": \"" << jsonEscape(ch.puppetVariant) << "\",\n";
            if (ch.puppetNoMove)
                o << "      \"puppetNoMove\": true,\n";
        }
        o << "      \"posX\": " << ch.posX << ",\n";
        o << "      \"posY\": " << ch.posY << ",\n";
        o << "      \"scale\": " << ch.scale << ",\n";
        o << "      \"rotation\": " << ch.rotation << ",\n";
        o << "      \"flipX\": " << (ch.flipX ? "true" : "false") << ",\n";
        o << "      \"flipY\": " << (ch.flipY ? "true" : "false") << ",\n";
        o << "      \"opacity\": " << ch.opacity << ",\n";
        o << "      \"cropLeft\": " << ch.cropLeft << ",\n";
        o << "      \"cropRight\": " << ch.cropRight << ",\n";
        o << "      \"cropTop\": " << ch.cropTop << ",\n";
        o << "      \"cropBottom\": " << ch.cropBottom << ",\n";
        o << "      \"blur\": " << ch.blur << ",\n";
        o << "      \"visible\": " << (ch.visible ? "true" : "false") << "\n";
        o << "    }" << (i + 1 < m_characters.size() ? "," : "") << "\n";
    }
    o << "  ],\n";

    // Layer order
    o << "  \"layerOrder\": [\n";
    for (size_t i = 0; i < m_layerOrder.size(); ++i) {
        const auto& lr = m_layerOrder[i];
        o << "    {\"type\": \"" << (lr.type == LayerType::Background ? "bg" : "ch")
          << "\", \"index\": " << lr.index << "}"
          << (i + 1 < m_layerOrder.size() ? "," : "") << "\n";
    }
    o << "  ]\n";
    o << "}\n";

    return o.str();
}

std::optional<ShotPreset> ShotPreset::fromJson(const std::string& json)
{
    JLexer lex(json);

    if (lex.next() != JTok::LBrace)
        return std::nullopt;

    ShotPreset preset;

    while (true) {
        auto t = lex.next();
        if (t == JTok::RBrace) break;
        if (t == JTok::Comma) continue;
        if (t != JTok::String) return std::nullopt;

        std::string key = lex.sval;

        if (lex.next() != JTok::Colon) return std::nullopt;

        if (key == "name") {
            if (lex.next() != JTok::String) return std::nullopt;
            preset.m_name = lex.sval;
        }
        else if (key == "show") {
            if (lex.next() != JTok::String) return std::nullopt;
            preset.m_show = lex.sval;
        }
        else if (key == "shows") {
            // Legacy multi-show tag array → migrate to the single show
            // namespace (take the first tag).
            if (lex.next() != JTok::LBracket) return std::nullopt;
            bool took = false;
            while (true) {
                auto st = lex.next();
                if (st == JTok::RBracket || st == JTok::End) break;
                if (st == JTok::Comma) continue;
                if (st == JTok::String && !took && !lex.sval.empty()) {
                    if (preset.m_show.empty()) preset.m_show = lex.sval;
                    took = true;
                }
            }
        }
        else if (key == "cameraZoom") {
            if (lex.next() != JTok::Number) return std::nullopt;
            preset.m_cameraZoom = static_cast<float>(lex.nval);
        }
        else if (key == "cameraX") {
            if (lex.next() != JTok::Number) return std::nullopt;
            preset.m_cameraX = static_cast<float>(lex.nval);
        }
        else if (key == "cameraY") {
            if (lex.next() != JTok::Number) return std::nullopt;
            preset.m_cameraY = static_cast<float>(lex.nval);
        }
        else if (key == "backgrounds") {
            if (lex.next() != JTok::LBracket) return std::nullopt;
            while (true) {
                auto bt = lex.next();
                if (bt == JTok::RBracket) break;
                if (bt == JTok::Comma) continue;
                if (bt != JTok::LBrace) return std::nullopt;

                BackgroundState bg;
                while (true) {
                    auto ft = lex.next();
                    if (ft == JTok::RBrace) break;
                    if (ft == JTok::Comma) continue;
                    if (ft != JTok::String) return std::nullopt;
                    std::string fkey = lex.sval;
                    if (lex.next() != JTok::Colon) return std::nullopt;

                    if (fkey == "path")          { lex.next(); bg.path = lex.sval; }
                    else if (fkey == "posX")     { lex.next(); bg.posX = static_cast<float>(lex.nval); }
                    else if (fkey == "posY")     { lex.next(); bg.posY = static_cast<float>(lex.nval); }
                    else if (fkey == "scale")    { lex.next(); bg.scale = static_cast<float>(lex.nval); }
                    else if (fkey == "opacity")  { lex.next(); bg.opacity = static_cast<float>(lex.nval); }
                    else if (fkey == "nativeWidth")  { lex.next(); bg.nativeWidth = static_cast<int>(lex.nval); }
                    else if (fkey == "nativeHeight") { lex.next(); bg.nativeHeight = static_cast<int>(lex.nval); }
                    else if (fkey == "visible")  { auto vt = lex.next(); bg.visible = (vt == JTok::True); }
                    else if (fkey == "layerType") { lex.next(); bg.layerType = lex.sval; }
                    else if (fkey == "inPoint")   { lex.next(); bg.inPoint = static_cast<float>(lex.nval); }
                    else if (fkey == "outPoint")  { lex.next(); bg.outPoint = static_cast<float>(lex.nval); }
                    else if (fkey == "cropLeft")   { lex.next(); bg.cropLeft = static_cast<float>(lex.nval); }
                    else if (fkey == "cropRight")  { lex.next(); bg.cropRight = static_cast<float>(lex.nval); }
                    else if (fkey == "cropTop")    { lex.next(); bg.cropTop = static_cast<float>(lex.nval); }
                    else if (fkey == "cropBottom") { lex.next(); bg.cropBottom = static_cast<float>(lex.nval); }
                    else if (fkey == "blur")       { lex.next(); bg.blur = static_cast<float>(lex.nval); }
                    else skipValue(lex);
                }
                preset.m_backgrounds.push_back(bg);
            }
        }
        else if (key == "characters") {
            if (lex.next() != JTok::LBracket) return std::nullopt;
            while (true) {
                auto ct = lex.next();
                if (ct == JTok::RBracket) break;
                if (ct == JTok::Comma) continue;
                if (ct != JTok::LBrace) return std::nullopt;

                CharacterState ch;
                while (true) {
                    auto ft = lex.next();
                    if (ft == JTok::RBrace) break;
                    if (ft == JTok::Comma) continue;
                    if (ft != JTok::String) return std::nullopt;
                    std::string fkey = lex.sval;
                    if (lex.next() != JTok::Colon) return std::nullopt;

                    if (fkey == "characterName")     { lex.next(); ch.characterName = lex.sval; }
                    else if (fkey == "outfit")        { lex.next(); ch.outfit = lex.sval; }
                    else if (fkey == "stance")        { lex.next(); ch.stance = stanceFromString(lex.sval); }
                    else if (fkey == "animation")     { lex.next(); ch.animation = lex.sval; }
                    else if (fkey == "isTalking")     { auto vt = lex.next(); ch.isTalking = (vt == JTok::True); }
                    else if (fkey == "videoMutePath") { lex.next(); ch.videoMutePath = lex.sval; }
                    else if (fkey == "videoTalkPath") { lex.next(); ch.videoTalkPath = lex.sval; }
                    else if (fkey == "puppetFolder")  { lex.next(); ch.puppetFolder = lex.sval; }
                    else if (fkey == "puppetVariant") { lex.next(); ch.puppetVariant = lex.sval; }
                    else if (fkey == "puppetNoMove")  { ch.puppetNoMove = (lex.next() == JTok::True); }
                    else if (fkey == "posX")          { lex.next(); ch.posX = static_cast<float>(lex.nval); }
                    else if (fkey == "posY")          { lex.next(); ch.posY = static_cast<float>(lex.nval); }
                    else if (fkey == "scale")         { lex.next(); ch.scale = static_cast<float>(lex.nval); }
                    else if (fkey == "rotation")      { lex.next(); ch.rotation = static_cast<float>(lex.nval); }
                    else if (fkey == "flipX")         { auto vt = lex.next(); ch.flipX = (vt == JTok::True); }
                    else if (fkey == "flipY")         { auto vt = lex.next(); ch.flipY = (vt == JTok::True); }
                    else if (fkey == "opacity")       { lex.next(); ch.opacity = static_cast<float>(lex.nval); }
                    else if (fkey == "cropLeft")      { lex.next(); ch.cropLeft = static_cast<float>(lex.nval); }
                    else if (fkey == "cropRight")     { lex.next(); ch.cropRight = static_cast<float>(lex.nval); }
                    else if (fkey == "cropTop")       { lex.next(); ch.cropTop = static_cast<float>(lex.nval); }
                    else if (fkey == "cropBottom")    { lex.next(); ch.cropBottom = static_cast<float>(lex.nval); }
                    else if (fkey == "blur")          { lex.next(); ch.blur = static_cast<float>(lex.nval); }
                    else if (fkey == "visible")       { auto vt = lex.next(); ch.visible = (vt == JTok::True); }
                    else skipValue(lex);
                }
                preset.m_characters.push_back(ch);
            }
        }
        else if (key == "layerOrder") {
            if (lex.next() != JTok::LBracket) return std::nullopt;
            while (true) {
                auto lt = lex.next();
                if (lt == JTok::RBracket) break;
                if (lt == JTok::Comma) continue;
                if (lt != JTok::LBrace) return std::nullopt;

                LayerRef lr;
                while (true) {
                    auto ft = lex.next();
                    if (ft == JTok::RBrace) break;
                    if (ft == JTok::Comma) continue;
                    if (ft != JTok::String) return std::nullopt;
                    std::string fkey = lex.sval;
                    if (lex.next() != JTok::Colon) return std::nullopt;

                    if (fkey == "type") {
                        lex.next();
                        lr.type = (lex.sval == "bg") ? LayerType::Background : LayerType::Character;
                    }
                    else if (fkey == "index") {
                        lex.next();
                        lr.index = static_cast<int>(lex.nval);
                    }
                    else skipValue(lex);
                }
                preset.m_layerOrder.push_back(lr);
            }
        }
        else {
            skipValue(lex);
        }
    }

    // Always sanitize layer order — remove stale refs and add missing ones
    preset.ensureLayerOrder();

    return preset;
}

ShotPreset ShotPreset::createDefault(const std::string& characterName)
{
    ShotPreset preset(characterName + " - Default");

    CharacterState ch;
    ch.characterName = characterName;
    ch.outfit   = "default";
    ch.posX     = 0.5f;
    ch.posY     = 0.75f;
    ch.scale    = 1.0f;
    ch.animation = "idle";
    ch.isTalking = false;

    preset.addCharacter(ch);
    return preset;
}

// ─── ShotPresetManager ───────────────────────────────────────────────────────

std::string ShotPresetManager::makeKey(const std::string& show,
                                        const std::string& name)
{
    return show.empty() ? name : (show + "/" + name);
}

void ShotPresetManager::splitKey(const std::string& key, std::string& show,
                                 std::string& name)
{
    auto pos = key.find('/');
    if (pos == std::string::npos) { show.clear(); name = key; }
    else { show = key.substr(0, pos); name = key.substr(pos + 1); }
}

int ShotPresetManager::scan(const fs::path& presetsDir)
{
    m_directory = presetsDir;
    if (!m_directory.has_filename()) m_directory = m_directory.parent_path();
    m_lastError.clear();
    m_presets.clear();
    m_paths.clear();
    m_recorded.clear();
    m_legacyPresets.clear();
    m_aliases.clear();
    m_libraryAliases.clear();
    m_characterGroups.clear();
    m_knownShows.clear();
    m_showThumbnails.clear();
    m_showDefaults.clear();

    if (!safeEntry(m_directory, fs::file_type::directory)) return 0;
    loadAliases();
    loadCharacterGroups();
    loadShows();
    loadShowThumbnails();
    loadShowDefaults();
    readSidecar("_defaults.json");

    // The show directory is authoritative. Root files retain their original
    // locations, including conflicts. Discovery never writes a registry.
    std::vector<fs::path> roots, shows;
    auto list = [&](const fs::path& dir, bool root) {
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const auto& file = it->path();
            const auto filename = pathToUtf8(file.filename());
            if (filename.empty() || filename.front() == '_') continue;
            if (root && safeEntry(file, fs::file_type::directory)) {
                if (asciiLower(filename) != "thumbnails") shows.push_back(file);
            } else if (asciiLower(pathToUtf8(file.extension())) == ".json" &&
                       safeEntry(file, fs::file_type::regular)) {
                roots.push_back(file);
            }
        }
        if (ec) fail("Cannot list " + pathToUtf8(dir) + ": " + ec.message());
    };
    list(m_directory, true);
    std::sort(shows.begin(), shows.end());
    for (const auto& dir : shows) list(dir, false);
    std::sort(roots.begin(), roots.end(), [&](const auto& a, const auto& b) {
        const bool rootA = a.parent_path() == m_directory;
        const bool rootB = b.parent_path() == m_directory;
        return rootA == rootB ? a < b : !rootA;
    });

    for (const auto& file : roots) {
        auto bytes = readFile(file);
        if (!bytes || !validJson(*bytes)) continue;
        auto preset = ShotPreset::fromJson(*bytes);
        if (!preset) continue;
        const bool root = file.parent_path() == m_directory;
        if (!root) preset->setShow(pathToUtf8(file.parent_path().filename()));
        if (preset->name().empty()) preset->setName(pathToUtf8(file.stem()));
        const auto& show = preset->show();
        const auto& name = preset->name();
        if (show.find('/') != std::string::npos || name.find('/') != std::string::npos)
            continue; // ambiguous keys are never safe to address
        const std::string key = makeKey(show, name);
        if (root && !show.empty()) {
            fs::path destination;
            if (validComponent(show) && validComponent(name) && asciiLower(show) != "thumbnails")
                destination = pathForPreset(show, name);
            m_legacyPresets.push_back({file, destination, key});
        }
        m_recorded.emplace(file, std::move(*bytes));
        if (!m_paths.emplace(key, file).second) continue;
        if (!show.empty() && std::none_of(m_knownShows.begin(), m_knownShows.end(),
                [&](const auto& known) { return sameFilename(show, known); }))
            m_knownShows.push_back(show);
        m_presets.emplace_back(key, std::move(*preset));
    }
    return presetCount();
}

bool ShotPresetManager::fail(std::string message)
{
    m_lastError = std::move(message);
    spdlog::error("ShotPresetManager: {}", m_lastError);
    return false;
}

bool ShotPresetManager::validateName(const std::string& show, const std::string& name)
{
    if (!validComponent(name) || (!show.empty() && !validComponent(show)) ||
        asciiLower(show) == "thumbnails")
        return fail("Choose a non-reserved shot and show name without path separators, "
                    "leading underscores, trailing dots or invalid filename characters.");
    const auto key = makeKey(show, name);
    for (const auto& [existing, preset] : m_presets) {
        if ((key != existing && sameFilename(key, existing)) ||
            (show != preset.show() && sameFilename(show, preset.show())))
            return fail("The name differs only in case from an existing shot or show.");
    }
    return true;
}

bool ShotPresetManager::checkOriginal(const fs::path& path)
{
    if (!safeEntry(m_directory, fs::file_type::directory))
        return fail("The preset directory is no longer available.");
    const auto original = m_recorded.find(path);
    const auto current = readFile(path);
    if (original == m_recorded.end() || !current || *current != original->second)
        return fail("File changed or became inaccessible. Reload before editing " + pathToUtf8(path));
    return true;
}

bool ShotPresetManager::writeVerified(const fs::path& path, const std::string& json,
                                      bool preset, bool createOnly)
{
    if (!ensureDirectory(m_directory) || !ensureDirectory(path.parent_path()))
        return fail("Cannot access the preset directory for " + pathToUtf8(path));
    const bool replace = !createOnly && m_recorded.contains(path);
    if (replace && !checkOriginal(path)) return false;

    // Use the existing staging name exclusively. Interrupted writes and links
    // are never truncated or cleaned up by a different save.
    auto staged = path;
    staged += ".tmp";
    std::FILE* file = nullptr;
#ifdef _WIN32
    ::_wfopen_s(&file, staged.c_str(), L"wbx");
#else
    file = std::fopen(staged.c_str(), "wbx");
#endif
    if (!file) return fail("Cannot create the temporary file " + pathToUtf8(staged));
    auto cleanup = [&] {
        std::error_code ignored;
        fs::remove(staged, ignored);
    };
    const auto written = std::fwrite(json.data(), 1, json.size(), file);
    const auto closed = std::fclose(file);
    if (closed != 0 || written != json.size() || readFile(staged) != json ||
        !validJson(json) || (preset && !ShotPreset::fromJson(json))) {
        cleanup();
        return fail("Incomplete or invalid JSON for " + pathToUtf8(path));
    }
    if (replace && !checkOriginal(path)) {
        cleanup();
        return false;
    }
    std::error_code ec;
    if (!promoteStagedPreset(staged, path, replace, ec)) {
        cleanup();
        return fail("Cannot commit " + pathToUtf8(path) + ": " + ec.message());
    }
    if (readFile(path) != json)
        return fail("Cannot verify the saved file " + pathToUtf8(path));
    m_recorded[path] = json;
    return true;
}

bool ShotPresetManager::save(const ShotPreset& preset)
{
    m_lastError.clear();
    if (!validateName(preset.show(), preset.name())) return false;
    const auto key = makeKey(preset.show(), preset.name());
    const auto known = m_paths.find(key);
    const bool create = known == m_paths.end();
    const auto path = create ? pathForPreset(preset.show(), preset.name()) : known->second;
    if (!writeVerified(path, preset.toJson(), true, create)) return false;
    if (create) {
        m_paths.emplace(key, path);
        m_presets.emplace_back(key, preset);
    } else {
        for (auto& [k, p] : m_presets)
            if (k == key) { p = preset; break; }
    }
    return true;
}

bool ShotPresetManager::saveNew(const ShotPreset& preset)
{
    if (m_paths.contains(makeKey(preset.show(), preset.name())))
        return fail("A shot with that name already exists in the selected show.");
    return save(preset);
}

bool ShotPresetManager::saveRenamed(const std::string& oldKey, const ShotPreset& updated)
{
    if (oldKey == makeKey(updated.show(), updated.name())) return save(updated);
    const auto old = m_paths.find(oldKey);
    if (old == m_paths.end()) return fail("The original shot is unavailable.");
    if (!checkOriginal(old->second) || !saveNew(updated)) return false;
    // Keep both files if anything changed during the write. The original
    // must be rechecked immediately before retiring it.
    return remove(old->first);
}

bool ShotPresetManager::migrateLegacyPreset(const fs::path& source)
{
    m_lastError.clear();
    auto it = std::find_if(m_legacyPresets.begin(), m_legacyPresets.end(),
                          [&](const auto& item) { return item.source == source; });
    if (it == m_legacyPresets.end()) return fail("The legacy file is no longer listed.");
    const auto item = *it;
    std::string show, name;
    splitKey(item.key, show, name);
    if (!validateName(show, name) || !checkOriginal(item.source)) return false;
    const auto& bytes = m_recorded.at(item.source);
    const auto current = m_paths.find(item.key);
    if (current == m_paths.end()) return fail("Reload the preset list before migrating this shot.");
    if (current->second != item.source &&
        current->second != item.destination)
        return fail("Another file already owns the shot " + item.key);
    if (const auto existing = readFile(item.destination)) {
        if (*existing != bytes) return fail("Different versions of " + item.key + " were kept.");
    } else if (!writeVerified(item.destination, bytes, true, true)) {
        return false;
    }

    const auto archive = m_directory / "_legacy" / item.source.filename();
    if (!ensureDirectory(archive.parent_path()))
        return fail("Cannot create the archive for " + item.key);
    if (!checkOriginal(item.source)) return false;
    if (readFile(item.destination) != bytes)
        return fail("The destination changed. The original is still in place.");
    std::error_code ec;
    if (!promoteStagedPreset(item.source, archive, false, ec))
        return fail("Cannot archive " + pathToUtf8(item.source) + ": " + ec.message());
    m_paths[item.key] = item.destination;
    m_recorded[item.destination] = bytes;
    m_recorded.erase(item.source);
    m_legacyPresets.erase(it);
    return true;
}

std::optional<ShotPreset> ShotPresetManager::load(const std::string& show,
                                                  const std::string& name) const
{
    const std::string key = makeKey(show, name);
    for (const auto& [k, p] : m_presets)
        if (k == key) return p;
    return std::nullopt;
}

std::optional<ShotPreset> ShotPresetManager::load(const std::string& key) const
{
    // Exact key match first.
    for (const auto& [k, p] : m_presets)
        if (k == key) return p;

    // Back-compat: a bare name (no show) may reference a shot that now lives in
    // a show subdirectory (e.g. an old project's clip reference). Fall back to
    // the first preset whose bare name matches.
    if (key.find('/') == std::string::npos) {
        for (const auto& [k, p] : m_presets)
            if (p.name() == key) return p;
    }
    return std::nullopt;
}

bool ShotPresetManager::remove(const std::string& show, const std::string& name)
{
    return remove(makeKey(show, name));
}

bool ShotPresetManager::remove(const std::string& key)
{
    m_lastError.clear();
    const auto it = m_paths.find(key);
    if (it == m_paths.end()) return fail("The exact shot key is not registered.");
    const auto& path = it->second;
    if (!checkOriginal(path)) return false;
    std::error_code ec;
    if (!fs::remove(path, ec))
        return fail("Cannot remove the original shot " + pathToUtf8(path) + ": " + ec.message());
    // Sanitized thumbnail names are not unique. Never delete by guessing a
    // thumbnail's owner from punctuation in the key.
    std::erase_if(m_legacyPresets, [&](const auto& item) { return item.source == path; });
    m_recorded.erase(path);
    std::erase_if(m_presets, [&](const auto& entry) { return entry.first == it->first; });
    m_paths.erase(it);
    return true;
}

std::vector<std::string> ShotPresetManager::presetNames() const
{
    std::vector<std::string> keys;
    keys.reserve(m_presets.size());
    for (const auto& [k, _] : m_presets)
        keys.emplace_back(k);
    return keys;
}

std::vector<std::string> ShotPresetManager::namesForShow(const std::string& show) const
{
    auto ieq = [](const std::string& a, const std::string& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) return false;
        return true;
    };
    std::vector<std::string> names;
    for (const auto& [k, p] : m_presets) {
        std::string s, n;
        splitKey(k, s, n);
        if (ieq(s, show)) names.push_back(n);
    }
    return names;
}

bool ShotPresetManager::hasPreset(const std::string& show, const std::string& name) const
{
    const std::string key = makeKey(show, name);
    return std::any_of(m_presets.begin(), m_presets.end(),
                       [&](const auto& pair) { return pair.first == key; });
}

bool ShotPresetManager::hasPreset(const std::string& key) const
{
    if (std::any_of(m_presets.begin(), m_presets.end(),
                    [&](const auto& pair) { return pair.first == key; }))
        return true;
    if (key.find('/') == std::string::npos)
        return std::any_of(m_presets.begin(), m_presets.end(),
                           [&](const auto& pair) { return pair.second.name() == key; });
    return false;
}

std::optional<ShotPreset> ShotPresetManager::resolveDefaultShot(
    const std::string& characterName) const
{
    return resolveDefaultShot(characterName, std::string{});
}

std::optional<ShotPreset> ShotPresetManager::resolveDefaultShot(
    const std::string& characterName, const std::string& show) const
{
    if (m_directory.empty())
        return std::nullopt;

    // ── Step 0: Resolve any alias display name → real character name ────
    // realNameFor returns the input unchanged if no alias matches.
    std::string realName = realNameFor(characterName);

    // Normalize "Ark Ranger" colour variants ("Ark Ranger Black" → "Black Ark
    // Ranger") so the colour can sit on either side of the name in the script
    // and still resolve to the canonical spine character / shots.
    realName = normalizeArkRangerName(realName);
    // Extra script names for a character ("Mirror" → "Red Shoes").
    realName = normalizeExtraName(realName);

    // ── Step A: per-show default (checked first when a show is given) ────
    if (!show.empty()) {
        std::string lowerShow = show;
        std::transform(lowerShow.begin(), lowerShow.end(), lowerShow.begin(), ::tolower);
        auto sit = m_showDefaults.find(lowerShow);
        if (sit != m_showDefaults.end()) {
            auto cit = sit->second.find(realName);
            if (cit != sit->second.end()) {
                // The mapped shot lives in this show's namespace.
                auto preset = load(show, cit->second);
                if (!preset) preset = load(cit->second); // legacy/global fallback
                if (preset) return preset;
                // Mapped shot missing → fall through to global resolution.
            }
        }

        // Naming convention within the show: "<Character> (Default)".
        {
            auto preset = load(show, realName + " (Default)");
            if (preset) return preset;
        }
    }

    // ── Step 1: Check _defaults.json for an explicit mapping ────────────
    auto defaultsPath = m_directory / "_defaults.json";
    std::ifstream f(defaultsPath);
    if (f.is_open()) {
        std::string content((std::istreambuf_iterator<char>(f)),
                             std::istreambuf_iterator<char>());
        JLexer lex(content);
        if (lex.next() == JTok::LBrace) {
            // Parse flat object: {"charName": "shotName", ...}
            while (true) {
                auto t = lex.next();
                if (t == JTok::RBrace) break;
                if (t == JTok::Comma) continue;
                if (t != JTok::String) break;

                std::string key = lex.sval;
                if (lex.next() != JTok::Colon) break;
                if (lex.next() != JTok::String) break;
                std::string val = lex.sval;

                if (key == realName) {
                    // Found an explicit mapping — look up the named preset
                    auto preset = load(val);
                    if (preset)
                        return preset;
                    // If the mapped shot doesn't exist, fall through
                    break;
                }
            }
        }
    }

    // ── Step 2: Fall back to naming convention ──────────────────────────
    std::string defaultName = realName + " (Default)";
    {
        auto preset = load(defaultName);
        if (preset) return preset;
    }

    // ── Step 3: Case-insensitive fallback ───────────────────────────────
    {
        std::string lowerChar = realName;
        std::transform(lowerChar.begin(), lowerChar.end(), lowerChar.begin(), ::tolower);
        std::string targetLower = lowerChar + " (default)";
        auto names = presetNames();
        for (const auto& pn : names) {
            std::string lowerPN = pn;
            std::transform(lowerPN.begin(), lowerPN.end(), lowerPN.begin(), ::tolower);
            if (lowerPN == targetLower)
                return load(pn);
        }
    }

    return std::nullopt;
}

std::optional<std::string> ShotPresetManager::readSidecar(const char* name)
{
    const auto path = m_directory / name;
    auto text = readFile(path);
    if (!text || !validJson(*text)) return std::nullopt;
    JLexer lex(*text);
    const auto expected = std::string_view(name) == "_shows.json" ? JTok::LBracket : JTok::LBrace;
    if (lex.next() != expected) return std::nullopt;
    m_recorded[path] = *text;
    return text;
}

bool ShotPresetManager::setAlias(const std::string& realName,
                                  const std::string& displayName)
{
    m_lastError.clear();
    if (realName.empty()) return fail("Missing name for Aliases.");
    auto previous = m_aliases;
    if (displayName.empty() || displayName == realName)
        m_aliases.erase(realName);
    else
        m_aliases[realName] = displayName;
    if (saveAliases()) {
        m_libraryAliases.erase(realName);
        return true;
    }
    m_aliases = std::move(previous);
    return false;
}

void ShotPresetManager::useLibraryAlias(const std::string& realName,
                                        const std::string& displayName)
{
    if (!realName.empty() && !displayName.empty() && realName != displayName)
        m_libraryAliases[realName] = displayName;
}

std::string ShotPresetManager::displayNameFor(const std::string& realName) const
{
    if (const auto it = m_aliases.find(realName); it != m_aliases.end()) return it->second;
    const auto library = m_libraryAliases.find(realName);
    return library == m_libraryAliases.end() ? realName : library->second;
}

std::string ShotPresetManager::realNameFor(const std::string& displayName) const
{
    const std::string needle = asciiLower(displayName);
    for (const auto& [real, disp] : m_aliases) {
        if (asciiLower(disp) == needle) return real;
    }
    for (const auto& [real, disp] : m_libraryAliases) {
        if (!m_aliases.contains(real) && asciiLower(disp) == needle) return real;
    }
    return displayName;
}

void ShotPresetManager::loadAliases()
{
    const auto content = readSidecar("_aliases.json");
    if (!content) return;
    JLexer lex(*content);
    if (lex.next() != JTok::LBrace) return;
    while (true) {
        auto t = lex.next();
        if (t == JTok::RBrace || t == JTok::End) break;
        if (t == JTok::Comma) continue;
        if (t != JTok::String) break;
        std::string key = lex.sval;
        if (lex.next() != JTok::Colon) break;
        if (lex.next() != JTok::String) break;
        std::string val = lex.sval;
        if (!key.empty() && !val.empty() && key != val)
            m_aliases[key] = val;
    }
}

bool ShotPresetManager::saveAliases()
{
    return saveStringMap("_aliases.json", m_aliases);
}

bool ShotPresetManager::saveDefaults(const std::map<std::string, std::string>& defaults)
{
    m_lastError.clear();
    return saveStringMap("_defaults.json", defaults);
}

bool ShotPresetManager::saveStringMap(const char* filename,
                                      const std::map<std::string, std::string>& values)
{
    std::ostringstream os;
    os << '{';
    bool first = true;
    for (const auto& [real, disp] : values) {
        if (!first) os << ',';
        first = false;
        os << '"' << jsonEscape(real) << "\":\"" << jsonEscape(disp) << '"';
    }
    os << '}';

    return writeVerified(m_directory / filename, os.str(), false);
}

bool ShotPresetManager::setCharacterGroup(const std::string& realName,
                                           CharacterGroup group)
{
    m_lastError.clear();
    if (realName.empty()) return fail("Missing name for CharacterGroups.");
    auto previous = m_characterGroups;
    if (group == CharacterGroup::Normal)
        m_characterGroups.erase(realName);
    else
        m_characterGroups[realName] = group;
    if (saveCharacterGroups()) return true;
    m_characterGroups = std::move(previous);
    return false;
}

ShotPresetManager::CharacterGroup
ShotPresetManager::characterGroup(const std::string& realName) const
{
    auto it = m_characterGroups.find(realName);
    return it == m_characterGroups.end() ? CharacterGroup::Normal : it->second;
}

void ShotPresetManager::loadCharacterGroups()
{
    const auto content = readSidecar("_character_groups.json");
    if (!content) return;
    JLexer lex(*content);
    if (lex.next() != JTok::LBrace) return;
    while (true) {
        auto t = lex.next();
        if (t == JTok::RBrace || t == JTok::End) break;
        if (t == JTok::Comma) continue;
        if (t != JTok::String) break;
        std::string realName = lex.sval;
        if (lex.next() != JTok::Colon || lex.next() != JTok::String) break;
        if (lex.sval == "favorite")
            m_characterGroups[realName] = CharacterGroup::Favorite;
        else if (lex.sval == "hidden")
            m_characterGroups[realName] = CharacterGroup::Hidden;
    }
}

bool ShotPresetManager::saveCharacterGroups()
{
    std::ostringstream os;
    os << '{';
    bool first = true;
    for (const auto& [realName, group] : m_characterGroups) {
        if (group == CharacterGroup::Normal) continue;
        if (!first) os << ',';
        first = false;
        os << '"' << jsonEscape(realName) << "\":\""
           << (group == CharacterGroup::Favorite ? "favorite" : "hidden")
           << '"';
    }
    os << '}';

    return writeVerified(m_directory / "_character_groups.json", os.str(), false);
}

// ── Show registry ────────────────────────────────────────────────────────

namespace {
bool iEquals(const std::string& a, const std::string& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    return true;
}
} // anon

bool ShotPresetManager::addShow(const std::string& show)
{
    m_lastError.clear();
    if (!validComponent(show) || asciiLower(show) == "thumbnails")
        return fail("The show name is reserved or contains invalid filename characters.");
    for (const auto& s : m_knownShows)
        if (sameFilename(s, show)) return true;
    m_knownShows.push_back(show);
    if (saveShows()) return true;
    m_knownShows.pop_back();
    return false;
}

bool ShotPresetManager::removeShow(const std::string& show)
{
    return updateShow(show, {});
}

bool ShotPresetManager::renameShow(const std::string& oldName, const std::string& newName)
{
    if (!validComponent(newName) || asciiLower(newName) == "thumbnails")
        return fail("The show name is reserved or contains invalid filename characters.");
    return updateShow(oldName, newName);
}

bool ShotPresetManager::updateShow(const std::string& oldName, const std::string& newName)
{
    m_lastError.clear();
    if (oldName.empty()) return fail("Missing show name.");
    auto shows = m_knownShows;
    auto thumbnails = m_showThumbnails;
    auto old = std::find_if(m_knownShows.begin(), m_knownShows.end(),
                            [&](const auto& s) { return sameFilename(oldName, s); });
    if (!newName.empty()) {
        for (const auto& s : m_knownShows)
            if (!sameFilename(s, oldName) && sameFilename(s, newName))
                return fail("A show with this name already exists.");
        if (old == m_knownShows.end()) m_knownShows.push_back(newName);
        else *old = newName;
    } else if (old != m_knownShows.end()) {
        m_knownShows.erase(old);
    }
    if (!saveShows()) {
        m_knownShows = std::move(shows);
        return false;
    }
    const auto from = asciiLower(oldName);
    const auto to = asciiLower(newName);
    const auto entry = m_showThumbnails.find(from);
    if (from != to && entry != m_showThumbnails.end()) {
        if (!to.empty()) m_showThumbnails[to] = entry->second;
        m_showThumbnails.erase(entry);
        if (!saveShowThumbnails()) {
            m_showThumbnails = std::move(thumbnails);
            m_knownShows = std::move(shows);
            const auto reason = m_lastError;
            if (!saveShows()) return fail(reason + " The show registry could not be restored. Reload it.");
            return false;
        }
    }
    return true;
}

bool ShotPresetManager::setShowThumbnail(const std::string& show,
                                          const std::string& path)
{
    m_lastError.clear();
    if (show.empty()) return fail("Missing name for ShowThumbnails.");
    auto previous = m_showThumbnails;
    std::string lower = show;
    lower = asciiLower(lower);
    if (path.empty())
        m_showThumbnails.erase(lower);
    else
        m_showThumbnails[lower] = path;
    if (saveShowThumbnails()) return true;
    m_showThumbnails = std::move(previous);
    return false;
}

std::string ShotPresetManager::showThumbnail(const std::string& show) const
{
    std::string lower = show;
    lower = asciiLower(lower);
    auto it = m_showThumbnails.find(lower);
    return (it == m_showThumbnails.end()) ? std::string{} : it->second;
}

void ShotPresetManager::loadShowThumbnails()
{
    const auto content = readSidecar("_show_thumbnails.json");
    if (!content) return;
    JLexer lex(*content);
    if (lex.next() != JTok::LBrace) return;
    while (true) {
        auto t = lex.next();
        if (t == JTok::RBrace || t == JTok::End) break;
        if (t == JTok::Comma) continue;
        if (t != JTok::String) break;
        std::string key = lex.sval;
        if (lex.next() != JTok::Colon) break;
        if (lex.next() != JTok::String) break;
        std::string val = lex.sval;
        key = asciiLower(key);
        if (!key.empty() && !val.empty())
            m_showThumbnails[key] = val;
    }
}

bool ShotPresetManager::saveShowThumbnails()
{
    std::ostringstream os;
    os << '{';
    bool first = true;
    for (const auto& [show, img] : m_showThumbnails) {
        if (!first) os << ',';
        first = false;
        os << '"' << jsonEscape(show) << "\":\"" << jsonEscape(img) << '"';
    }
    os << '}';

    return writeVerified(m_directory / "_show_thumbnails.json", os.str(), false);
}

void ShotPresetManager::loadShows()
{
    const auto content = readSidecar("_shows.json");
    if (!content) return;
    JLexer lex(*content);
    if (lex.next() != JTok::LBracket) return;
    while (true) {
        auto t = lex.next();
        if (t == JTok::RBracket || t == JTok::End) break;
        if (t == JTok::Comma) continue;
        if (t == JTok::String && !lex.sval.empty()) {
            bool dup = false;
            for (const auto& s : m_knownShows)
                if (iEquals(s, lex.sval)) { dup = true; break; }
            if (!dup) m_knownShows.push_back(lex.sval);
        }
    }
}

bool ShotPresetManager::saveShows()
{
    std::ostringstream os;
    os << '[';
    for (size_t i = 0; i < m_knownShows.size(); ++i) {
        if (i) os << ',';
        os << '"' << jsonEscape(m_knownShows[i]) << '"';
    }
    os << ']';

    return writeVerified(m_directory / "_shows.json", os.str(), false);
}

// ── Per-show default shots ────────────────────────────────────────────────

bool ShotPresetManager::setShowDefaultShot(const std::string& show,
                                            const std::string& characterName,
                                            const std::string& shotName)
{
    m_lastError.clear();
    if (show.empty() || characterName.empty()) return fail("Missing name for ShowDefaults.");
    auto previous = m_showDefaults;
    const std::string realName = realNameFor(characterName);
    std::string lowerShow = show;
    lowerShow = asciiLower(lowerShow);

    if (shotName.empty()) {
        auto sit = m_showDefaults.find(lowerShow);
        if (sit != m_showDefaults.end()) {
            sit->second.erase(realName);
            if (sit->second.empty()) m_showDefaults.erase(sit);
        }
    } else {
        m_showDefaults[lowerShow][realName] = shotName;
    }
    if (saveShowDefaults()) return true;
    m_showDefaults = std::move(previous);
    return false;
}

void ShotPresetManager::loadShowDefaults()
{
    const auto content = readSidecar("_show_defaults.json");
    if (!content) return;
    JLexer lex(*content);
    if (lex.next() != JTok::LBrace) return;
    while (true) {
        auto t = lex.next();
        if (t == JTok::RBrace || t == JTok::End) break;
        if (t == JTok::Comma) continue;
        if (t != JTok::String) break;
        std::string show = lex.sval;
        show = asciiLower(show);
        if (lex.next() != JTok::Colon) break;
        if (lex.next() != JTok::LBrace) break;
        std::map<std::string, std::string> charMap;
        while (true) {
            auto it = lex.next();
            if (it == JTok::RBrace || it == JTok::End) break;
            if (it == JTok::Comma) continue;
            if (it != JTok::String) break;
            std::string ch = lex.sval;
            if (lex.next() != JTok::Colon) break;
            if (lex.next() != JTok::String) break;
            if (!ch.empty() && !lex.sval.empty())
                charMap[ch] = lex.sval;
        }
        if (!show.empty() && !charMap.empty())
            m_showDefaults[show] = std::move(charMap);
    }
}

bool ShotPresetManager::saveShowDefaults()
{
    std::ostringstream os;
    os << '{';
    bool firstShow = true;
    for (const auto& [show, charMap] : m_showDefaults) {
        if (charMap.empty()) continue;
        if (!firstShow) os << ',';
        firstShow = false;
        os << '"' << jsonEscape(show) << "\":{";
        bool firstCh = true;
        for (const auto& [ch, shot] : charMap) {
            if (!firstCh) os << ',';
            firstCh = false;
            os << '"' << jsonEscape(ch) << "\":\"" << jsonEscape(shot) << '"';
        }
        os << '}';
    }
    os << '}';

    return writeVerified(m_directory / "_show_defaults.json", os.str(), false);
}

fs::path ShotPresetManager::pathForPreset(const std::string& show, const std::string& name) const
{
    const auto base = show.empty() ? m_directory : m_directory / utf8ToPath(show);
    return base / utf8ToPath(name + ".json");
}

} // namespace rt
