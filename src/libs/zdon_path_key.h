#pragma once

// Z-DON: one spelling per file, for the texture caches' maps: path.lexically_normal().generic_string(). A screen load
// asks for a few thousand of them and nearly every path already is normal, so that case only copies the characters
// (lexically_normal builds the path again part by part, about a tenth of a screen load).

#include <filesystem>
#include <string>
#include <string_view>
#include <type_traits>

namespace zdon_path {
    // whether s has no empty, "." or ".." part, so that lexically_normal would only change the separators; on Windows
    // ASCII only (the conversion of anything else is left to the standard library)
    template<typename Ch>
    bool is_normal(std::basic_string_view<Ch> s) {
        if (s.empty()) {
            return false;
        }
        size_t part = 0; // length of the current part
        bool dots = true;
        for (size_t i = 0; i < s.size(); ++i) {
            const Ch c = s[i];
#ifdef _WIN32
            if (static_cast<std::make_unsigned_t<Ch>>(c) >= 0x80) {
                return false;
            }
            const bool separator = c == Ch('/') || c == Ch('\\');
#else
            const bool separator = c == Ch('/');
#endif
            if (!separator) {
                dots = dots && c == Ch('.');
                ++part;
                continue;
            }
            if (i > 0 && (part == 0 || (dots && part <= 2))) {
                return false;
            }
            part = 0;
            dots = true;
        }
        return part == 0 || !dots || part > 2;
    }

    inline std::string key(const std::filesystem::path& p) {
        const auto& native = p.native();
        if (!is_normal(std::basic_string_view<std::filesystem::path::value_type>(native))) {
            return p.lexically_normal().generic_string();
        }
#ifdef _WIN32
        std::string out(native.size(), '\0');
        for (size_t i = 0; i < native.size(); ++i) {
            out[i] = native[i] == L'\\' ? '/' : static_cast<char>(native[i]);
        }
        return out;
#else
        return native;
#endif
    }

    inline std::string key(std::string path) {
        if (!is_normal(std::string_view(path))) {
            return std::filesystem::path(path).lexically_normal().generic_string();
        }
#ifdef _WIN32
        for (char& c : path) {
            c = c == '\\' ? '/' : c;
        }
#endif
        return path;
    }
} // namespace zdon_path
