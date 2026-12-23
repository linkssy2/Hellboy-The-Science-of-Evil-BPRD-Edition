#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifdef _WIN32
#include <windows.h>
#include <commctrl.h>
#else
#include <SDL3/SDL.h>
#include <codecvt>
#include <locale>
constexpr uint32_t ERROR_CANCELLED = 1223, ERROR_NOT_LOGGED_ON = 1245;
#endif

#include <array>
#include <string>
#include "app/app.h"
#include "xam/marketplace.h"
#include "xam/xam.h"

#ifdef _WIN32
namespace hellboy { HICON CopyGuideIcon(); }
#endif

namespace kernel {
namespace {
using namespace xam;

std::wstring Wide(const std::string& utf8) {
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), nullptr, 0);
    std::wstring s(n, 0);
    if (n) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), s.data(), n);
    return s;
#else
    return std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>>({}, L"?").from_bytes(utf8);
#endif
}

std::wstring GuestText(uint32_t va) {
    std::wstring text;
    for (size_t i = 0; va && i < 2048 && va <= UINT32_MAX - 2; i++, va += 2) {
        if (!mem::IsCommitted(va) || !mem::IsCommitted(va + 1)) break;
        uint16_t c = R16(va);
        if (!c) break;
        text += wchar_t(c);
    }
    return text;
}

// Native dialogs pump their own messages even if the guest waits for a button before its next frame.
#ifdef _WIN32
uint32_t Dialog(TASKDIALOGCONFIG& d, int& selected) {
    d.cbSize = sizeof(d);
    d.hwndParent = static_cast<HWND>(app::Window());
    d.pszWindowTitle = app::kGame.title;
    d.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW | TDF_ALLOW_DIALOG_CANCELLATION;
    HICON icon = hellboy::CopyGuideIcon();
    if (icon) {
        d.dwFlags |= TDF_USE_HICON_MAIN;
        d.hMainIcon = icon;
    }
    Notify(kNotifyUi, 1);
    HRESULT hr = TaskDialogIndirect(&d, &selected, nullptr, nullptr);
    Notify(kNotifyUi, 0);
    if (icon) DestroyIcon(icon);
    if (FAILED(hr)) return kErrorFunctionFailed;
    return selected == IDCANCEL ? ERROR_CANCELLED : kErrorSuccess;
}

uint32_t Info(const wchar_t* title, const std::wstring& content) {
    TASKDIALOGCONFIG d{};
    d.pszMainInstruction = title;
    d.pszContent = content.c_str();
    d.dwCommonButtons = TDCBF_OK_BUTTON;
    int selected = 0;
    return Dialog(d, selected);
}

#else
uint32_t Dialog(const std::wstring& heading, const std::wstring& content, const std::wstring* labels,
                uint32_t count, uint32_t initial, int& selected) {
    std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> convert("?", L"?");
    auto title = convert.to_bytes(heading);
    auto body = convert.to_bytes(content);
    std::array<std::string, 4> text;
    std::array<SDL_MessageBoxButtonData, 4> buttons{};
    for (uint32_t i = 0; i < count; ++i) {
        text[i] = convert.to_bytes(labels[i]);
        buttons[i] = {i == initial ? unsigned(SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT) : 0u, int(i), text[i].c_str()};
    }
    SDL_MessageBoxData data{SDL_MESSAGEBOX_INFORMATION, static_cast<SDL_Window*>(app::Window()),
                            title.c_str(), body.c_str(), int(count), buttons.data(), nullptr};
    struct Request { const SDL_MessageBoxData* data; int* choice; bool ok; } request{&data, &selected, false};
    Notify(kNotifyUi, 1);
    SDL_RunOnMainThread([](void* arg) {
        auto& request = *static_cast<Request*>(arg);
        request.ok = SDL_ShowMessageBox(request.data, request.choice);
    }, &request, true);
    Notify(kNotifyUi, 0);
    if (!request.ok) return kErrorFunctionFailed;
    return selected < 0 ? ERROR_CANCELLED : kErrorSuccess;
}

uint32_t Info(const wchar_t* title, const std::wstring& content) {
    int selected = -1;
    const std::wstring button = L"OK";
    return Dialog(title, content, &button, 1, 0, selected);
}
#endif

uint32_t Offline(const wchar_t* title) {
    Info(title, L"This feature requires Xbox Live. You are playing with a local profile.");
    return ERROR_NOT_LOGGED_ON;
}
}  // namespace

XAM_EXPORT(0x2BE, XamShowSigninUIp) {
    if (a[0] != 0 && a[0] != kUserIndexNone && a[0] != UINT32_MAX) return kErrorNoSuchUser;
    if (a[1] > 1) return kErrorNoSuchUser;
    if (a[2] & 1) return Offline(L"Xbox Live sign-in");
    const auto result = Info(L"Signed in locally", Wide(kGamertag));
    if (result == kErrorSuccess) Notify(kNotifySigninChanged, 1);
    return result;
}

XAM_EXPORT(0x2C5, XamShowAchievementsUI) {
    if (a[0] != 0) return kErrorNoSuchUser;
    std::wstring lines;
    unsigned earned = 0, total = 0;
    for (const auto& achievement : Achievements()) {
        total += achievement.gamerscore;
        if (achievement.unlocked) earned += achievement.gamerscore;
        lines += achievement.unlocked ? L"\u2713 " : L"\u2013 ";
        lines += Wide(achievement.name) + L"  (" + std::to_wstring(achievement.gamerscore) + L"G)\n";
    }
    if (lines.empty()) return kErrorNotFound;
    const auto heading = L"Achievements   " + std::to_wstring(earned) + L" / " + std::to_wstring(total) + L"G";
    return Info(heading.c_str(), lines);
}

XAM_EXPORT(0x2C7, XamShowMarketplaceUI) {
    std::wstring lines;
    for (const auto& name : InstalledContentNames()) lines += Wide(name) + L"\n";
    if (lines.empty()) lines = L"No verified add-ons are installed.\n";
    lines += L"\nPlay installed chapters from Single Player \u2192 Downloads. Online purchases are unavailable.";
    return Info(L"Local add-ons", lines);
}

XAM_EXPORT(0x2C8, XamShowPlayersUI) {
    return Info(L"Players", Wide(kGamertag) + L"  (local)\n\nNo Xbox Live players are connected.");
}

XAM_EXPORT(0x2C0, XamShowMessagesUI)       { return Offline(L"Messages"); }
XAM_EXPORT(0x2C2, XamShowQuickChatUI)      { return Offline(L"Quick chat"); }
XAM_EXPORT(0x2C3, XamShowVoiceMailUI)      { return Offline(L"Voice messages"); }
XAM_EXPORT(0x2CC, XamShowMessageComposeUI) { return Offline(L"Compose message"); }
XAM_EXPORT(0x2CD, XamShowGameInviteUI)     { return Offline(L"Game invitation"); }
XAM_EXPORT(0x2CE, XamShowFriendRequestUI)  { return Offline(L"Friend request"); }

XAM_EXPORT(0x2CA, XamShowMessageBoxUI) {
    std::array<std::wstring, 4> labels;
    if (!a[3] || a[3] > labels.size() || !a[4] || a[5] >= a[3] || !a[7]) return kErrorInvalidParameter;
    const auto heading = GuestText(a[1]);
    const auto text = GuestText(a[2]);
    for (uint32_t i = 0; i < a[3]; i++) {
        labels[i] = GuestText(R32(a[4] + i * 4));
        if (labels[i].empty()) return kErrorInvalidParameter;
    }
#ifdef _WIN32
    constexpr int first = 100;
    std::array<TASKDIALOG_BUTTON, 4> buttons{};
    for (uint32_t i = 0; i < a[3]; ++i) buttons[i] = {first + int(i), labels[i].c_str()};
    TASKDIALOGCONFIG d{};
    d.pszMainInstruction = heading.c_str();
    d.pszContent = text.c_str();
    d.cButtons = a[3];
    d.pButtons = buttons.data();
    d.nDefaultButton = first + int(a[5]);
    int selected = 0;
    auto result = Dialog(d, selected);
#else
    constexpr int first = 0;
    int selected = -1;
    auto result = Dialog(heading, text, labels.data(), a[3], a[5], selected);
#endif
    W32(a[7], result == kErrorSuccess ? uint32_t(selected - first) : UINT32_MAX);
    return Complete(a[8], result);
}
}  // namespace kernel
