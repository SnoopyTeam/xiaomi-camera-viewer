#include <cassert>
#include <cstdio>
#include <string_view>

#include "ui/Locale.h"

int main() {
    using namespace xv::i18n;

    // English is the default, and every label passes through unchanged.
    chinese = false;
    assert(std::string_view(tr("File")) == "File");
    assert(std::string_view(tr("Traditional Chinese")) == "Traditional Chinese");
    assert(std::string_view(tr("Save clip")) == "Save clip");

    chinese = true;
    assert(std::string_view(tr("File")) == "檔案");
    assert(std::string_view(tr("Language")) == "語言");
    assert(std::string_view(tr("Profile %s")) == "畫質等級 %s");
    // A label the table does not know falls back to the English text.
    assert(std::string_view(tr("not in the map")) == "not in the map");
    assert(tr(nullptr) == nullptr);

    // Translated format strings keep their conversions in order.
    char buffer[256];
    std::snprintf(buffer, sizeof buffer, tr("%zu clips, %s to %s"), size_t(5), "A", "B");
    assert(std::string_view(buffer) == "5 段影片，A 至 B");

    chinese = false;
    assert(std::string_view(tr("Profile %s")) == "Profile %s");
    spanish = true;
    assert(std::string_view(tr("Language")) == "Idioma");
    assert(std::string_view(tr("Camera settings")) == "Ajustes de cámara");
    assert(std::string_view(tr("missing")) == "missing");
    assert(tr(nullptr) == nullptr);
    std::snprintf(buffer, sizeof buffer, tr("%zu clips, %s to %s"), size_t(5), "A", "B");
    assert(std::string_view(buffer) == "5 clips, de A a B");
    return 0;
}
