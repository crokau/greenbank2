// greenbank2/poms/manifest.hpp — write the JSON sidecar.
//
// The runner composes a JSON string (via std::ostringstream — no external
// JSON dep) and persists it next to the audit log. POMS itself doesn't read
// the manifest; this exists purely so the EOD compare and the dashboard can
// look up "what params were these runs?" without parsing the audit body.
#pragma once

#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>

namespace gb {

inline void write_manifest(const std::string& path, std::string_view json) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f) throw std::runtime_error("write_manifest: cannot open " + path);
    if (!json.empty()) {
        const std::size_t n = std::fwrite(json.data(), 1, json.size(), f);
        if (n != json.size()) {
            std::fclose(f);
            throw std::runtime_error("write_manifest: short write to " + path);
        }
    }
    std::fputc('\n', f);
    std::fclose(f);
}

// Tiny helper for runners that want to escape a string for JSON inclusion.
// No unicode handling — only the bytes a CLI flag is likely to contain.
inline std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", unsigned(c));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

} // namespace gb
