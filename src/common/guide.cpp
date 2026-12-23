#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>

#include <array>
#include <string>
#include "app/app.h"
#include "xam/marketplace.h"
#include "xam/xam.h"

namespace hellboy { HICON CopyGuideIcon(); }

namespace kernel {
namespace {
using namespace xam;

std::wstring Wide(const std::string& utf8) {
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), nullptr, 0);
    std::wstring s(n, 0);
    if (n) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), int(utf8.size()), s.data(), n);
    return s;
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
    constexpr int first = 100;
    std::array<TASKDIALOG_BUTTON, 4> buttons{};
    std::array<std::wstring, 4> labels;
    if (!a[3] || a[3] > buttons.size() || !a[4] || a[5] >= a[3] || !a[7]) return kErrorInvalidParameter;
    const auto heading = GuestText(a[1]);
    const auto text = GuestText(a[2]);
    for (uint32_t i = 0; i < a[3]; i++) {
        labels[i] = GuestText(R32(a[4] + i * 4));
        if (labels[i].empty()) return kErrorInvalidParameter;
        buttons[i] = {first + int(i), labels[i].c_str()};
    }
    TASKDIALOGCONFIG d{};
    d.pszMainInstruction = heading.c_str();
    d.pszContent = text.c_str();
    d.cButtons = a[3];
    d.pButtons = buttons.data();
    d.nDefaultButton = first + int(a[5]);
    int selected = 0;
    auto result = Dialog(d, selected);
    W32(a[7], result == kErrorSuccess ? uint32_t(selected - first) : UINT32_MAX);
    return Complete(a[8], result);
}
}  // namespace kernel
