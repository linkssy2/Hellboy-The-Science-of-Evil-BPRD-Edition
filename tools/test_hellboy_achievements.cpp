// Adapted from the Crackdown fixture. Headless title ABI -> XAM -> Guide -> RexLiveless report. See verify_achievements.ps1.
// No real HTTP implementation, game process, platform user or player storage.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#include <array>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <nlohmann/json.hpp>
#include "core/log.h"
#include "cpu/ppc_ops.h"
#include "xex/xex.h"
#include "xam/xam.h"
#include "guide_dialog.h"
#include "audio.h"
#include "file_picker.h"
#include "guest.h"
#include "http.h"
#include "image.h"
#include "live_sessions.h"
#include "live_stats.h"

namespace fs = std::filesystem;
namespace {
[[noreturn]] void Fail(const char* why, int line) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, why);
    std::exit(1);
}
#define CHECK(condition) do { if (!(condition)) Fail(#condition, __LINE__); } while (0)
[[noreturn]] void Unexpected() { Fail("unexpected platform call", 0); }
xex::Image disc;
std::string data;
uint8_t ram[131072];
constexpr uint64_t kOne = 0x0009000000000100, kTwo = 0x0009000000000200;
rexglue_guide::Backend* primary;
std::set<uint16_t> accepted;
unsigned score, titles, attempts, toasts, uploads;
std::string failed_request;
bool expect_save_error;
}

namespace kernel {
using namespace xam;
const xex::Image& LoadedImage() { return disc; }
const std::string& DataDir() { return data; }
uint8_t* g_base = ram;
ObjectRef FromHandle(uint32_t h) { CHECK(!h); return {}; }
int32_t SetEvent(Object&) { Unexpected(); }
Thread* Current() { Unexpected(); }
void QueueApc(Thread&, uint32_t, uint32_t, uint32_t, uint32_t) { Unexpected(); }
ExportFn start;
void RegisterExport(Library lib, uint32_t ordinal, ExportFn fn) {
    CHECK(lib == Library::Xam && ordinal == 0x1F7);
    start = fn;
}
void ReportMessage(uint32_t, uint32_t) { Unexpected(); }
#include "start.inc"
}
namespace xam {
using namespace kernel;
bool StatsMessage(uint32_t, uint32_t, uint32_t&) { return false; }
#include "complete.inc"
}
#include "wrappers.inc"

namespace logx {
void Write(Level level, const char*, ...) { CHECK(level != Level::Error || expect_save_error); }
}
namespace app {
std::filesystem::path ExeDir() { Unexpected(); }
}
namespace rexglue_guide {
namespace audio {
void Play(assets::Sound sound) {
    if (sound == assets::Sound::kAchievement) {
        CHECK(!assets::SoundWav(sound).empty());
        ++toasts;
    }
}
void SetEnabled(bool) {}
void Shutdown() {}
}
namespace guest {
bool ValidRange(uint32_t addr, size_t len) { return addr && uint64_t(addr) + len <= sizeof(ram); }
uint8_t* At(uint32_t addr, size_t len) { CHECK(ValidRange(addr, len)); return ram + addr; }
void Check(const void* p, size_t len) {
    const uintptr_t offset = uintptr_t(p) - uintptr_t(ram);
    if (offset < sizeof(ram)) CHECK(ValidRange(uint32_t(offset), len));
}
void CompleteOverlapped(uint32_t ov, uint32_t result, std::optional<uint32_t> extended, std::optional<uint32_t> len) {
    CHECK(extended == result);
    xam::Complete(ov, result, len.value());
}
void CallOriginal(const char*, PPCContext&, uint8_t*) { Unexpected(); }
void InstallExports() { Unexpected(); }
void Shutdown() { Unexpected(); }
uint32_t RunningTitleId() { return disc.title_id; }
void Broadcast(uint32_t, uint32_t) { Unexpected(); }
}
namespace file_picker {
void ChoosePicture(Done) { Unexpected(); }
}
namespace sessions {
void WithdrawHosted(const LiveSnapshot&) { Unexpected(); }
void RefreshFriendSessions() {}
std::string HostedSessionId() { Unexpected(); }
std::string HostGamertag(uint64_t) { Unexpected(); }
bool AcceptInvite(const std::string&, uint64_t, std::string*) { Unexpected(); }
}
namespace stats {
std::vector<Leaderboard> Leaderboards() { return {}; }
Board TopRows(uint32_t) { Unexpected(); }
}
namespace live {
void Attach(int user, Backend* backend) { if (!user) primary = backend; }
void Pump() {}
LiveSnapshot Snapshot(int user) { return !user && primary ? primary->Snapshot() : LiveSnapshot{}; }
void NotifySigninChanged() {}
void Connection::Update(const Backend*) {}
void Post(std::function<void(Backend&)>) { Unexpected(); }
}
namespace http {
bool ParseUrl(const std::string&, Endpoint*) { return true; }
Worker::Worker() = default;
Worker::~Worker() = default;
size_t Worker::pending() const { return 0; }
void Worker::Pump() {}
void Worker::Post(Endpoint, std::string method, std::string path, std::string body,
                  std::string token, Done done, std::string) {
    using nlohmann::json;
    Response reply{200, "{}"};
    if (path == "/api/account/login") {
        CHECK(token.empty());
        if (json::parse(body).at("gamertag") == "Other")
            reply.body = R"({"token":"other","profile":{"xuid":"0009000000000200","gamertag":"Other"}})";
        else
            reply.body = R"({"token":"fixture","profile":{"xuid":"0009000000000100","gamertag":"Fixture"}})";
    } else if (path == "/api/titles/4B4E07D3/report") {
        CHECK(method == "POST" && token == (primary->me().xuid == kOne ? "fixture" : "other"));
        const auto report = json::parse(body);
        CHECK(report.at("name") == "Hellboy: The Science of Evil" && report.at("achievements_total") == 31);
        CHECK(report.at("gamerscore_total") == score);
        ++titles;
    } else if (path == "/api/achievements") {
        CHECK(method == "POST" && token == (primary->me().xuid == kOne ? "fixture" : "other"));
        const auto report = json::parse(body);
        CHECK(report.at("title_id") == "4B4E07D3");
        std::map<uint16_t, xam::Achievement> pending;
        for (const auto& a : xam::Achievements())
            if (a.unlocked && a.pending_xuid == primary->me().xuid && !accepted.count(a.id)) pending.emplace(a.id, a);
        CHECK(!pending.empty());
        if (++attempts == 1) { reply.status = 503; failed_request = body; }
        if (attempts == 2) CHECK(failed_request == body && primary->me().xuid == kOne);
        for (const auto& row : report.at("achievements")) {
            const auto& a = pending.at(row.at("id").get<uint16_t>());
            CHECK(row.at("gamerscore") == a.gamerscore && row.at("label") == a.name);
            CHECK(row.at("unlocked") == a.unlocked);
            if (reply.status == 200) CHECK(accepted.insert(a.id).second);
            pending.erase(a.id);
        }
        CHECK(pending.empty());
    } else if (path != "/api/account/logout" && path != "/api/sync" && method != "GET") {
        Unexpected();
    }
    if (done) done(reply);
}
}
}

static void WriteAwards(const std::vector<uint16_t>& ids, uint32_t user = 0, uint32_t result = 0) {
    std::array<PPCFunc*, 68> imports{};
    imports[67] = kernel::start;
    PPCContext ctx{};
    ctx.imports = imports.data();
    ctx.r[1] = 0x8000;
    ctx.r[3] = ids.size();
    ctx.r[4] = 0x1000;
    ctx.r[5] = 0x2000;
    ctx.lr = 0x822F7850;
    kernel::W32(0x2000, 997);
    for (unsigned i = 0; i < ids.size(); ++i) {
        kernel::W32(0x1000 + i * 8, user);
        kernel::W32(0x1004 + i * 8, ids[i]);
    }
    __imp__sub_82549B18(ctx, ram);
    CHECK(ctx.r[3] == 997 && ctx.r[1] == 0x8000 && ctx.lr == 0x822F7850);
    CHECK(kernel::R32(0x2000) == result && kernel::R32(0x2018) == result);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    CHECK(argc == 2 || argc == 3);
    std::ifstream f("assets/default.xex", std::ios::binary);
    std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(f), {});
    std::string error;
    CHECK(disc.Load(bytes, error) && disc.title_id == 0x4B4E07D3);
    bool write = false;
    for (const auto& lib : disc.import_libraries)
        if (lib.name == "xam.xex") for (const auto& imp : lib.imports)
            if (imp.function && imp.record == 0x82145CB0 && imp.ordinal == 0x1F7) write = true;
    CHECK(write);
    if (argc == 3) {
        CHECK(std::string_view(argv[1]) == "--reload");
        CHECK(fs::path(argv[2]).filename().string().starts_with("scratch-"));
        data = argv[2];
        const auto state = xam::Achievements();
        CHECK(state.size() == 31 && state[0].unlocked && state[1].unlocked);
        CHECK(!state[0].pending_xuid && state[1].pending_xuid == kOne);
        CHECK(!state[2].unlocked && xam::TakeUnlocked().empty());
        std::puts("PASS fresh process retained offline status and pending owner");
        return 0;
    }
    const auto name = "scratch-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = fs::absolute(fs::path(argv[1]) / name);
    CHECK(fs::create_directory(root));
    data = root.string();
    const auto list = xam::Achievements();
    std::set<uint16_t> ids;
    unsigned images = 0;
    for (const auto& a : list) {
        CHECK(ids.insert(a.id).second && !a.unlocked && !a.name.empty());
        if (!xam::AchievementImage(a.image).empty()) ++images;
        score += a.gamerscore;
    }
    std::printf("SPA definitions=%zu score=%u icons=%u\n", list.size(), score, images);
    CHECK(list.size() == 31 && images == list.size() && score == 1000);
    // The award loop at 822F7730 builds (user, id) pairs from this exact table.
    CHECK(disc.Contains(0x82027938, 31 * 4));
    for (size_t i = 0; i < list.size(); ++i)
        CHECK(disc.U32(0x82027938 + i * 4) == list[i].id);
    xam::SetAchievementOwner([]() -> uint64_t {
        const auto s = rexglue_guide::live::Snapshot();
        return s.signed_in ? s.me.xuid : 0;
    });
    _putenv_s("REXLIVELESS_MOCK", "0");
    _putenv_s("REXLIVELESS_SERVER", "");
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {1920, 1080};
    io.DeltaTime = .1f;
    io.Fonts->AddFontDefault();
    rexglue_guide::ConfigureFonts(io.Fonts);
    CHECK(io.Fonts->Build());
    std::puts("PASS Guide fonts");
    io.Fonts->SetTexID(reinterpret_cast<ImTextureID>(uintptr_t{1}));
    {
        rex::ui::IUISystem ui;
        rexglue_guide::Config c;
        c.title_name = "Hellboy: The Science of Evil";
        c.data_dir = root / "guide";
        c.sign_in_at_startup = [] { return false; };
        bool reject_first = true;
        c.create_texture = [&](uint32_t w, uint32_t h, const uint8_t* p) -> ImTextureID {
            CHECK(w == 64 && h == 64 && p && uploads < list.size());
            const auto png = xam::AchievementImage(list[uploads].image);
            int width, height;
            const auto rgba = rexglue_guide::image::Decode(png.data(), png.size(), &width, &height);
            CHECK(width == 64 && height == 64 && !std::memcmp(rgba.data(), p, rgba.size()));
            if (reject_first) {
                reject_first = false;
                return 0;
            }
            return reinterpret_cast<ImTextureID>(uintptr_t{++uploads + 1});
        };
        c.destroy_texture = [](ImTextureID) {};
        rexglue_guide::GuideDialog dialog(ui, std::move(c));
        std::set<uintptr_t> drawn;
        float icon_x;
        auto tick = [&](unsigned count) {
            while (count--) {
                ImGui::NewFrame();
                dialog.Draw(io);
                ImGui::Render();
                icon_x = -1;
                auto* data = ImGui::GetDrawData();
                for (int i = 0; i < data->CmdListsCount; ++i) {
                    const auto& buffer = *data->CmdLists[i];
                    for (const auto& cmd : buffer.CmdBuffer) {
                        if (!cmd.ElemCount || cmd.TextureId == io.Fonts->TexID) continue;
                        const auto id = reinterpret_cast<uintptr_t>(cmd.TextureId);
                        CHECK(id == toasts + 1 && id <= uploads + 1);
                        drawn.insert(id);
                        icon_x = buffer.VtxBuffer[cmd.VtxOffset + buffer.IdxBuffer[cmd.IdxOffset]].pos.x;
                    }
                }
            }
        };
        tick(12);
        std::puts("PASS Guide startup");
        CHECK(primary && !primary->signed_in() && !toasts);
        const auto first = list.front().id;
        WriteAwards({first}, 1);
        CHECK(xam::TakeUnlocked().empty());
        std::puts("PASS secondary user ignored");
        CHECK(fs::create_directory(root / "achievements.bin.new"));
        expect_save_error = true;
        WriteAwards({first}, 0, xam::kErrorFunctionFailed);
        std::puts("PASS blocked write");
        expect_save_error = false;
        CHECK(xam::TakeUnlocked().empty() && !xam::Achievements().front().unlocked);
        CHECK(fs::remove(root / "achievements.bin.new"));
        WriteAwards({first, first, 0xFFFF});
        std::puts("PASS offline duplicate and unknown");
        CHECK(xam::TakeUnlocked() == std::vector<uint16_t>{first});
        tick(1);
        CHECK(!reject_first && !uploads && icon_x < 0 && toasts == 1);
        tick(1);
        CHECK(uploads == 1 && icon_x > 800);
        tick(5);
        CHECK(icon_x > 0 && icon_x < 820);
        tick(38);
        CHECK(icon_x > 880);
        tick(20);
        CHECK(icon_x < 0);
        CHECK(toasts == 1 && uploads && !titles && !attempts);
        auto signIn = [&](const char* tag, uint64_t owner) {
            primary->SignIn(tag, "unused", [](const rexglue_guide::Result& r) { CHECK(r.ok); });
            CHECK(primary->connected() && primary->me().xuid == owner);
        };
        signIn("Fixture", kOne);
        tick(60);
        CHECK(titles == 1 && !attempts); // No retroactive claim on an offline achievement.
        WriteAwards({first, list[1].id});
        tick(51);
        CHECK(attempts == 1 && accepted.empty());
        primary->SignOut();
        const auto quoted = '"' + data + '"';
        CHECK(_spawnl(_P_WAIT, argv[0], "test.exe", "--reload", quoted.c_str(), nullptr) == 0);
        const auto pending = root / "achievements.bin.pending";
        std::string bytes;
        {
            std::ifstream in(pending, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        CHECK(!bytes.empty());
        auto damaged = bytes;
        damaged.back() ^= 1;
        std::ofstream(pending, std::ios::binary) << damaged;
        xam::UseAchievementsFile("");
        CHECK(xam::Achievements()[1].unlocked && !xam::Achievements()[1].pending_xuid);
        std::ofstream(pending, std::ios::binary) << bytes;
        xam::UseAchievementsFile("");
        CHECK(xam::Achievements()[1].pending_xuid == kOne);
        signIn("Other", kTwo);
        tick(65);
        CHECK(attempts == 1 && accepted.empty());
        primary->SignOut();
        signIn("Fixture", kOne);
        tick(60);
        CHECK(attempts == 2 && accepted == std::set<uint16_t>{list[1].id});
        xam::UseAchievementsFile("");
        CHECK(!xam::Achievements()[1].pending_xuid);
        primary->SignOut();
        signIn("Other", kTwo);
        std::vector<uint16_t> batch;
        for (size_t i = 2; i < list.size(); ++i) batch.push_back(list[i].id);
        WriteAwards(batch);
        CHECK(xam::TakeUnlocked() == batch);
        tick(125);
        CHECK(uploads == toasts && uploads < list.size());
        WriteAwards(batch);
        CHECK(xam::TakeUnlocked().empty());
        tick(2000);
        ids.erase(first);
        CHECK(attempts == 3 && accepted == ids);
        CHECK(toasts == list.size() && uploads == list.size() && drawn.size() == list.size());
        primary->SignOut();
        xam::UseAchievementsFile("");
        signIn("Other", kTwo);
        tick(60);
        CHECK(attempts == 3);
        primary->SignOut();
    }
    ImGui::DestroyContext();
    const auto saved = xam::Achievements();
    xam::UseAchievementsFile("");
    const auto restored = xam::Achievements();
    CHECK(fs::file_size(root / "achievements.bin") == 31 * 16 && fs::file_size(root / "achievements.bin.pending") == 0);
    CHECK(saved.size() == restored.size());
    for (size_t i = 0; i < saved.size(); ++i)
        CHECK(restored[i].unlocked && restored[i].unlocked == saved[i].unlocked);
    std::printf("PASS saved=%zu Guide notifications=%u texture uploads=%u synthetic accepted=%zu requests=%u (includes 503 retry)\n",
                restored.size(), toasts, uploads, accepted.size(), attempts);
    std::puts("PASS offline isolation, two-account ownership, duplicate writes, disk failure, reload and acknowledgement");
    fs::remove(root / "achievements.bin");
    fs::remove(root / "achievements.bin.pending");
    fs::remove(root / "guide" / "account.json");
    fs::remove(root / "guide");
    fs::remove(root);
}
