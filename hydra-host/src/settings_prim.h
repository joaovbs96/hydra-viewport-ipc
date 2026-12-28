// A render settings prim from key=value pairs (the --setting flags). The keys are the renderer's, unknown here.
#pragma once
#include <charconv>
#include <regex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace settings {

// The type a value has in the layer: what looks like a truth value or a number is one, the rest is a string.
inline char const *TypeOf(std::string const &s)
{
    static std::regex const number("-?([0-9]+\\.?[0-9]*|\\.[0-9]+)([eE][-+]?[0-9]+)?");
    if (s == "true" || s == "false") return "bool";
    int i = 0;
    char const *const end = s.data() + s.size();
    auto const [last, err] = std::from_chars(s.data(), end, i);
    if (err == std::errc() && last == end) return "int";
    return std::regex_match(s, number) ? "float" : "string";
}

// A string between double quotes, with the escapes of a usda layer.
inline std::string Quoted(std::string const &s)
{
    std::string q = "\"";
    for (char const c : s) {
        if (c == '\n') q += "\\n";
        else if (c == '\r') q += "\\r";
        else { if (c == '"' || c == '\\') q += '\\'; q += c; }
    }
    return q + '"';
}

// The host's own settings prim: a path no scene uses, so that a scene's RenderSettings (often
// /Render/Settings) never composes into the settings of the app.
inline constexpr char const *kPrimPath = "/__HydraHost/Settings";

// A layer with that prim and the given attributes (namespaced or declared setting keys).
inline std::string Layer(std::vector<std::pair<std::string, std::string>> const &values)
{
    std::string t = "#usda 1.0\ndef Scope \"__HydraHost\"\n{\n    def RenderSettings \"Settings\"\n    {\n";
    for (auto const &[key, value] : values) {
        std::string const type = TypeOf(value);
        t += "        " + type + " " + key + " = " + (type == "string" ? Quoted(value) : value) + "\n";
    }
    return t + "    }\n}\n";
}

}  // namespace settings
