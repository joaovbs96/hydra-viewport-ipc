// The settings layer against OpenUSD's own reader: every value arrives with the right type and unchanged.
#include "settings_prim.h"

#include <pxr/base/vt/value.h>
#include <pxr/usd/sdf/attributeSpec.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/path.h>

#include <cstdio>

PXR_NAMESPACE_USING_DIRECTIVE

int main()
{
    struct Case { char const *text; VtValue want; };
    std::vector<Case> const cases = {
        {"true", VtValue(true)}, {"false", VtValue(false)},
        {"64", VtValue(64)}, {"-1", VtValue(-1)}, {"2147483647", VtValue(2147483647)}, {"4294967296", VtValue(4294967296.0f)},
        {"0.5", VtValue(0.5f)}, {"-0.25", VtValue(-0.25f)}, {".5", VtValue(0.5f)}, {"5.", VtValue(5.0f)}, {"1e3", VtValue(1000.0f)}, {"2.5e-1", VtValue(0.25f)},
        {"", VtValue(std::string())}, {"-", VtValue(std::string("-"))}, {".", VtValue(std::string("."))}, {"e", VtValue(std::string("e"))},
        {"1-2", VtValue(std::string("1-2"))}, {"26.08.1", VtValue(std::string("26.08.1"))},
        {"..\\new\\table.ocio", VtValue(std::string("..\\new\\table.ocio"))},
        {"a \"b\" c", VtValue(std::string("a \"b\" c"))}, {"one\ntwo\r\n", VtValue(std::string("one\ntwo\r\n"))},
    };
    std::vector<std::pair<std::string, std::string>> values;
    for (size_t i = 0; i < cases.size(); ++i) values.push_back({"test:v" + std::to_string(i), cases[i].text});

    SdfLayerRefPtr const layer = SdfLayer::CreateAnonymous("settings.usda");
    if (!layer->ImportFromString(settings::Layer(values))) { std::printf("FAIL the layer does not parse\n"); return 1; }
    int failed = 0;
    for (size_t i = 0; i < cases.size(); ++i) {
        SdfAttributeSpecHandle const attr = layer->GetAttributeAtPath(SdfPath(std::string(settings::kPrimPath) + "." + values[i].first));
        bool const ok = attr && attr->GetDefaultValue() == cases[i].want;
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", cases[i].text);
        if (!ok) ++failed;
    }
    return failed ? 1 : 0;
}
