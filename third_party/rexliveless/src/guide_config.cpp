#include "guide_dialog.h"

namespace rexglue_guide {
void GuideDialog::ConfigRows(std::vector<Row>& rows, Page&) {
  rows.push_back({.label = "PC Settings",
                 .sub = "Open Options from the game's main or pause menu for video, sound, controls and saves.",
                 .disabled = true});
}

}
