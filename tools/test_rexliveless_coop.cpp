// Production guest/session/network ABI against a real loopback mock HTTP service.
// Two synthetic clients use Hellboy's guest layouts. Their UDP handshake is a test protocol.
// Isolated ABI fixture. No game image, account server, production credentials or production writes.
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <thread>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include "guest.h"
#include "live.h"
#include "live_sessions.h"
#include "net.h"
#include "xam/xam.h"
#include "http.h"
using namespace rexglue_guide;
using namespace rexglue_guide::guest;
namespace {
constexpr size_t memory_size = 1024 * 1024;
uint8_t* ReserveMemory() {
#ifdef _WIN32
  auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x100000000ull, MEM_RESERVE, PAGE_NOACCESS));
  assert(p && VirtualAlloc(p, memory_size, MEM_COMMIT, PAGE_READWRITE));
#else
  auto* p = static_cast<uint8_t*>(mmap(nullptr, 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(p != MAP_FAILED && mprotect(p, memory_size, PROT_READ | PROT_WRITE) == 0);
#endif
  return p;
}
std::map<uint32_t, kernel::ExportFn> exports;
std::map<uint32_t, kernel::ObjectRef> objects;
std::set<uint32_t> allocations;
uint32_t next_handle = 100, next_alloc = 0x30000;
thread_local kernel::ThreadRef current;
std::mutex fixture_mutex;
std::atomic<int> event_state{0};
xex::Image image;
void Original(PPCContext& ctx, uint8_t*) { ctx.r[3] = 0xBEEF; }
uint32_t Invoke(uint32_t ordinal, std::initializer_list<uint32_t> args) {
  PPCContext ctx{}; ctx.r[1] = 0x10000;
  uint32_t i = 0;
  for (uint32_t value : args) {
    if (i < 8) ctx.r[3 + i] = value; else kernel::W32(0x10000 + 0x54 + (i - 8) * 8, value);
    ++i;
  }
  auto fn = kernel::FindExport(kernel::Library::Xam, ordinal); assert(fn); fn(ctx, kernel::g_base); return uint32_t(ctx.r[3]);
}
}
namespace kernel {
uint8_t* g_base = ReserveMemory();
void RegisterExport(Library, uint32_t ordinal, ExportFn fn) { exports[ordinal] = fn; }
ExportFn FindExport(Library, uint32_t ordinal) { auto it = exports.find(ordinal); return it == exports.end() ? nullptr : it->second; }
uint32_t NewHandle(ObjectRef object) { std::lock_guard lock(fixture_mutex); uint32_t h = next_handle++; objects[h] = std::move(object); return h; }
ObjectRef FromHandle(uint32_t h) { std::lock_guard lock(fixture_mutex); auto it = objects.find(h); return it == objects.end() ? nullptr : it->second; }
bool CloseHandle(uint32_t h) { std::lock_guard lock(fixture_mutex); return objects.erase(h) != 0; }
ThreadRef CurrentRef() { return current; }
int32_t SetEvent(Object& event) { event.signal = 1; event_state = 1; return 0; }
int32_t ResetEvent(Object& event) { event.signal = 0; event_state = 0; return 0; }
void QueueApc(Thread& thread, uint32_t routine, uint32_t a, uint32_t b, uint32_t c) {
  std::lock_guard lock(thread.apc_lock); thread.apcs.push_back({routine, a, b, c});
}
const xex::Image& LoadedImage() { return image; }
}
namespace mem {
bool IsCommitted(uint32_t address) { return address >= 0x1000 && address < memory_size; }
uint32_t AllocSystem(uint32_t size, uint32_t align) {
  next_alloc = (next_alloc + align - 1) & ~(align - 1);
  if (!size || next_alloc + size > memory_size) return 0;
  const uint32_t address = next_alloc; next_alloc += size; allocations.insert(address); return address;
}
void FreeSystem(uint32_t address) { allocations.erase(address); }
}
namespace xam { void Notify(uint32_t, uint32_t) {} }
namespace logx { void Write(Level, const char*, ...) {} }
namespace rexglue_guide::live {
void RequestGamercard(uint64_t) {}
unsigned sign_in_requests = 0;
TitlePage page = TitlePage::None;
void RequestSignIn() { ++sign_in_requests; }
void RequestPage(TitlePage requested) { page = requested; }
std::string LeaderboardBlockReason() { return {}; }
std::string LeaderboardBlocked() { return {}; }
const std::string& Build() { static const std::string value = "fixture"; return value; }
}
extern "C" REX_FUNC(__imp__XamShowKeyboardUI) { CallOriginal("__imp__XamShowKeyboardUI", ctx, base); }


namespace {
using json = nlohmann::json;
constexpr uint32_t object = 0x12000, message_buffer = 0x2000, session_info = 0x3000,
    attributes = 0x3400, search_output = 0x5000, search_size = 24 * 1326 + 8,
    address = 0x13000, remote_address = 0x13010, from_length = 0x13020, token_output = 0x13030,
    send_buffer = 0x13100, receive_buffer = 0x13200;
constexpr uint64_t host_xuid = 0x0009000000001001, joiner_xuid = 0x0009000000001002,
    third_xuid = 0x0009000000001003;
// Hellboy 8231DB30 and 8231F668 advertise and search for the same four-byte property and contexts.
constexpr uint32_t match_context = 0x800A, game_context = 0x800B, game_mode = 1, property = 0x10000002, filter_value = 7;
constexpr uint16_t title_port = 1000;  // 8231F35C, before any per-instance offset.
const auto qos_payload = [] {
  std::string data;
  for (int n = 0; n < 128; ++n) data.push_back(char(n));
  return data;
}();
http::Endpoint endpoint;
Backend* account = nullptr;
const auto begin = std::chrono::steady_clock::now();

void Require(bool condition, const char* phase) {
  if (!condition) throw std::runtime_error(phase);
}
void Equal(uint32_t result, uint32_t expected, const char* phase) {
  if (result != expected) {
    char error[256]; std::snprintf(error, sizeof(error), "%s: result=%08X expected=%08X", phase, result, expected);
    throw std::runtime_error(error);
  }
}
void Tick() {
  if (account) account->Update(std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count());
}
json Control(const std::string& path, const json& body = json::object()) {
  const auto response = http::Request(endpoint, "POST", path, body.dump(), "", "application/json", 3000);
  Require(response.status == 200, "fixture control request");
  return json::parse(response.body);
}
void Event(const std::string& name) {
  std::printf("PHASE %s\n", name.c_str()); std::fflush(stdout);
  Control("/fixture/event", {{"name", name}});
}
uint32_t Message(uint32_t id, uint32_t size, uint32_t overlapped = 0) {
  return Invoke(0x1F7, {0xFB, id, overlapped, message_buffer, size});
}
uint32_t achievement_calls = 0;
void LocalAchievement(PPCContext& ctx, uint8_t* base) {
  if (ctx.r[4] != 0xB0008) return Original(ctx, base);
  Require(base == kernel::g_base && ctx.r[3] == 0xFB && ctx.r[4] == 0xB0008 &&
          ctx.r[5] == 0x4100 && ctx.r[6] == message_buffer && ctx.r[7] == 8 &&
          Load32(At(message_buffer)) == 1 && Load32(At(message_buffer + 4)) == attributes &&
          !Load32(At(attributes)) && Load32(At(attributes + 4)) == 1, "preserve local achievement arguments");
  ++achievement_calls;
  ctx.r[3] = 0xBEEF;
}
void AchievementFallback(uint32_t expected) {
  Store32(At(message_buffer), 1); Store32(At(message_buffer + 4), attributes);
  Store32(At(attributes), 0); Store32(At(attributes + 4), 1);
  Equal(Message(0xB0008, 8, 0x4100), 0xBEEF, "return original XAM result");
  Equal(achievement_calls, expected, "forward achievement to XAM exactly once");
}
void SetAttributes() {
  Fill(At(message_buffer), 0, 32);
  Store32(At(message_buffer + 16), property); Store32(At(message_buffer + 20), 4);
  Store32(At(message_buffer + 24), attributes); Store32(At(attributes), filter_value);
  Equal(Message(0xB0007, 32), 0, "advertise title property");
  for (const auto& [id, value] : {std::pair{match_context, 1u}, std::pair{game_context, game_mode}}) {
    Fill(At(message_buffer), 0, 32);
    Store32(At(message_buffer + 16), id); Store32(At(message_buffer + 20), value);
    Equal(Message(0xB0006, 24), 0, "advertise title context");
  }
}
void Create(bool host) {
  Fill(At(message_buffer), 0, 32);
  Store32(At(message_buffer), object); Store32(At(message_buffer + 4), host ? 1067 : 1066);
  Store32(At(message_buffer + 8), 1); Store32(At(message_buffer + 12), 1);
  Store32(At(message_buffer + 20), session_info);
  Store32(At(message_buffer + 24), 0x3100);
  Equal(Message(0xB0010, 28, 0x4100), 997, host ? "create host" : "create joiner");
  Require(event_state && !Load32(At(0x4100)) && !Load32(At(0x4118)), "session creation completed");
}
uint32_t Member(uint64_t xuid, bool join, bool local = false) {
  Fill(At(message_buffer), 0, 20); Store32(At(message_buffer), object);
  Store32(At(message_buffer + 4), 1);
  Store32(At(message_buffer + (local ? 12 : 8)), attributes);
  if (local) Store32(At(attributes), 0); else Store64(At(attributes), xuid);
  // 8231F030 and 8231F954 both request private slots. Fall back to public when full.
  Store32(At(attributes + 8), 1); Store32(At(message_buffer + 16), attributes + 8);
  return Message(join ? 0xB0012 : 0xB0013, 20);
}
void Delete() {
  Store32(At(message_buffer), object); Equal(Message(0xB0011, 16), 0, "delete session");
}
uint32_t Search(uint32_t mode = game_mode, uint32_t size = search_size, uint32_t expected = 0, uint32_t value = filter_value) {
  Fill(At(message_buffer), 0, 32); Fill(At(attributes), 0, 0x40);
  Store32(At(message_buffer), 0); Store32(At(message_buffer + 8), 24);
  Store16(At(message_buffer + 12), 1); Store16(At(message_buffer + 14), 2);
  Store32(At(message_buffer + 16), attributes + 16);
  Store32(At(message_buffer + 20), attributes);
  Store32(At(message_buffer + 24), size); Store32(At(message_buffer + 28), search_output);
  Store32(At(attributes), match_context); Store32(At(attributes + 4), 1);
  Store32(At(attributes + 8), game_context); Store32(At(attributes + 12), mode);
  Store32(At(attributes + 16), property); At(attributes)[24] = 1;
  Store32(At(attributes + 32), value);
  // The guest issues B0016 with an XOVERLAPPED at 823EE04C after a local size query.
  Equal(Message(0xB0016, 32, 0x4100), 997, "title B0016 overlapped session search");
  Equal(Load32(At(0x4100)), expected & 0xFFFFu, "search completion status");
  Equal(Load32(At(0x4118)), expected, "search extended error");
  Require(event_state == 1, "search completion event signaled");
  return expected ? 0 : Load32(At(search_output));
}
uint32_t OpenSocket() {
  const uint32_t socket = Invoke(3, {1, 2, 2, 0}); Require(socket != 0xFFFFFFFF, "create UDP socket");
  Fill(At(address), 0, 16); Store16(At(address), 2); Store16(At(address + 2), title_port);
  Equal(Invoke(0xB, {1, socket, address, 16}), 0, "bind title port");
  Store32(At(attributes), 1); Equal(Invoke(6, {0, socket, 0x8004667E, attributes}), 0, "nonblocking UDP");
  return socket;
}
void Send(uint32_t socket, uint32_t destination, const std::string& packet) {
  Copy(At(send_buffer), packet.data(), packet.size());
  Equal(Invoke(0x18, {0, socket, send_buffer, uint32_t(packet.size()), 0, destination, 16}),
        uint32_t(packet.size()), "send peer datagram");
}
std::string Receive(uint32_t socket, std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    Tick(); Store32(At(from_length), 16);
    const uint32_t count = Invoke(0x14, {0, socket, receive_buffer, 512, 0, remote_address, from_length});
    if (count != 0xFFFFFFFF && count) return std::string(reinterpret_cast<char*>(At(receive_buffer)), count);
    if (count == 0xFFFFFFFF) Equal(Invoke(0x1B, {}), 10035, "receive would-block");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  throw std::runtime_error("peer UDP timeout");
}
void Exchange(uint32_t socket, const std::string& request, const std::string& expected) {
  Send(socket, address, request); Require(Receive(socket) == expected, "peer response payload");
}
void CheckHostQos(bool enabled = true, const std::string& payload = "") {
  Store32(At(attributes), session_info);
  Store32(At(attributes + 4), session_info + 8);
  Store32(At(attributes + 8), session_info + 44);
  Equal(Invoke(0x46, {1, 1, attributes + 4, attributes, attributes + 8, 0, 0, 0, 8, 0, 0, 0, token_output}),
        0, "retrieve host QoS over HTTP");
  const uint32_t qos = Load32(At(token_output));
  Require(bool(At(qos)[8] & 2) == enabled, "host listener CONTACTED state");
  Require(Load16(At(qos + 14)) == payload.size(), "guest sees only title QoS payload length");
  Require(bool(At(qos)[8] & 8) == !payload.empty(), "DATA_RECEIVED excludes protocol metadata");
  if (payload.empty()) Equal(Load32(At(qos + 16)), 0, "no guest pointer for empty QoS payload");
  else Require(std::memcmp(At(Load32(At(qos + 16))), payload.data(), payload.size()) == 0, "published QoS payload preserved");
  Equal(Invoke(0x48, {0, qos}), 0, "release QoS result");
}
void Host() {
  SetAttributes(); Create(true); Equal(Member(host_xuid, true, true), 0, "host local member");
  Copy(At(attributes), qos_payload.data(), qos_payload.size());
  Equal(Invoke(0x45, {1, session_info, attributes, 128, 0, 5}), 0, "Hellboy 8231CA34 QoS listener");
  const auto qos_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  bool published = false;
  while (!published && std::chrono::steady_clock::now() < qos_deadline) {
    const auto state = Control("/fixture/state");
    for (const auto& session : state.at("sessions")) published |= session.contains("qos");
    if (!published) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  Require(published, "host QoS reached actual local HTTP server");
  const uint32_t socket = OpenSocket(); Event("host-ready");
  Require(Receive(socket) == "join", "host received join");
  Require((Load32(At(remote_address + 4)) & 0xFF000000u) == 0xAB000000u, "peer XNADDR token returned by recvfrom");
  Equal(Member(joiner_xuid, true), 0, "host admits remote member");
  Event("host-admitted"); Send(socket, remote_address, "joined");
  for (const auto& [command, flags] : {std::pair{"disable", 2u}, std::pair{"enable", 1u},
                                     std::pair{"data", 4u}, std::pair{"release", 16u}, std::pair{"enable", 1u}}) {
    Require(Receive(socket) == command, "host received listener state command");
    const bool data = flags == 4;
    if (data) Copy(At(attributes), "fixture-qos", 11);
    Equal(Invoke(0x45, {0, session_info, data ? attributes : 0, data ? 11u : 0u, 0, flags}), 0, "update QoS listener state");
    Send(socket, remote_address, command);
  }
  Require(Receive(socket) == "third", "host received full probe");
  Equal(Member(third_xuid, true), 0x80070008, "host rejects third member when full");
  Event("host-full-rejected"); Send(socket, remote_address, "full");
  Require(Receive(socket) == "leave", "host received leave");
  Equal(Member(joiner_xuid, false), 0, "host removes remote member");
  Event("host-left"); Send(socket, remote_address, "left");
  Require(Receive(socket) == "rejoin", "host received rejoin request");
  Equal(Member(joiner_xuid, true), 0, "host readmits previous member");
  Event("host-rejoined"); Send(socket, remote_address, "rejoined");
  Require(Receive(socket) == "end", "host received end request");
  Delete(); Event("host-ended"); Send(socket, remote_address, "ended");
  Equal(Invoke(4, {0, socket}), 0, "close host UDP");
}
void Joiner() {
  Require(Search(game_mode + 1) == 0, "no-match filter returns zero results");
  Require(Search(game_mode, search_size, 0, filter_value + 1) == 0, "title property no-match");
  Require(Search(game_mode, search_size, 0, filter_value) == 1, "title property match");
  Require(Search() == 1, "find advertised game");
  uint32_t result = Load32(At(search_output + 4));
  Require(Load32(At(result + 0x3C)) == 1 && Load32(At(result + 0x48)) == 1, "one host and one open public slot");
  Copy(At(session_info), At(result), 60);
  const auto original_info = std::vector<uint8_t>(At(session_info), At(session_info) + 60);
  const auto listing = Control("/fixture/state").at("sessions");
  std::string error;
  Require(sessions::AcceptInvite(listing.begin().key(), host_xuid, &error), "accept host invitation");
  constexpr uint32_t args = 0x16000, user = 0x16100, invite = 0x16200;
  Store32(At(args), 4); Store64(At(args + 8), user);
  Store32(At(args + 16), 4); Store64(At(args + 24), invite);
  auto accepted = [] { return Invoke(0x1F4, {0xFC, 0x58023, 0, args}); };
  Store32(At(user), 1);
  Equal(accepted(), 0x80004005, "other user cannot drain the invitation");
  Store32(At(user), 0);
  Equal(accepted(), 0, "retrieve invitation");
  Require(Load64(At(invite)) == joiner_xuid && Load64(At(invite + 8)) == host_xuid &&
          Load32(At(invite + 16)) == image.title_id && Load32(At(invite + 80)) == 1 &&
          !std::memcmp(At(invite + 20), original_info.data(), 60), "invite owner and host session");
  Equal(accepted(), 0x80004005, "invitation consumed once");
  CheckHostQos(true, qos_payload);
  Search(game_mode, 8, 0x8007007A); // size failure must not look like empty success
  Create(false); Equal(Member(joiner_xuid, true, true), 0, "joiner local member");
  Equal(Invoke(0x39, {0, session_info + 8, session_info, token_output}), 0, "map host XNADDR");
  const uint32_t peer = Load32(At(token_output)); Require((peer & 0xFF000000u) == 0xAB000000u, "secure peer token");
  Equal(Invoke(0x42, {0, peer}), 2, "peer connection mapping ready");
  const uint32_t socket = OpenSocket();
  Fill(At(address), 0, 16); Store16(At(address), 2); Store16(At(address + 2), title_port); Store32(At(address + 4), peer);
  Exchange(socket, "join", "joined");
  CheckHostQos(true, qos_payload);
  Exchange(socket, "disable", "disable"); CheckHostQos(false);
  Exchange(socket, "enable", "enable"); CheckHostQos(true, qos_payload);
  Exchange(socket, "data", "data"); CheckHostQos(true, "fixture-qos");
  // The service transports only opaque data; malformed metadata must never
  // become guest payload or imply an enabled listener. Legacy data stays valid.
  const auto service_state = Control("/fixture/state");
  const auto session_id = service_state.at("sessions").begin().key();
  const auto saved_wire = service_state.at("sessions").begin().value().at("qos");
  for (const auto* malformed : {"52584C51", "52584C510201000000000000", "52584C510102000000000000",
                                "52584C510101000000000001", "52584C510101000000000401"}) {
    Control("/fixture/qos-wire", {{"id", session_id}, {"data", malformed}}); CheckHostQos(false);
  }
  Control("/fixture/qos-wire", {{"id", session_id}, {"data", "666978747572652D716F73"}});
  CheckHostQos(true, "fixture-qos");
  Control("/fixture/qos-wire", {{"id", session_id}, {"data", saved_wire}});
  Exchange(socket, "release", "release"); CheckHostQos(false);
  Exchange(socket, "enable", "enable"); CheckHostQos();
  Require(Search() == 1, "full game is still discoverable with explicit zero capacity");
  result = Load32(At(search_output + 4));
  Require(Load32(At(result + 0x3C)) == 0 && Load32(At(result + 0x44)) == 1 && Load32(At(result + 0x48)) == 1, "server advertises full capacity");
  Exchange(socket, "third", "full");
  Control("/fixture/fail-sessions", {{"enabled", true}});
  Search(game_mode, search_size, 0x8007065B);
  Control("/fixture/fail-sessions", {{"enabled", false}});
  Require(Search() == 1, "discovery recovers after service failure");
  Equal(Member(joiner_xuid, false, true), 0, "joiner local leave");
  Exchange(socket, "leave", "left");
  Require(Search() == 1 && Load32(At(Load32(At(search_output + 4)) + 0x3C)) == 1, "leaving reopens public slot");
  Equal(Member(joiner_xuid, true, true), 0, "joiner local rejoin");
  Exchange(socket, "rejoin", "rejoined");
  Require(Search() == 1 && !Load32(At(Load32(At(search_output + 4)) + 0x3C)), "rejoining fills public slot");
  Exchange(socket, "end", "ended");
  Require(Search() == 0, "ended host disappears from discovery");
  Delete(); Equal(Invoke(4, {0, socket}), 0, "close joiner UDP");
  Require(std::memcmp(At(session_info), original_info.data(), original_info.size()) == 0, "session identity preserved through calls");
  Event("joiner-pass");
}
}

int main(int argc, char** argv) {
  try {
    Require(argc == 4, "usage: client host|joiner http://127.0.0.1:port directory");
    const bool host = std::string(argv[1]) == "host";
    Require(host || std::string(argv[1]) == "joiner", "invalid fixture role");
    Require(std::string(argv[2]) == "http://127.0.0.1:1396", "isolated net.cpp fixture endpoint required");
    Require(http::ParseUrl(argv[2], &endpoint) && endpoint.host == "127.0.0.1" && !endpoint.tls && endpoint.port,
            "fixture must connect exclusively to loopback");
#ifdef _WIN32
    Require(!_putenv_s("REXLIVELESS_SERVER", argv[2]) &&
            !_putenv_s("REXLIVELESS_LOOPBACK_SLOT", host ? "3" : "2"), "set loopback fixture");
#else
    Require(!setenv("REXLIVELESS_SERVER", argv[2], 1) &&
            !setenv("REXLIVELESS_LOOPBACK_SLOT", host ? "3" : "2", 1), "set loopback fixture");
#endif
    std::filesystem::create_directories(argv[3]); image.title_id = 0x4B4E07D3;
#define REX_ROUTE(name, ordinal) kernel::RegisterExport(kernel::Library::Xam, ordinal, Original);
#include "guest_exports.inc"
#undef REX_ROUTE
    kernel::RegisterExport(kernel::Library::Xam, 0x1F7, LocalAchievement);
    current = std::make_shared<kernel::Thread>(); current->kthread = 0x4000;
    Fill(At(0x4100), 0, 28);
    Store32(At(0x410C), kernel::NewHandle(std::make_shared<kernel::Object>(kernel::ObjType::Event)));
    InstallExports();
    Equal(Invoke(0x2BE, {0, 1, 0}), 0xBEEF, "local profile prompt stays native");
    Equal(Invoke(0x2BE, {0, 1, 1}), 0, "online profile prompt");
    Equal(live::sign_in_requests, 1, "one sign-in request");
    Equal(Invoke(0x2C5, {0}), 0, "local achievement page");
    Require(live::page == live::TitlePage::Achievements, "route achievements to Guide");
    AchievementFallback(1);
    auto backend = CreateServerBackend(argv[3]); account = backend.get();
    bool done = false, signed_in = false;
    backend->SignIn(host ? "FixtureHost" : "FixtureJoiner", "fixture-only", [&](const Result& r) { done = true; signed_in = r.ok; });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((!done || !backend->connected()) && std::chrono::steady_clock::now() < deadline) {
      Tick(); std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Require(done && signed_in && backend->connected(), "real HTTP backend login and sync");
    live::Attach(0, backend.get()); Require(live::Online(), "authenticated connected online gate");
    AchievementFallback(2);
    Equal(Invoke(0x210, {0}), 2, "signed in to RexLiveless");
    Equal(Invoke(0x2C0, {0}), 0, "message page");
    Require(live::page == live::TitlePage::Messages, "route messages to Guide");
    Equal(Invoke(0x2CD, {0}), 0, "invite picker");
    Require(live::page == live::TitlePage::Friends, "choose a friend before sending an invite");
    for (auto id : {254u, 252u, 251u}) {
      Store32(At(attributes), 0);
      Equal(Invoke(0x212, {0, id, attributes}), 0, "query title privilege");
      Equal(Load32(At(attributes)), 1, "title privilege available");
    }
    if (host) Host(); else Joiner();
    backend->SignOut(); Require(!live::Online(), "signout closes online gate");
    AchievementFallback(3);
    std::puts("PASS: 0xB0008 dispatch before login, while online and after logout");
    live::Attach(0, nullptr); Shutdown(); account = nullptr;
    Equal(Invoke(0x1F7, {0xFB, 0xB0011, 0, message_buffer, 4}), 0x800703E3u, "late session cancelled");
    Equal(Invoke(0x1F7, {0xFB, 0xB0015, 0x4100, message_buffer, 4}), 997, "late async request remains overlapped");
    Equal(Load32(At(0x4100)), 995, "late async request cancelled");
    Equal(Load32(At(0x4118)), 0x800703E3u, "late cancellation HRESULT");
    std::puts("PASS: cancelled late session calls after shutdown");
    std::puts("PASS: production guest imports against loopback HTTP and UDP");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "FAIL: %s\n", error.what());
    live::Attach(0, nullptr); Shutdown();
    return 1;
  }
}
