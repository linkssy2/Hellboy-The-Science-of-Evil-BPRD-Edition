// Exercise the exported calls with deterministic dialog choices on the test thread.
#undef NDEBUG
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <cassert>
#include <string>
#include "app/app.h"
#include "xam/xam.h"

static int choice = IDOK;
static std::wstring content;
static bool visible;
static uint8_t memory[8192];
static HRESULT TestDialog(const TASKDIALOGCONFIG* d, int* button, int*, BOOL*) {
    assert(visible && d->cbSize == sizeof(*d));
    content = d->pszContent;
    if (d->cButtons) {
        assert(d->cButtons == 2 && d->nDefaultButton == 100);
        assert(!wcscmp(d->pButtons[1].pszButtonText, L"Non"));
    }
    *button = choice;
    return S_OK;
}
#define TaskDialogIndirect TestDialog
#include "../src/common/guide.cpp"
#undef TaskDialogIndirect

namespace hellboy { HICON CopyGuideIcon() { return nullptr; } }
namespace app {
const GameInfo kGame{.title = L"Test"};
void* Window() { return nullptr; }
}
namespace mem { bool IsCommitted(uint32_t p) { return p < sizeof(memory); } }
namespace logx { void Write(Level, const char*, ...) {} }
namespace xam {
void Notify(uint32_t id, uint32_t value) {
    if (id == kNotifyUi) {
        assert(visible != bool(value));
        visible = value != 0;
    } else assert(id == kNotifySigninChanged && value == 1);
}
uint32_t Complete(uint32_t ov, uint32_t result, uint32_t) {
    if (!ov) return result;
    kernel::W32(ov, result);
    return kErrorIoPending;
}
std::vector<std::string> InstalledContentNames() { return {"Disposable Army", "Out of Gas"}; }
std::vector<Achievement> Achievements() { return {{.gamerscore=5, .name="Test", .unlocked=1}}; }
}
namespace kernel {
uint8_t* g_base = memory;
ExportFn exports[1024]{};
void RegisterExport(Library lib, uint32_t ordinal, ExportFn fn) {
    assert(lib == Library::Xam && ordinal < std::size(exports));
    if (ordinal == 0x217 || ordinal == 0x218 || (ordinal >= 0x2BE && ordinal <= 0x2CE))
        exports[ordinal] = fn;
}
}
#include "xam/user.cpp"

static uint32_t call(uint32_t ordinal, std::initializer_list<uint64_t> args = {}) {
    PPCContext ctx{};
    ctx.r[1] = 0x100;
    std::copy(args.begin(), args.end(), ctx.r + 3);
    assert(kernel::exports[ordinal]);
    kernel::exports[ordinal](ctx, memory);
    assert(!visible);
    return uint32_t(ctx.r[3]);
}

int main() {
    using namespace kernel;
    assert(!call(0x217, {xam::kOfflineXuid}) && !call(0x218, {xam::kOfflineXuid}));
    assert(!call(0x2BE, {0, 1}) && call(0x2BE, {0, 2}) == xam::kErrorNoSuchUser);
    assert(!call(0x2C5) && content.find(L"Test") != std::wstring::npos);
    assert(!call(0x2C7) && content.find(L"Out of Gas") != std::wstring::npos);
    assert(!call(0x2C8) && content.find(L"Player") != std::wstring::npos);
    for (auto ord : {0x2C0, 0x2C2, 0x2C3, 0x2CC, 0x2CD, 0x2CE})
        assert(call(ord) == ERROR_NOT_LOGGED_ON);
    W32(0x300, 0x400);
    W32(0x304, 0x410);
    for (int i = 0; i < 3; ++i) {
        W16(0x400 + 2 * i, L"Oui"[i]);
        W16(0x410 + 2 * i, L"Non"[i]);
    }
    const std::initializer_list<uint64_t> box = {0, 0, 0, 2, 0x300, 0, 0, 0x500};
    choice = 101;
    assert(!call(0x2CA, box) && R32(0x500) == 1);
    choice = IDCANCEL;
    W32(0x100 + kFirstStackArg, 0x600);
    assert(call(0x2CA, box) == xam::kErrorIoPending);
    assert(R32(0x500) == UINT32_MAX && R32(0x600) == ERROR_CANCELLED);
    assert(call(0x2CA) == ERROR_INVALID_PARAMETER);
    std::puts("PASS Guide dialogs, offline service responses, message choices, cancel and completion");
}
