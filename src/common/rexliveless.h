#pragma once
#include <filesystem>

namespace hellboy {
bool InitGuide(const std::filesystem::path& portable, std::filesystem::path& selected, std::string& error);
void DrawGuide(double fps);
void ShutdownGuide();
}
