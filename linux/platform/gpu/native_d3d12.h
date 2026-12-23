#pragma once
// Native ELF COM headers supplied by vkd3d. No Win32 or Wine runtime is used.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <vkd3d_windows.h>
#include <vkd3d_d3d12.h>
#include <type_traits>
#include <utility>
#include <memory>

inline constexpr D3D12_RESOURCE_STATES D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE =
    D3D12_RESOURCE_STATES(int(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) | int(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));

#ifndef IID_PPV_ARGS
#define IID_PPV_ARGS(pp) __vkd3d_uuidof<std::remove_reference_t<decltype(**(pp))>>(), reinterpret_cast<void**>(pp)
#endif

namespace Microsoft::WRL {
template<class T> class ComPtr {
    T* p_ = nullptr;
public:
    ComPtr() = default;
    ComPtr(std::nullptr_t) {}
    ComPtr(T* p) : p_(p) { if (p_) p_->AddRef(); }
    ComPtr(const ComPtr& p) : ComPtr(p.p_) {}
    ComPtr(ComPtr&& p) noexcept : p_(std::exchange(p.p_, nullptr)) {}
    ~ComPtr() { Reset(); }
    ComPtr& operator=(const ComPtr& p) { if (this != std::addressof(p)) *this = p.p_; return *this; }
    ComPtr& operator=(ComPtr&& p) noexcept { if (this != std::addressof(p)) { Reset(); p_ = std::exchange(p.p_, nullptr); } return *this; }
    ComPtr& operator=(T* p) { if (p) p->AddRef(); Reset(); p_ = p; return *this; }
    ComPtr& operator=(std::nullptr_t) { Reset(); return *this; }
    T* Get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T** operator&() { Reset(); return &p_; }
    void Reset() { if (auto* p = std::exchange(p_, nullptr)) p->Release(); }
    void Attach(T* p) { Reset(); p_ = p; }
    T* Detach() { return std::exchange(p_, nullptr); }
};
}
