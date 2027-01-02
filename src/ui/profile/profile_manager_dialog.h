#pragma once

#include <QDialog>

#include <filesystem>

class QListWidget;
class QPushButton;

namespace ui {
class TaskDialog;
}  // namespace ui::Profile

namespace ui::Profile {
class SettingsWidget;

// Testable seam for the Delete Profile confirmation (Workspace-iqry): fills
// a TaskDialog with the Delete Profile title, the profile name plus the
// removal warning as the main text, a cannot-be-undone note as content, the
// profile directory path in the details pane, a Question icon, and Yes/No
// command links. Shared between the dialog and the dialog tests.
void configure_delete_profile_dialog(TaskDialog &dlg, const QString &profile_name,
                                     const QString &profile_dir);

// MO2 ProfilesDialog::on_removeProfileButton_clicked (profilesdialog.cpp:250-262)
// asks a SECOND time, naming the exact folder, when the profile could not be
// loaded as a Profile object. GMM's equivalent of "could not be loaded" is a
// folder that is not a working profile: gone, or with no settings.ini (the
// file ProfileManager::repair regenerates). Exposed for the dialog tests;
// driving the modal Question itself is not possible offscreen.
[[nodiscard]] bool profile_needs_broken_confirm(const std::filesystem::path &dir);

// MO2's ProfilesDialog: list all profiles, create/copy/rename/delete, mark a
// default (startup) profile, and edit per-profile settings (Local Saves,
// Local Settings, Archive Invalidation). The engine stays Qt-free - this
// dialog drives engine::profile directly.
//
// The dialog never switches the active profile itself: the caller reads
// selected_profile() after exec() (or connects to the signals) and performs
// the switch. profiles_changed() fires after every list mutation so the
// caller can refresh the main-window selector.
class ManagerDialog : public QDialog {
  Q_OBJECT
public:
  // `profiles_dir` is the instance's profiles directory; `active_profile`
  // is the currently selected profile (cannot be deleted/renamed, shown
  // with an "(active)" marker); `default_profile` is the persisted startup
  // profile (shown with a "(default)" marker).
  ManagerDialog(const std::filesystem::path &profiles_dir,
                       const QString &active_profile,
                       const QString &default_profile = {}, QWidget *parent = nullptr);

  // Profile the user chose to switch to (Select button / double-click), or
  // empty when the dialog was closed without a selection.
  [[nodiscard]] QString selected_profile() const { return selected_; }

signals:
  // Emitted after the profile list changed (create/copy/rename/delete) so
  // the caller can refresh the main-window selector.
  void profiles_changed();
  // Emitted when the user marks a profile as the default (startup) profile.
  void default_profile_changed(const QString &name);

private:
  void refresh_list();
  void on_create();
  void on_copy();
  void on_rename();
  void on_delete_profile();
  void on_set_default();
  void on_select();
  void on_selection_changed();
  void load_settings_for(const QString &name);
  [[nodiscard]] QString current_item_name() const;

  std::filesystem::path profiles_dir_;
  QString active_profile_;
  QString default_profile_;
  QString selected_;

  QListWidget *list_                      = nullptr;
  SettingsWidget *settings_widget_ = nullptr;
  QPushButton *copy_btn_                  = nullptr;
  QPushButton *rename_btn_                = nullptr;
  QPushButton *delete_btn_                = nullptr;
  QPushButton *default_btn_               = nullptr;
  QPushButton *select_btn_                = nullptr;
};

}  // namespace ui::Profile