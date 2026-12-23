// Xbox LIVE sessions and invites, backed by RexLiveless.
//
// Titles create, search and join sessions through XGI messages (app 0xFB)
// sent with XMsgStartIORequest. A host's XSESSION_INFO (session id, its
// XNADDR, key) and the contexts/properties the title advertises go to the
// server; searches come back from it. Peers then talk directly, the same way
// as over System Link (net.cpp).

#include "live_sessions.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "guest.h"
#include "http.h"
#include "live.h"
#include "live_stats.h"
#include "log.h"
#include "net.h"

using namespace rexglue_guide::guest;
using json = nlohmann::json;

namespace rexglue_guide::sessions {
namespace {

constexpr uint32_t kSuccess = 0;
std::atomic<uint32_t> g_diagnostic_requests{0}, g_diagnostic_results{0}, g_diagnostic_searches{0};

// A context or property the title set with XUserSetContext/PropertyEx.
struct Attr {
  bool context = false;
  uint8_t type = 0;      // XUSER_DATA type (property id >> 28)
  uint8_t value[8] = {};  // big-endian union value as the title gave it
  std::vector<uint8_t> data;  // wide string / binary payload
};

struct Session {
  bool host = false;
  uint64_t owner = 0;
  uint8_t info[60] = {};  // XSESSION_INFO: XNKID, host XNADDR, XNKEY
  uint32_t flags = 0;
  uint32_t slots_public = 0, slots_private = 0;
  int filled_public = 0, filled_private = 0;
  std::map<uint64_t, bool> members;  // XUID -> private slot
};

std::mutex g_mutex;
std::map<uint32_t, Attr> g_attrs;
std::map<uint32_t, Session> g_sessions;  // by session handle
std::string g_hosted_id;                 // hex XNKID of the session we host
struct QosListener { bool enabled = false; std::vector<uint8_t> data; };
std::map<std::string, QosListener> g_qos;  // listener state by hex XNKID

struct Invite {
  uint64_t recipient = 0;
  uint64_t inviter = 0;
  uint8_t info[60] = {};
};
Invite g_invite;

std::string Hex(const uint8_t* p, size_t n) {
  Check(p, n);
  static const char* d = "0123456789ABCDEF";
  std::string s;
  for (size_t i = 0; i < n; ++i) {
    s += d[p[i] >> 4];
    s += d[p[i] & 15];
  }
  return s;
}

std::vector<uint8_t> Unhex(const std::string& s) {
  if (s.size() % 2 || s.size() > 131072 || s.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
    throw std::runtime_error("invalid hexadecimal response");
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < s.size(); i += 2) out.push_back(uint8_t(std::stoul(s.substr(i, 2), nullptr, 16)));
  return out;
}

std::string TitleId() {
  char t[9];
  std::snprintf(t, sizeof(t), "%08X", RunningTitleId());
  return t;
}

http::Response Api(const std::string& method, const std::string& path, const json& body = nullptr) {
  const LiveSnapshot s = live::Snapshot();
  if (!s.signed_in || s.token.empty()) return {};
  http::Endpoint endpoint{s.server_host, s.server_port, s.server_tls};
  return http::Request(endpoint, method, path, body.is_null() ? "" : body.dump(), s.token, "application/json", 5000);
}

json AttrsJson(bool contexts) {
  json list = json::array();
  for (const auto& [id, a] : g_attrs) {
    if (a.context != contexts) continue;
    if (contexts) {
      list.push_back({{"id", id}, {"value", Load32(a.value)}});
    } else {
      list.push_back({{"id", id}, {"type", a.type}, {"value", Hex(a.value, 8)}, {"data", Hex(a.data.data(), a.data.size())}});
    }
  }
  return list;
}

// Registers (or refreshes) the hosted session with the server. Call with
// g_mutex held.
bool PublishLocked(const Session& s) {
  json body = {{"id", Hex(s.info, 8)},
               {"title_id", TitleId()},
               {"info", Hex(s.info, 60)},
               {"flags", s.flags},
               {"slots_public", s.slots_public},
               {"slots_private", s.slots_private},
               {"filled_public", s.filled_public},
               {"filled_private", s.filled_private},
               {"properties", AttrsJson(false)},
               {"contexts", AttrsJson(true)}};
  const auto r = Api("POST", "/api/sessions", body);
  if (r.status != 200) RG_WARN("RexLiveless: couldn't publish session ({} {})", r.status, r.error);
  return r.status == 200;
}

void Complete(PPCContext& ctx, uint32_t overlapped, uint32_t result) {
  if (logx::kVerbose && g_diagnostic_results.fetch_add(1) < 128)
    RG_INFO("RexLiveless: XMsg result app {:08X} message {:08X} result {:08X} overlapped {}",
            uint32_t(ctx.r[3]), uint32_t(ctx.r[4]), result, overlapped != 0);
  CompleteMessage(ctx, overlapped, result);
}

// ----------------------------------------------------------- XGI handlers --

uint32_t SessionCreate(const uint8_t* buf) {
  const uint32_t handle = Load32(buf + 0);
  const uint32_t flags = Load32(buf + 4);
  Session s;
  s.owner = live::Snapshot().me.xuid;
  s.flags = flags;
  s.slots_public = Load32(buf + 8);
  s.slots_private = Load32(buf + 0xC);
  if (s.slots_public > 64 || s.slots_private > 64 || s.slots_public + s.slots_private > 64) return 87;
  uint8_t* info = At(Load32(buf + 0x14));
  uint8_t* nonce = At(Load32(buf + 0x18));
  std::random_device rd;
  std::mt19937_64 rng(rd());
  if (flags & 1) {  // XSESSION_CREATE_HOST
    s.host = true;
    const uint64_t kid = rng(), key0 = rng(), key1 = rng();
    rexglue_guide::guest::Copy(s.info, &kid, 8);
    s.info[0] = uint8_t((s.info[0] & 0x0F) | 0x80);  // online peer session id
    net::LocalXnAddr().Write(s.info + 8);
    rexglue_guide::guest::Copy(s.info + 0x2C, &key0, 8);
    rexglue_guide::guest::Copy(s.info + 0x34, &key1, 8);
    if (info) rexglue_guide::guest::Copy(info, s.info, 60);
    if (nonce) Store64(nonce, rng());
  } else if (info) {
    rexglue_guide::guest::Copy(s.info, info, 60);
  }
  std::lock_guard lock(g_mutex);
  if (s.host) {
    if (!PublishLocked(s)) return 1627;
    g_hosted_id = Hex(s.info, 8);
  }
  g_sessions[handle] = s;
  RG_INFO("RexLiveless: XSessionCreate {} flags {:08X}", s.host ? "host" : "join", flags);
  return kSuccess;
}

uint32_t SessionModify(const uint8_t* buf) {
  std::lock_guard lock(g_mutex);
  auto it = g_sessions.find(Load32(buf));
  if (it == g_sessions.end()) return 6;
  Session updated = it->second;
  updated.flags = Load32(buf + 4);
  updated.slots_public = Load32(buf + 8);
  updated.slots_private = Load32(buf + 0xC) & 0xFFFF;
  if (updated.slots_public > 64 || updated.slots_private > 64 || updated.slots_public + updated.slots_private > 64 ||
      updated.slots_public < uint32_t(updated.filled_public) || updated.slots_private < uint32_t(updated.filled_private)) return 87;
  if (updated.host && !PublishLocked(updated)) return 1627;
  it->second = std::move(updated);
  return kSuccess;
}

uint32_t SessionMembers(const uint8_t* buf, int sign) {
  std::lock_guard lock(g_mutex);
  auto it = g_sessions.find(Load32(buf));
  if (it == g_sessions.end()) return 6;
  const uint32_t count = Load32(buf + 4);
  if (count > 64) return 87;
  const auto* xuids = At(Load32(buf + 8), size_t(count) * 8);
  const auto* users = At(Load32(buf + 12), size_t(count) * 4);
  const auto* private_slots = sign > 0 ? At(Load32(buf + 16), size_t(count) * 4) : nullptr;
  if (count && (!xuids && !users)) return 87;
  Session updated = it->second;
  for (uint32_t i = 0; i < count; ++i) {
    const uint64_t xuid = xuids ? Load64(xuids + i * 8) : live::Snapshot(int(Load32(users + i * 4))).me.xuid;
    if (!xuid) return 87;
    const auto found = updated.members.find(xuid);
    if (sign < 0) {
      if (found == updated.members.end()) continue;
      if (found->second) --updated.filled_private; else --updated.filled_public;
      updated.members.erase(found);
    } else if (found == updated.members.end()) {
      const bool use_private = private_slots && Load32(private_slots + i * 4) &&
                               uint32_t(updated.filled_private) < updated.slots_private;
      if (!use_private && uint32_t(updated.filled_public) >= updated.slots_public) return 8;
      if (use_private) ++updated.filled_private; else ++updated.filled_public;
      updated.members.emplace(xuid, use_private);
    }
  }
  if (updated.host && !PublishLocked(updated)) return 1627;
  it->second = std::move(updated);
  return kSuccess;
}

uint32_t SessionDelete(const uint8_t* buf) {
  std::lock_guard lock(g_mutex);
  auto it = g_sessions.find(Load32(buf));
  if (it == g_sessions.end()) return 6;
  if (it->second.host) {
    const auto response = Api("DELETE", "/api/sessions/" + Hex(it->second.info, 8));
    if (response.status != 200 && response.status != 204 && response.status != 404) return 1627;
    if (g_hosted_id == Hex(it->second.info, 8)) g_hosted_id.clear();
  }
  g_qos.erase(Hex(it->second.info, 8));
  g_sessions.erase(it);
  return kSuccess;
}

void CaptureContext(const uint8_t* buf) {
  Attr a;
  a.context = true;
  Store32(a.value, Load32(buf + 20));
  std::lock_guard lock(g_mutex);
  g_attrs[Load32(buf + 16)] = a;
}

void CaptureProperty(const uint8_t* buf) {
  const uint32_t id = Load32(buf + 16);
  const uint32_t size = Load32(buf + 20);
  const uint8_t* value = At(Load32(buf + 24));
  Attr a;
  a.type = uint8_t(id >> 28);
  if (value) {
    if (a.type == 4 || a.type == 6) { Check(value, std::min<uint32_t>(size, 0x400)); a.data.assign(value, value + std::min<uint32_t>(size, 0x400)); }
    else rexglue_guide::guest::Copy(a.value, value, std::min<uint32_t>(size, 8));
  }
  std::lock_guard lock(g_mutex);
  g_attrs[id] = a;
}

// XUserGetContext: this title passes XUSER_CONTEXT* at +0x14.
uint32_t GetContext(const uint8_t* buf) {
  uint8_t* context = At(Load32(buf + 0x14));
  if (!context) return kSuccess;
  std::lock_guard lock(g_mutex);
  auto it = g_attrs.find(Load32(context));
  Store32(context + 4, it != g_attrs.end() && it->second.context ? Load32(it->second.value) : 0);
  return kSuccess;
}

// Guest memory for results and their attributes must fit the caller's buffer.
struct ResultSpace {
  uint32_t next, end;
  uint32_t Alloc(uint32_t size) {
    size = (size + 7) & ~7u;
    if (size <= end && next <= end - size) {
      const uint32_t p = next;
      next += size;
      return p;
    }
    throw InsufficientBuffer();
  }
};

// One XSESSION_SEARCHRESULT (0x5C) with attributes actually advertised by its host.
void WriteSearchResult(const json& s, uint32_t res_ptr, ResultSpace& space);

bool Matches(const json& session, const uint8_t* props, uint32_t num_props, const uint8_t* contexts, uint32_t num_contexts) {
  for (uint32_t i = 0; i < num_contexts; ++i) {
    const uint32_t id = Load32(contexts + i * 8), value = Load32(contexts + i * 8 + 4);
    bool found = false;
    for (const auto& entry : session.value("contexts", json::array()))
      found |= entry.value("id", 0u) == id && entry.value("value", 0u) == value;
    if (!found) return false;
  }
  for (uint32_t i = 0; i < num_props; ++i) {
    const uint8_t* property = props + i * 0x18;
    const uint32_t id = Load32(property);
    const uint8_t type = property[8];
    std::vector<uint8_t> value;
    if (type == 4 || type == 6) {
      const uint32_t size = Load32(property + 16);
      if (size > 65536) throw InvalidMemory();
      const auto* data = At(Load32(property + 20), size);
      if (size) { Check(data, size); value.assign(data, data + size); }
    } else value.assign(property + 16, property + 24);
    bool found = false;
    for (const auto& entry : session.value("properties", json::array()))
      if (entry.value("id", 0u) == id && entry.value("type", 0u) == type)
        found |= Unhex(entry.value(type == 4 || type == 6 ? "data" : "value", "")) == value;
    if (!found) return false;
  }
  return true;
}

// Lays results out in the title's buffer: header {count, results}, the
// XSESSION_SEARCHRESULTs (0x5C each), then their properties and contexts.
uint32_t SessionSearch(const uint8_t* buf) {
  const uint32_t max_results = Load32(buf + 8);
  const uint32_t num_props = Load16(buf + 12), num_ctx = Load16(buf + 14);
  if (num_props > 64 || num_ctx > 64) return 87;
  const uint8_t* filter_props = At(Load32(buf + 16), num_props * 0x18);
  const uint8_t* filter_ctx = At(Load32(buf + 20), num_ctx * 8);
  if ((num_props && !filter_props) || (num_ctx && !filter_ctx)) return 87;
  if (logx::kVerbose && g_diagnostic_searches.fetch_add(1) < 32) {
    RG_INFO("RexLiveless: session search procedure {} maximum {} properties {} contexts {}",
            Load32(buf), max_results, num_props, num_ctx);
    for (uint32_t i = 0; i < num_ctx; ++i)
      RG_INFO("RexLiveless: search context {:08X} value {:08X}", Load32(filter_ctx + i * 8), Load32(filter_ctx + i * 8 + 4));
  }
  const uint32_t out_ptr = Load32(buf + 28);
  const uint32_t out_size = Load32(buf + 24);
  if (!out_ptr || out_size < 8) return 122;
  uint8_t* out = At(out_ptr, out_size);
  Store32(out, 0);
  Store32(out + 4, 0);

  const auto r = Api("GET", "/api/sessions?title_id=" + TitleId());
  json sessions = json::array();
  if (r.status == 200) {
    try {
      sessions = json::parse(r.body).value("sessions", json::array());
    } catch (...) {
    }
  }
  if (r.status != 200 || !sessions.is_array()) return 1627;
  json matching = json::array();
  for (const auto& session : sessions)
    if (Matches(session, filter_props, num_props, filter_ctx, num_ctx)) matching.push_back(session);
  sessions = std::move(matching);
  const uint32_t count = std::min<uint32_t>({uint32_t(sessions.size()), max_results, 100u});
  if (uint64_t(count) * 0x5C + 8 > out_size) return 122;
  const uint32_t results_ptr = out_ptr + 8;
  ResultSpace space{results_ptr + count * 0x5C, out_ptr + out_size};
  for (uint32_t i = 0; i < count; ++i) {
    WriteSearchResult(sessions[i], results_ptr + i * 0x5C, space);
  }
  Store32(out, count);
  Store32(out + 4, count ? results_ptr : 0);
  RG_INFO("RexLiveless: XSessionSearchEx -> {} session(s)", count);
  return kSuccess;
}

void RefreshMissingSession(const uint8_t* kid);

// XSessionSearchByID: {user, XNKID (8, unaligned at +4), results buffer size,
// XSESSION_SEARCHRESULT_HEADER*}. Joining a friend's game (Nuts & Bolts finds
// the session its presence named this way): the session from the server, or
// no results when it has ended.
uint32_t SessionSearchById(const uint8_t* buf) {
  const std::string id = Hex(buf + 4, 8);
  const uint32_t out_size = Load32(buf + 12);
  const uint32_t out_ptr = Load32(buf + 16);
  if (!out_ptr || out_size < 8) return 122;
  uint8_t* out = At(out_ptr, out_size);
  Store32(out, 0);
  Store32(out + 4, 0);

  json session;
  const auto r = Api("GET", "/api/sessions/" + id);
  if (r.status == 200) {
    try {
      session = json::parse(r.body).at("session");
    } catch (...) {
    }
  }
  if (r.status != 200 && r.status != 404) return 1627;
  if (!session.is_object()) {
    if (r.status == 404) RefreshMissingSession(buf + 4);
    RG_INFO("RexLiveless: XSessionSearchByID {} -> not found ({} {})", id, r.status, r.error);
    return kSuccess;
  }
  if (out_size < 8 + 0x5C) return 122;
  const uint32_t results_ptr = out_ptr + 8;
  ResultSpace space{results_ptr + 0x5C, out_ptr + out_size};
  WriteSearchResult(session, results_ptr, space);
  Store32(out, 1);
  Store32(out + 4, results_ptr);
  RG_INFO("RexLiveless: XSessionSearchByID {} -> found", id);
  return kSuccess;
}

void WriteSearchResult(const json& s, uint32_t res_ptr, ResultSpace& space) {
  auto alloc = [&](uint32_t size) { return space.Alloc(size); };
  {
    uint8_t* res = At(res_ptr);
    rexglue_guide::guest::Fill(res, 0, 0x5C);
    const auto info = Unhex(s.value("info", ""));
    if (info.size() != 60) throw std::runtime_error("invalid session info");
    rexglue_guide::guest::Copy(res, info.data(), 60);
    const uint32_t pub = s.value("slots_public", 0u), priv = s.value("slots_private", 0u);
    const uint32_t fpub = s.value("filled_public", 0u), fpriv = s.value("filled_private", 0u);
    Store32(res + 0x3C, pub > fpub ? pub - fpub : 0);
    Store32(res + 0x40, priv > fpriv ? priv - fpriv : 0);
    Store32(res + 0x44, fpub);
    Store32(res + 0x48, fpriv);

    // Host properties, plus derived host identity fields.
    struct Prop {
      uint32_t id;
      uint8_t type;
      uint8_t value[8];
      std::vector<uint8_t> data;
    };
    std::vector<Prop> props;
    auto has = [&](uint32_t id) {
      for (auto& p : props) if (p.id == id) return true;
      return false;
    };
    for (const json& p : s.value("properties", json::array())) {
      Prop prop{p.value("id", 0u), uint8_t(p.value("type", 0)), {}, Unhex(p.value("data", ""))};
      const auto v = Unhex(p.value("value", ""));
      rexglue_guide::guest::Copy(prop.value, v.data(), std::min<size_t>(v.size(), 8));
      props.push_back(std::move(prop));
    }
    const json host = s.value("host", json::object());
    if (!has(0x40008109)) {  // GAMER_HOSTNAME
      Prop p{0x40008109, 4, {}, {}};
      for (char c : host.value("gamertag", std::string("Player"))) {
        p.data.push_back(0);
        p.data.push_back(uint8_t(c));
      }
      p.data.push_back(0);
      p.data.push_back(0);
      props.push_back(p);
    }
    if (!has(0x20008107)) {  // GAMER_PUID
      Prop p{0x20008107, 2, {}, {}};
      Store64(p.value, std::strtoull(host.value("xuid", std::string("0")).c_str(), nullptr, 16));
      props.push_back(p);
    }
    const uint32_t props_ptr = alloc(uint32_t(props.size()) * 0x18);
    for (size_t p = 0; p < props.size(); ++p) {
      uint8_t* dst = At(props_ptr + uint32_t(p) * 0x18);
      rexglue_guide::guest::Fill(dst, 0, 0x18);
      Store32(dst, props[p].id);
      dst[8] = props[p].type;
      if (props[p].type == 4 || props[p].type == 6) {
        const uint32_t data_ptr = alloc(std::max<uint32_t>(2, uint32_t(props[p].data.size())));
        rexglue_guide::guest::Copy(At(data_ptr), props[p].data.data(), props[p].data.size());
        Store32(dst + 0x10, uint32_t(props[p].data.size()));
        Store32(dst + 0x14, data_ptr);
      } else {
        rexglue_guide::guest::Copy(dst + 0x10, props[p].value, 8);
      }
    }
    Store32(res + 0x4C, uint32_t(props.size()));
    Store32(res + 0x54, props_ptr);

    std::vector<std::pair<uint32_t, uint32_t>> contexts;
    for (const json& c : s.value("contexts", json::array())) contexts.push_back({c.value("id", 0u), c.value("value", 0u)});
    const uint32_t ctx_ptr = alloc(uint32_t(contexts.size()) * 8);
    for (size_t c = 0; c < contexts.size(); ++c) {
      Store32(At(ctx_ptr + uint32_t(c) * 8), contexts[c].first);
      Store32(At(ctx_ptr + uint32_t(c) * 8 + 4), contexts[c].second);
    }
    Store32(res + 0x50, uint32_t(contexts.size()));
    Store32(res + 0x58, ctx_ptr);
  }
}

}  // namespace

std::string HostedSessionId() {
  std::lock_guard lock(g_mutex);
  return g_hosted_id;
}

void WithdrawHosted(const LiveSnapshot& account) try {
  if (!account.signed_in || account.token.empty() || !account.me.xuid) return;
  std::string id;
  {
    std::lock_guard lock(g_mutex);
    if (g_hosted_id.empty()) return;
    for (const auto& [handle, session] : g_sessions) {
      if (session.host && session.owner == account.me.xuid && Hex(session.info, 8) == g_hosted_id) {
        id.swap(g_hosted_id);
        break;
      }
    }
  }
  if (id.empty()) return;
  const http::Endpoint endpoint{account.server_host, account.server_port, account.server_tls};
  const auto r = http::Request(endpoint, "DELETE", "/api/sessions/" + id, "", account.token, "application/json", 750);
  if (r.status != 200 && r.status != 204 && r.status != 404)
    RG_WARN("RexLiveless: session withdrawal at exit failed ({})", r.status);
} catch (const std::exception&) {
  RG_WARN("RexLiveless: session withdrawal at exit failed");
}

bool AcceptInvite(const std::string& session_id, uint64_t inviter, std::string* error) {
  const auto account = live::Snapshot();
  if (!account.signed_in || !account.me.xuid) {
    if (error) *error = "Sign in to join the game.";
    return false;
  }
  const auto r = Api("GET", "/api/sessions/" + session_id);
  if (r.status != 200) {
    if (error) *error = r.status == 404 ? "That game has ended." : "Couldn't reach RexLiveless.";
    return false;
  }
  try {
    const auto session = json::parse(r.body).at("session");
    if (session.value("title_id", TitleId()) != TitleId()) {
      if (error) *error = "That invitation is for another game.";
      return false;
    }
    const auto info = Unhex(session.value("info", ""));
    if (info.size() != 60) throw std::runtime_error("invalid session info");
    std::lock_guard lock(g_mutex);
    g_invite = {};
    g_invite.recipient = account.me.xuid;
    g_invite.inviter = inviter;
    rexglue_guide::guest::Copy(g_invite.info, info.data(), std::min<size_t>(info.size(), 60));
  } catch (...) {
    if (error) *error = "The invite was damaged.";
    return false;
  }
  // XN_LIVE_INVITE_ACCEPTED for user 0; the title then asks for the details.
  Broadcast(0x02000002, 0);
  return true;
}

// Hellboy marshals two pointers at 823EE744. It also drains invites for
// users 0..3 at 8231DE14. Only the intended primary player may consume one.
bool FillAcceptedInvite(uint32_t args_ptr) {
  const uint8_t* args = At(args_ptr, 32);
  if (!args) return false;
  const auto* user = At(uint32_t(Load64(args + 8)), 4);
  if (!user || Load32(user) != 0) return false;
  uint8_t* out = At(uint32_t(Load64(args + 24)), 0x54);
  const auto account = live::Snapshot();
  std::lock_guard lock(g_mutex);
  if (!out || !account.signed_in || !g_invite.recipient || g_invite.recipient != account.me.xuid) return false;
  rexglue_guide::guest::Fill(out, 0, 0x54);
  Store64(out + 0x00, g_invite.recipient);
  Store64(out + 0x08, g_invite.inviter);
  Store32(out + 0x10, RunningTitleId());
  rexglue_guide::guest::Copy(out + 0x14, g_invite.info, 60);
  Store32(out + 0x50, 1);  // fFromGameInvite
  g_invite = {};
  return true;
}

uint32_t PublishQos(const uint8_t kid[8], std::vector<uint8_t> data, uint32_t flags) {
  constexpr uint32_t kEnable = 1, kDisable = 2, kSetData = 4, kRelease = 16;
  const std::string id = Hex(kid, 8);
  if ((flags & ~31u) || ((flags & kEnable) && (flags & kDisable)) || data.size() > 1024) return 10022;
  std::lock_guard lock(g_mutex);
  QosListener updated;
  if (const auto old = g_qos.find(id); old != g_qos.end()) updated = old->second;
  if (flags & kSetData) updated.data = std::move(data);
  if (flags & kEnable) updated.enabled = true;
  if (flags & kDisable) updated.enabled = false;
  if (flags & kRelease) updated = {};
  // The public service already transports an opaque QoS byte string. Keep
  // listener metadata inside a versioned envelope and strip it on receipt;
  // do not require a new server field or report stale adverts as contacted.
  if (id == g_hosted_id) {
    std::vector<uint8_t> wire(12 + updated.data.size());
    Copy(wire.data(), "RXLQ", 4); wire[4] = 1; wire[5] = updated.enabled ? 1 : 0;
    Store32(wire.data() + 8, uint32_t(updated.data.size()));
    if (!updated.data.empty()) Copy(wire.data() + 12, updated.data.data(), updated.data.size());
    const auto response = Api("POST", "/api/sessions/" + id + "/qos", {{"data", Hex(wire.data(), wire.size())}});
    if (response.status != 200 && !(flags & kRelease && response.status == 404)) return 10050;
  }
  if (flags & kRelease) g_qos.erase(id); else g_qos[id] = std::move(updated);
  static std::atomic<uint32_t> logged{0};
  if (logx::kVerbose && logged.fetch_add(1) < 64)
    RG_INFO("RexLiveless: QoS listener flags {:08X} published {}", flags, id == g_hosted_id);
  return 0;
}

bool FetchQos(const uint8_t kid[8], std::vector<uint8_t>* data) {
  const std::string id = Hex(kid, 8);
  data->clear();
  {
    std::lock_guard lock(g_mutex);
    if (auto it = g_qos.find(id); it != g_qos.end()) {
      if (it->second.enabled) *data = it->second.data;
      return it->second.enabled;
    }
  }
  const auto r = Api("GET", "/api/sessions/" + id);
  if (r.status != 200) return false;
  try {
    auto wire = Unhex(json::parse(r.body).at("session").value("qos", ""));
    if (wire.size() >= 4 && std::memcmp(wire.data(), "RXLQ", 4) == 0) {
      if (wire.size() < 12 || wire[4] != 1 || wire[5] > 1 || wire[6] || wire[7] ||
          Load32(wire.data() + 8) > 1024 || Load32(wire.data() + 8) != wire.size() - 12) return false;
      if (!wire[5]) return false;
      data->assign(wire.begin() + 12, wire.end());
      return true;
    }
    if (wire.size() > 1024) return false;
    *data = std::move(wire);  // Compatibility with legacy, unframed nonempty QoS data.
  } catch (...) {
    return false;
  }
  return !data->empty();
}

namespace {

// XSESSION_CREATE flags that decide whether friends join through presence.
constexpr uint32_t kCreateUsesPresence = 0x00000002;
constexpr uint32_t kCreateJoinViaPresenceDisabled = 0x00000200;
constexpr auto kJoinableRefresh = std::chrono::seconds(5);

std::mutex g_joinable_mutex;
std::map<uint64_t, std::array<uint8_t, 8>> g_joinable;  // host XUID -> XNKID
std::map<uint64_t, std::string> g_host_gamertags;       // host XUID -> gamertag
std::chrono::steady_clock::time_point g_joinable_at;
bool g_joinable_listing = false;

void RefreshJoinable() {
  std::map<uint64_t, std::array<uint8_t, 8>> joinable;
  std::map<uint64_t, std::string> gamertags;
  const auto title = TitleId();
  const auto r = Api("GET", "/api/sessions?title_id=" + title);
  const auto player = live::Snapshot();
  if (r.status == 200) {
    try {
      for (const json& s : json::parse(r.body).value("sessions", json::array())) {
        const json host = s.value("host", json::object());
        const uint64_t xuid = std::strtoull(host.value("xuid", std::string("0")).c_str(), nullptr, 16);
        if (xuid && host.contains("gamertag")) gamertags[xuid] = host.value("gamertag", std::string());
        // A server that leaves the flags out: every listed session counts.
        const uint32_t flags = s.value("flags", kCreateUsesPresence);
        if (!(flags & kCreateUsesPresence) || (flags & kCreateJoinViaPresenceDisabled)) continue;
        const auto info = Unhex(s.value("info", ""));
        if (!xuid || info.size() < 8) continue;
        std::array<uint8_t, 8> kid{};
        rexglue_guide::guest::Copy(kid.data(), info.data(), kid.size());
        joinable[xuid] = kid;
      }
    } catch (...) {
      joinable.clear();
      gamertags.clear();
    }
  }
  // Match XFriendsCreateEnumerator, including when presence arrives after the listing.
  decltype(joinable) friends;
  for (const auto& f : player.friends) {
    if (!f.online || f.title_id != title) continue;
    if (auto it = joinable.find(f.profile.xuid); it != joinable.end()) friends.insert(*it);
  }
  bool changed = false;
  {
    std::lock_guard lock(g_joinable_mutex);
    changed = g_joinable != friends;
    g_joinable = std::move(friends);
    g_host_gamertags = std::move(gamertags);
    g_joinable_at = std::chrono::steady_clock::now();
    g_joinable_listing = false;
  }
  // TU6 82487E9C..82487F00 invalidates its timed friend enumeration on this event.
  if (changed && player.signed_in && player.connected) Broadcast(0x04000003, 0);
}

// With g_joinable_mutex held.
void RefreshJoinableIfStaleLocked(std::chrono::seconds interval = kJoinableRefresh) {
  if (!g_joinable_listing && std::chrono::steady_clock::now() - g_joinable_at >= interval) {
    g_joinable_listing = true;
    if (!RunAsync(RefreshJoinable)) g_joinable_listing = false;
  }
}

// A host may have restarted between listings. Only the title may choose a new ID.
void RefreshMissingSession(const uint8_t* kid) {
  std::lock_guard lock(g_joinable_mutex);
  for (const auto& [host, current] : g_joinable) {
    if (!std::memcmp(current.data(), kid, current.size())) {
      RefreshJoinableIfStaleLocked(std::chrono::seconds(1));
      break;
    }
  }
}

}  // namespace

void RefreshFriendSessions() {
  std::lock_guard lock(g_joinable_mutex);
  RefreshJoinableIfStaleLocked();
}

void Reset() {
  std::scoped_lock lock(g_mutex, g_joinable_mutex);
  g_attrs.clear(); g_sessions.clear(); g_hosted_id.clear(); g_qos.clear(); g_invite = {};
  g_joinable.clear(); g_host_gamertags.clear(); g_joinable_at = {}; g_joinable_listing = false;
}

std::string HostGamertag(uint64_t xuid) {
  std::lock_guard lock(g_joinable_mutex);
  RefreshJoinableIfStaleLocked();
  auto it = g_host_gamertags.find(xuid);
  return it == g_host_gamertags.end() ? std::string() : it->second;
}

bool FriendJoinableSession(uint64_t xuid, uint8_t kid[8]) {
  std::lock_guard lock(g_joinable_mutex);
  RefreshJoinableIfStaleLocked();
  auto it = g_joinable.find(xuid);
  if (it == g_joinable.end()) return false;
  rexglue_guide::guest::Copy(kid, it->second.data(), it->second.size());
  return true;
}

}  // namespace rexglue_guide::sessions

using namespace rexglue_guide::sessions;

// XMsgStartIORequest(app, message, overlapped, buffer, length)
extern "C" REX_FUNC(__imp__XMsgStartIORequest) {
  const uint32_t app = uint32_t(ctx.r[3]), message = uint32_t(ctx.r[4]), overlapped = uint32_t(ctx.r[5]);
  if (logx::kVerbose && g_diagnostic_requests.fetch_add(1) < 128)
    RG_INFO("RexLiveless: XMsg request app {:08X} message {:08X} length {} overlapped {}",
            app, message, uint32_t(ctx.r[7]), overlapped != 0);
  if (overlapped && !ValidRange(overlapped, 28)) throw InvalidMemory();
  const uint8_t* buf = At(uint32_t(ctx.r[6]), uint32_t(ctx.r[7]));
  const auto account = rexglue_guide::live::Snapshot();
  const bool signed_in = account.signed_in;
  const uint32_t length = uint32_t(ctx.r[7]);
  if (app == 0xFB && buf && message >= 0xB0011 && message <= 0xB0018 && message != 0xB0016) {
    if (length < 4) return Complete(ctx, overlapped, 87);
    std::lock_guard lock(g_mutex);
    const auto owned = g_sessions.find(Load32(buf));
    if (owned != g_sessions.end() && (!signed_in || owned->second.owner != account.me.xuid))
      return Complete(ctx, overlapped, 1245);  // ERROR_NOT_LOGGED_ON, never forward owned sessions to the offline stub
  }
  if (app == 0xFB && buf) {
    switch (message) {
      case 0x000B0006:  // XUserSetContextEx: remember for advertising
        if (length < 24) return Complete(ctx, overlapped, 87);
        CaptureContext(buf);
        if (signed_in) return Complete(ctx, overlapped, 0);
        break;
      case 0x000B0007:  // XUserSetPropertyEx
        if (length < 28) return Complete(ctx, overlapped, 87);
        CaptureProperty(buf);
        if (signed_in) return Complete(ctx, overlapped, 0);
        break;
      case 0x000B0041:  // XUserGetContext
        return Complete(ctx, overlapped, length < 24 ? 87 : GetContext(buf));
      case 0x000B0010:
        if (signed_in) return Complete(ctx, overlapped, length < 28 ? 87 : SessionCreate(buf));
        break;
      case 0x000B0011:
        if (signed_in) return Complete(ctx, overlapped, SessionDelete(buf));
        break;
      case 0x000B0012:
        if (signed_in) return Complete(ctx, overlapped, length < 20 ? 87 : SessionMembers(buf, 1));
        break;
      case 0x000B0013:
        if (signed_in) return Complete(ctx, overlapped, length < 16 ? 87 : SessionMembers(buf, -1));
        break;
      case 0x000B0018:
        if (signed_in) return Complete(ctx, overlapped, length < 16 ? 87 : SessionModify(buf));
        break;
      case 0x000B0014:  // start
      case 0x000B0015:  // end
        if (signed_in) {
          std::lock_guard lock(g_mutex);
          return Complete(ctx, overlapped, g_sessions.contains(Load32(buf)) ? 0 : 6);
        }
        break;
      case 0x000B0016:  // XSessionSearch
      case 0x000B001C:  // XSessionSearchEx appends the local player count at +32.
        if (signed_in) {
          if (length < (message == 0xB001C ? 36u : 32u)) return Complete(ctx, overlapped, 87);
          return Complete(ctx, overlapped, SessionSearch(buf));
        }
        break;
      case 0x000B001B:  // XSessionSearchByID
        if (signed_in) return Complete(ctx, overlapped, length < 20 ? 87 : SessionSearchById(buf));
        break;
      case 0x000B0021:  // XUserReadStats
        if (signed_in) return Complete(ctx, overlapped, length < 28 ? 87 : rexglue_guide::stats::ReadStats(buf));
        break;
      case 0x000B0025:  // XSessionWriteStats
        if (signed_in) return Complete(ctx, overlapped, length < 24 ? 87 : rexglue_guide::stats::WriteStats(buf));
        break;
      default:
        // Local achievement persistence stays with this runtime. Unsupported
        // online messages must not reach its offline empty-success fallback.
        if (signed_in && message != 0x000B0008) return Complete(ctx, overlapped, 50);
        break;
    }
  }
  if (app == 0xFC && message == 0x00050002 && signed_in) {
    // XInviteSend from the title. The marshaled arguments aren't decoded yet;
    // invites go out from the Guide instead.
    RG_INFO("RexLiveless: XInviteSend buffer {:08X} length {}", uint32_t(ctx.r[6]), uint32_t(ctx.r[7]));
    return Complete(ctx, overlapped, 50);
  }
  if (signed_in && (app == 0xFC || (app == 0xFB && !buf))) return Complete(ctx, overlapped, 50);
  CallOriginal("__imp__XMsgStartIORequest", ctx, base);
}
