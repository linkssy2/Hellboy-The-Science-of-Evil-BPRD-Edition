#pragma once
#include <string>

namespace hellboy::graphics {
inline constexpr int kBasicRows = 8;
inline constexpr int kRows = kBasicRows + 6;
void Load(const void* table);
void Save(void* table);
const char* Label(int row);
std::string Value(int row);
const char* Hint(int row);
std::string Status();

void Open();
void Close();  // Discard unconfirmed changes.
void Update();
void Cycle(int row, int direction);
void Defaults();
void Apply();  // A second, separate press keeps a display preview.
void Revert();
bool Previewing();
bool CanApply();
bool Dirty();
}
