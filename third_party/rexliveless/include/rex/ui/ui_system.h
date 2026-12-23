#pragma once
#include <algorithm>
#include <vector>
#include <imgui.h>
#include <rex/utility.h>

namespace rex::ui {
class DialogBase {
 public:
  virtual ~DialogBase() = default;
  virtual bool Draw(ImGuiIO& io) = 0;
};

// The title already owns the ImGui context, window, renderer and UI mutex.
class IUISystem {
 public:
  ScopeGuard AddDialog(DialogBase& dialog) {
    dialogs_.push_back(&dialog);
    return ScopeGuard([this, ptr = &dialog] { std::erase(dialogs_, ptr); });
  }
  void Draw() { for (auto* dialog : dialogs_) dialog->Draw(ImGui::GetIO()); }
 private:
  std::vector<DialogBase*> dialogs_;
};
}
