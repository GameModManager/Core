#pragma once

#include "ui/modinfo/mod_info_data.h"

#include <QDialog>
#include <QSet>

#include <functional>
#include <memory>
#include <utility>
#include <vector>

class QLabel;
class QPushButton;
class QTabWidget;

namespace ui {

class ModInfoTab;

// MO2's Mod Info Window: a tabbed dialog showing everything about one mod.
//  - prev/next buttons cycle the whole mod list (each switch persists edits)
//  - Delete key removes the current mod (regular mods only)
//  - tabs are movable; the last active tab + window geometry are remembered
// Tabs live in src/ui/modinfo/ and are created here in ModInfoTabId order.
class ModInfoDialog : public QDialog {
  Q_OBJECT
public:
  explicit ModInfoDialog(ModInfoData data,
                         std::vector<std::pair<QString, bool>> nav_list,
                         ModInfoTabId initial_tab, QWidget *parent = nullptr);
  ~ModInfoDialog() override;

  // Swaps in freshly rebuilt data for the current mod (e.g. after a conflict
  // recompute) and jumps to the Conflicts tab. Keeps the same mod selected.
  void reload_current(ModInfoData data);

  // Folder name of the mod currently displayed, empty when none.
  [[nodiscard]] QString current_mod_id() const;

  [[nodiscard]] const QSet<QString> &edited_mod_ids() const { return edited_ids_; }

  // Set the builder used by prev/next to rebuild ModInfoData on demand.
  void set_data_builder(std::function<ModInfoData(const QString &)> builder) {
    data_builder_ = std::move(builder);
  }

protected:
  void keyPressEvent(QKeyEvent *event) override;
  void closeEvent(QCloseEvent *event) override;
  void moveEvent(QMoveEvent *event) override;

private:
  void load_index(int index);
  void switch_to(int index);
  void update_tab_enabled_states();
  // MO2 GeometrySettings::modInfoTabOrder(): the visual tab sequence, saved
  // as ModInfoTabId integers and re-applied on the next open.
  void save_tab_order();
  void restore_tab_order();
  // MO2 ModInfoDialog::setTabsColors (modinfodialog.cpp:603): a tab with no
  // data for the current mod wears the Disabled WindowText colour, one with
  // data wears the palette default.
  void update_tab_colors();
  // Nearest non-separator mod index in direction `dir` (+1 next, -1 prev)
  // from `from`, or -1 when there is none. Separators are never worth
  // viewing, so prev/next cycle past them.
  int next_nav_index(int from, int dir) const;
  bool can_switch() const;
  void persist_geometry();
  void restore_geometry();
  void on_delete_mod();

  // Builder callback: given a mod id, returns the fully populated ModInfoData.
  // Set by the controller so prev/next can rebuild on demand.
  std::function<ModInfoData(const QString &)> data_builder_;

  void set_current_data(ModInfoData data);
  QSet<QString> edited_ids_;
  ModInfoData current_mod_data_;
  std::vector<std::pair<QString, bool>> nav_list_;
  int nav_index_           = -1;
  QTabWidget *tabs_        = nullptr;
  QLabel *mod_name_        = nullptr;
  QPushButton *prev_btn_   = nullptr;
  QPushButton *next_btn_   = nullptr;
  QPushButton *delete_btn_ = nullptr;
  std::vector<ModInfoTab *> tab_order_;
  std::vector<bool> tab_loaded_;
  std::vector<bool> tab_activated_;
};

}  // namespace ui
