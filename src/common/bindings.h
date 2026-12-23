#pragma once
#include <array>
#include <string>

namespace input { struct Pad; }

namespace hellboy::bindings {
inline constexpr int kAttackAlt = 24, kAim = 27;
inline constexpr int kRows = kAim + 1;
inline constexpr int kMinSensitivity = 10, kMaxSensitivity = 300, kSensitivityStep = 5;
std::array<int, kRows> Snapshot();
float AimScale();
bool AutoAim();
void Merge(input::Pad& pad, const std::array<bool, 256>& keys);
void Load(const void* table);
void Save(void* table);

void Open();
void Close();
void Defaults();
int DraftSensitivity();
void SetSensitivity(int percent);
bool DraftAutoAim();
void ToggleAutoAim();
bool Bind(int row, int vk);  // Zero clears the binding.
bool Dirty();
bool Apply();
const char* Label(int row);
std::string Value(int row);
std::string Status();
}
