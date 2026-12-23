// Achievements, leaderboards and what the Guide reports about the title.

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "guest.h"
#include "xam/xam.h"

#include "guide_dialog.h"
#include "image.h"
#include "live_sessions.h"
#include "live_stats.h"
#include "log.h"

namespace rexglue_guide {

using namespace ui;
using assets::Sound;

void GuideDialog::AchievementsRows(std::vector<Row>& rows, Page&) {
  const auto title = guest::RunningTitleId();
  if (!title) {
    rows.push_back({.label = "Achievements load with the game", .disabled = true});
    return;
  }
  auto list = xam::Achievements();
  std::stable_sort(list.begin(), list.end(), [&](const auto& a, const auto& b) {
    return bool(a.unlocked) > bool(b.unlocked);
  });
  for (const auto& a : list) {
    const bool unlocked = bool(a.unlocked);
    rows.push_back({.label = a.name, .raw_label = true,
                    .sub = unlocked || a.locked_description.empty() ? a.description
                                                                       : a.locked_description,
                    .detail = std::to_string(a.gamerscore) + " G",
                    .icon = AchievementIcon(a.image),
                    .icon_dim = !unlocked});
  }
  if (rows.empty()) rows.push_back({.label = "This game has no achievements", .disabled = true});
}

std::vector<std::pair<uint32_t, std::string>> GuideDialog::ListedLeaderboards() {
  const TitleInfo* t = backend_->title(CurrentTitleId());
  auto hidden = [t](uint32_t id) {
    return t && std::find(t->hidden_boards.begin(), t->hidden_boards.end(), id) != t->hidden_boards.end();
  };
  std::vector<std::pair<uint32_t, std::string>> list;
  for (const auto& board : stats::Leaderboards()) {
    if (hidden(board.id)) continue;
    const auto named = t ? t->boards.find(board.id) : decltype(t->boards.end()){};
    list.push_back({board.id, t && named != t->boards.end() ? named->second : board.name});
  }
  // Ones only an admin named (the game left them "...").
  if (t) {
    for (const auto& [id, name] : t->boards) {
      if (std::none_of(list.begin(), list.end(), [id](const auto& b) { return b.first == id; })) list.push_back({id, name});
    }
  }
  return list;
}

void GuideDialog::LeaderboardsRows(std::vector<Row>& rows, Page&) {
  for (const auto& [id, name] : ListedLeaderboards()) {
    rows.push_back({.label = name, .raw_label = true, .activate = [this, id, name] {
                      Push({PageKind::kLeaderboard, name, std::to_string(id)});
                    }});
  }
  if (rows.empty()) rows.push_back({.label = "This game has no leaderboards", .disabled = true});
}

std::string GuideDialog::CurrentTitleId() const {
  const auto title = guest::RunningTitleId();
  if (!title) return "";
  char title_id[9];
  std::snprintf(title_id, sizeof(title_id), "%08X", title);
  return title_id;
}

ImTextureID GuideDialog::GameIcon(const std::string& title_id, int64_t version, bool* loading) {
  if (loading) *loading = false;
  if (version < 0) {
    const TitleInfo* t = backend_->title(title_id);
    version = t ? t->icon : 0;
  }
  if (!version) {
    // No icon from an admin: the game's own tile from the Gamerpic Database,
    // which has its title ids in lowercase.
    std::string id = title_id;
    std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return GameGamerpicTexture(id, "8000", false, loading);
  }
  const std::string key = title_id + "_" + std::to_string(version);
  if (auto it = game_icons_.find(key); it != game_icons_.end()) return it->second;
  const std::string file = backend_->TitleIcon(title_id, version);
  if (file.empty()) {
    if (loading) *loading = true;
    return 0;  // downloading
  }
  int w = 0, h = 0;
  const std::vector<uint8_t> rgba = image::Decode(file.data(), file.size(), &w, &h);
  return game_icons_[key] = rgba.empty() ? ImTextureID(0) : textures_.Rgba("game_icon:" + key, rgba.data(), w, h);
}

namespace {

// How long a profile's games stay as read before a page showing them reads
// them again.
constexpr float kProfileRefresh = 30.0f;

std::string AchievementCount(uint32_t unlocked, uint32_t total) {
  return std::to_string(unlocked) + (total ? Translate(" of ") + std::to_string(total) : "") +
         (total == 1 || (!total && unlocked == 1) ? " achievement" : " achievements");
}

}  // namespace

void GuideDialog::PlayerGamesRows(std::vector<Row>& rows, Page& page) {
  const std::string gamertag = page.arg;
  auto& f = player_games_[gamertag];
  if (!f.loading && time_ - f.at >= kProfileRefresh) {
    f.loading = true;
    backend_->PlayerGames(gamertag, [this, gamertag](const Result& r, std::vector<PlayedGame> games) {
      auto& g = player_games_[gamertag];
      g.loading = false;
      g.at = time_;
      g.error = r.ok ? "" : r.error;
      if (r.ok) g.value = std::move(games);
    });
  }
  if (f.at < -999.0f) {
    rows.push_back({.label = "Loading...", .disabled = true});
    return;
  }
  if (!f.error.empty() && f.value.empty()) {
    rows.push_back({.label = "Couldn't load the games", .sub = f.error, .disabled = true});
    return;
  }
  for (const PlayedGame& g : f.value) {
    rows.push_back({.label = g.name, .raw_label = true,
                    .sub = AchievementCount(g.achievements, g.achievements_total) + "  -  " + TimeAgo(g.last_played),
                    .detail = std::to_string(g.gamerscore) +
                              (g.gamerscore_total ? " / " + std::to_string(g.gamerscore_total) : "") + " G",
                    .lazy_icon = [this, id = g.title_id, v = g.icon](bool* loading) { return GameIcon(id, v, loading); },
                    .activate = [this, gamertag, g] {
                      Push({PageKind::kPlayerGame, g.name, gamertag + "|" + g.title_id});
                    }});
  }
  if (rows.empty()) rows.push_back({.label = "No games played yet", .disabled = true});
}

void GuideDialog::PlayerGameRows(std::vector<Row>& rows, Page& page) {
  const size_t bar = page.arg.find('|');
  const std::string gamertag = page.arg.substr(0, bar);
  const std::string title_id = bar == std::string::npos ? "" : page.arg.substr(bar + 1);
  auto& f = player_game_[page.arg];
  if (!f.loading && time_ - f.at >= kProfileRefresh) {
    f.loading = true;
    backend_->PlayerGame(gamertag, title_id, [this, key = page.arg](const Result& r, PlayedGameDetail detail) {
      auto& g = player_game_[key];
      g.loading = false;
      g.at = time_;
      g.error = r.ok ? "" : r.error;
      if (r.ok) g.value = std::move(detail);
    });
  }
  if (f.at < -999.0f) {
    rows.push_back({.label = "Loading...", .disabled = true});
    return;
  }
  if (!f.error.empty() && f.value.achievements.empty() && f.value.boards.empty()) {
    rows.push_back({.label = "Couldn't load the game", .sub = f.error, .disabled = true});
    return;
  }
  // The game running here has its achievements' pictures and descriptions;
  // others have only what the server keeps.
  const bool running = title_id == CurrentTitleId();
  std::map<uint32_t, xam::Achievement> local;
  if (running) {
    for (const auto& a : xam::Achievements()) local[a.id] = a;
  }
  for (const BoardPlace& b : f.value.boards) {
    Row row{.label = b.name, .raw_label = true,
            .sub = "#" + std::to_string(b.rank) + Translate(" of ") + std::to_string(b.total),
            .detail = FormatScore(std::llround(b.rating)),
            .glyph = Glyph::kPeople};
    if (running) row.activate = [this, b] { Push({PageKind::kLeaderboard, b.name, std::to_string(b.id)}); };
    rows.push_back(std::move(row));
  }
  for (const AchievementRecord& a : f.value.achievements) {
    Row row{.label = a.label, .sub = "Unlocked " + TimeAgo(a.unlocked), .detail = std::to_string(a.gamerscore) + " G"};
    if (auto it = local.find(a.id); it != local.end()) {
        row.icon = AchievementIcon(it->second.image);
      if (!it->second.description.empty()) row.sub = it->second.description;
    } else if (a.icon) {
      // From the server (an admin's Guide gave it the game's icons).
      row.lazy_icon = [this, title_id, id = a.id, v = a.icon](bool* loading) {
        return RemoteAchievementIcon(title_id, id, v, loading);
      };
    } else {
      row.glyph = Glyph::kTrophy;
    }
    rows.push_back(std::move(row));
  }
  if (rows.empty()) rows.push_back({.label = "Nothing unlocked or ranked yet", .disabled = true});
}

std::string GuideDialog::PlayerGameSummary(const Page& page) {
  const size_t bar = page.arg.find('|');
  if (bar == std::string::npos) return "";
  auto it = player_games_.find(page.arg.substr(0, bar));
  if (it == player_games_.end()) return "";
  for (const PlayedGame& g : it->second.value) {
    if (g.title_id != page.arg.substr(bar + 1)) continue;
    return AchievementCount(g.achievements, g.achievements_total) + "  -  " + std::to_string(g.gamerscore) +
           (g.gamerscore_total ? Translate(" of ") + std::to_string(g.gamerscore_total) : "") + " G";
  }
  return "";
}

void GuideDialog::LeaderboardRows(std::vector<Row>& rows, Page& page) {
  const bool in = backend_->signed_in();
  const stats::Board board = stats::TopRows(uint32_t(std::strtoul(page.arg.c_str(), nullptr, 10)));
  if (board.loading) {
    rows.push_back({.label = "Loading...", .disabled = true});
    return;
  }
  if (board.failed) {
    rows.push_back({.label = "Couldn't reach RexLiveless", .sub = "Try again in a moment.", .disabled = true});
    return;
  }
  const uint64_t me = backend_->me().xuid;
  for (const stats::BoardRow& r : board.rows) {
    const bool mine = r.xuid == me;
    rows.push_back({.label = std::to_string(r.rank) + ".  " + r.gamertag,
                    .detail = FormatScore(r.rating),
                    .unread = mine,
                    .activate = [this, gt = r.gamertag, mine] { Push({PageKind::kGamercard, mine ? "Profile" : gt, gt}); }});
  }
  if (rows.empty()) rows.push_back({.label = "No scores yet", .sub = "Be the first on this leaderboard.", .disabled = true});
}

std::string GuideDialog::AchievementSummary() {
  const auto title = guest::RunningTitleId();
  if (!title) return "";
  int total = 0, unlocked = 0;
  for (const auto& a : xam::Achievements()) {
    ++total;
    unlocked += bool(a.unlocked);
  }
  return total ? std::to_string(unlocked) + Translate(" of ") + std::to_string(total) : "";
}

void GuideDialog::DropAchievementListener() {
  achievement_title_ = 0;
  achievement_seen_.clear();
}

void GuideDialog::WatchAchievements() {
  const auto title = guest::RunningTitleId();
  if (!title) { DropAchievementListener(); return; }
  const bool baseline = achievement_title_ != title;
  if (baseline) { DropAchievementListener(); achievement_title_ = title; }
  for (const auto& a : xam::Achievements()) {
    const auto prior = achievement_seen_.find(a.id);
    if (!baseline && prior != achievement_seen_.end() && !prior->second && a.unlocked) {
      Toast t;
      // Upload only when the notification reaches the front of the queue.
      t.achievement_image = a.image;
      t.line1 = "Achievement unlocked";
      t.line2 = std::to_string(a.gamerscore) + "G - " + a.name;
      ShowToast(std::move(t));
    }
    achievement_seen_[a.id] = a.unlocked;
  }
}

void GuideDialog::ReportTitle() {
  if (time_ - last_report_ < 5.0f) return;
  last_report_ = time_;
  const auto title = guest::RunningTitleId();
  if (!title) return;
  char title_id[9];
  std::snprintf(title_id, sizeof(title_id), "%08X", title);
  // Every player is playing; achievements are player 1's (the runtime's
  // profile).
  for (auto& b : backends_) {
    if (b) b->SetTitle(title_id, config_.title_name);
  }
  Backend* player1 = backends_[0].get();
  if (!player1 || !player1->signed_in() || !player1->connected()) return;
  sessions::RefreshFriendSessions();
  // The game's name, achievement totals and named leaderboards, for profiles
  // and the server's list of games (sent once a session).
  uint32_t achievements_total = 0, gamerscore_total = 0;
  for (const auto& a : xam::Achievements()) {
    ++achievements_total;
    gamerscore_total += a.gamerscore;
  }
  std::map<uint32_t, std::string> boards;
  for (const auto& b : stats::Leaderboards()) boards[b.id] = b.name;
  player1->ReportTitleInfo(title_id, config_.title_name, achievements_total, gamerscore_total, boards);
  std::vector<AchievementRecord> unlocked;
  for (const auto& a : xam::Achievements()) {
    if (!a.unlocked || !a.pending_xuid || a.pending_xuid != player1->me().xuid) continue;
    unlocked.push_back({a.id, a.gamerscore, a.name, int64_t(a.unlocked)});
  }
  if (!unlocked.empty()) {
    player1->on_achievements_reported = xam::ConfirmAchievements;
    player1->ReportAchievements(title_id, unlocked);
  }
}

ImTextureID GuideDialog::AchievementIcon(uint32_t image, bool retry) {
  const auto title = guest::RunningTitleId();
  if (!title) return 0;
  const uint64_t key = uint64_t(title) << 32 | image;
  const auto it = achievement_icons_.find(key);
  if (it != achievement_icons_.end() && (it->second || !retry)) return it->second;
  const auto name = "achievement:" + std::to_string(key);
  // The texture cache also remembers failed uploads. Only evict a failed entry.
  if (it != achievement_icons_.end()) textures_.Drop(name);
  const auto file = xam::AchievementImage(image);
  return achievement_icons_[key] = file.empty() ? ImTextureID(0) : textures_.Picture(name, file);
}

// Another player's achievement in a game the server has its icon for.
ImTextureID GuideDialog::RemoteAchievementIcon(const std::string& title_id, uint32_t id, int64_t version,
                                               bool* loading) {
  const std::string file = backend_->AchievementIconImage(title_id, id, version);
  if (loading) *loading = file.empty();
  if (file.empty()) return 0;
  const std::string key = "ach:" + title_id + "/" + std::to_string(id) + "_" + std::to_string(version);
  return textures_.Picture(key, std::span(reinterpret_cast<const uint8_t*>(file.data()), file.size()));
}

}  // namespace rexglue_guide
