#pragma once
#include <atomic>

namespace hellboy::fps {
inline std::atomic_bool enabled{false};
void Load(const void* table);
void Save(void* table);
void Observe(bool playing);  // Guest thread, before swap.
void Present();              // Once per host frame under UiLock.
}
