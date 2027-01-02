#include "ui/profile/profile_manager_dialog.h"

#include "engine/log/logger.h"
#include "engine/profile/profile.h"
#include "engine/profile/profile_creation.h"
#include "engine/util/fs_utils.h"
#include "ui/profile/profile_create_dialog.h"
#include "ui/profile/profile_settings_widget.h"
#include "ui/settings/settings.h"
#include "ui/widgets/task_dialog.h"

#include <QDialogButtonBox>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QListWidget>
#include <QMessageBox>
#include <QObject>
#include <QPushButton>
#include <QVBoxLayout>

namespace ui {

namespace {

  // Human-readable result for a failed profile operation (the engine returns
  // error strings; the UI shows them in a message box).
  void show_error(QWidget *parent, const QString &title, const std::string &error) {
    QMessageBox::warning(parent, title, QString::fromStdString(error));
  }

}  // namespace

ProfileManagerDialog::ProfileManagerDialog(const std::filesystem::path &profiles_dir,
                                           const QString &active_profile,
                                           const QString &default_profile,
                                           QWidget *parent)
    : QDialog(parent), profiles_dir_(profiles_dir), active_profile_(active_profile),
      default_profile_(default_profile) {
  setWindowTitle(tr("Profile Manager"));
  setMinimumSize(480, 420);

  auto *root = new QVBoxLayout(this);

  list_ = new QListWidget(this);
  root->addWidget(list_, 1);

  // Per-profile settings (MO2's ProfilesDialog checkboxes).
  auto *settings_group  = new QGroupBox(tr("Profile settings"), this);
  auto *settings_layout = new QVBoxLayout(settings_group);
  settings_widget_      = new ProfileSettingsWidget(settings_group);
  settings_layout->addWidget(settings_widget_);
  root->addWidget(settings_group);

  // Action buttons.
  auto *buttons    = new QHBoxLayout;
  auto *create_btn = new QPushButton(tr("Create"), this);
  copy_btn_        = new QPushButton(tr("Copy"), this);
  rename_btn_      = new QPushButton(tr("Rename"), this);
  delete_btn_      = new QPushButton(tr("Delete"), this);
  default_btn_     = new QPushButton(tr("Set Default"), this);
  buttons->addWidget(create_btn);
  buttons->addWidget(copy_btn_);
  buttons->addWidget(rename_btn_);
  buttons->addWidget(delete_btn_);
  buttons->addWidget(default_btn_);
  buttons->addStretch(1);
  root->addLayout(buttons);

  auto *bottom = new QHBoxLayout;
  select_btn_  = new QPushButton(tr("Select"), this);
  select_btn_->setDefault(true);
  auto *close_btn = new QPushButton(tr("Close"), this);
  bottom->addStretch(1);
  bottom->addWidget(select_btn_);
  bottom->addWidget(close_btn);
  root->addLayout(bottom);

  connect(create_btn, &QPushButton::clicked, this, &ProfileManagerDialog::on_create);
  connect(copy_btn_, &QPushButton::clicked, this, &ProfileManagerDialog::on_copy);
  connect(rename_btn_, &QPushButton::clicked, this, &ProfileManagerDialog::on_rename);
  connect(delete_btn_, &QPushButton::clicked, this,
          &ProfileManagerDialog::on_delete_profile);
  connect(default_btn_, &QPushButton::clicked, this,
          &ProfileManagerDialog::on_set_default);
  connect(select_btn_, &QPushButton::clicked, this, &ProfileManagerDialog::on_select);
  connect(close_btn, &QPushButton::clicked, this, &QDialog::reject);
  connect(list_, &QListWidget::currentItemChanged, this,
          [this](QListWidgetItem *current, QListWidgetItem *) {
            Q_UNUSED(current)
            on_selection_changed();
          });
  connect(list_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *) {
    on_select();
  });

  // Per-profile settings toggles persist immediately (MO2 behavior).
  connect(settings_widget_, &ProfileSettingsWidget::settings_changed, this, [this]() {
    const QString name = current_item_name();
    if (name.isEmpty()) {
      return;
    }
    const auto dir = profiles_dir_ / name.toStdString();
    std::string error;
    if (!engine::profile::profile_settings_readable(dir, &error)) {
      show_error(this, tr("Profile Settings"), error);
      load_settings_for(name);
      return;
    }
    engine::profile::ProfileManager profile(dir);
    profile.set_local_saves(settings_widget_->local_saves());
    profile.set_local_settings(settings_widget_->local_settings());
    profile.set_automatic_archive_invalidation(
        settings_widget_->archive_invalidation());
    if (!profile.save_settings()) {
      QMessageBox::warning(this, tr("Profile Settings"),
                           tr("Could not save profile settings."));
      load_settings_for(name);
    }
  });

  refresh_list();
}

QString ProfileManagerDialog::current_item_name() const {
  auto *item = list_->currentItem();
  if (!item) {
    return {};
  }
  return item->data(Qt::UserRole).toString();
}

void ProfileManagerDialog::refresh_list() {
  const QString previous = current_item_name();
  list_->clear();

  const auto names = engine::profile::list_profiles(profiles_dir_);
  for (const auto &name : names) {
    const QString qname = QString::fromStdString(name);
    // A lossy conversion could redirect a subsequent delete or rename.
    if (qname.toStdString() != name)
      continue;
    QString label = qname;
    if (qname == active_profile_) {
      label += tr("  (active)");
    } else if (qname == default_profile_) {
      label += tr("  (default)");
    }
    auto *item = new QListWidgetItem(label, list_);
    item->setData(Qt::UserRole, qname);
    if (qname == active_profile_) {
      QFont font = item->font();
      font.setBold(true);
      item->setFont(font);
    }
  }

  // Restore the previous selection (or the active profile on first open).
  if (!previous.isEmpty()) {
    for (int i = 0; i < list_->count(); ++i) {
      if (list_->item(i)->data(Qt::UserRole).toString() == previous) {
        list_->setCurrentRow(i);
        break;
      }
    }
  } else if (list_->count() > 0) {
    list_->setCurrentRow(0);
  }
  on_selection_changed();
}

void ProfileManagerDialog::on_create() {
  QStringList existing;
  for (int i = 0; i < list_->count(); ++i) {
    existing << list_->item(i)->data(Qt::UserRole).toString();
  }

  ProfileCreateDialog dialog(existing, {}, this);
  if (dialog.exec() != QDialog::Accepted) {
    return;
  }
  const std::string name = dialog.profile_name().toStdString();
  const auto &s          = Settings::instance();
  const engine::profile::ProfileSeed seed{
      s.local_inis(), s.local_saves(), s.archive_invalidation()};
  auto result =
      engine::profile::create_fresh_profile(profiles_dir_, name, {}, &seed);
  if (!result.success) {
    show_error(this, tr("Create Profile"), result.error);
    return;
  }
  refresh_list();
  emit profiles_changed();
}

void ProfileManagerDialog::on_copy() {
  const QString source = current_item_name();
  if (source.isEmpty()) {
    return;
  }
  QStringList existing;
  for (int i = 0; i < list_->count(); ++i) {
    existing << list_->item(i)->data(Qt::UserRole).toString();
  }

  ProfileCreateDialog dialog(existing, source, this);
  dialog.setWindowTitle(tr("Copy Profile"));
  if (dialog.exec() != QDialog::Accepted) {
    return;
  }
  const std::string new_name = dialog.profile_name().toStdString();
  auto result = engine::profile::copy_profile(profiles_dir_, new_name,
                                              profiles_dir_ / source.toStdString());
  if (!result.success) {
    show_error(this, tr("Copy Profile"), result.error);
    return;
  }
  refresh_list();
  emit profiles_changed();
}

void ProfileManagerDialog::on_rename() {
  const QString old_name = current_item_name();
  if (old_name.isEmpty()) {
    return;
  }
  std::error_code ec;
  if (old_name == active_profile_ ||
      (!active_profile_.isEmpty() &&
       std::filesystem::equivalent(profiles_dir_ / old_name.toStdString(),
                                   profiles_dir_ / active_profile_.toStdString(), ec))) {
    QMessageBox::warning(this, tr("Renaming active profile"),
                         tr("The active profile cannot be renamed. Please switch to a "
                            "different profile first."));
    return;
  }

  bool ok          = false;
  QString new_name = QInputDialog::getText(this, tr("Rename Profile"), tr("New name:"),
                                           QLineEdit::Normal, old_name, &ok);
  if (!ok)
    return;

  // MO2 ProfilesDialog::on_renameButton_clicked (profilesdialog.cpp:296-305)
  // re-prompts until the name is usable, warning with the same "Invalid name"
  // text the copy path uses rather than accepting a name no folder can carry.
  QString fixed;
  while (true) {
    fixed = QString::fromStdString(
        engine::sanitize_directory_name(new_name.trimmed().toStdString()));
    if (!fixed.isEmpty())
      break;
    QMessageBox::warning(this, tr("Invalid name"), tr("Invalid profile name"));
    const QString retry = QInputDialog::getText(
        this, tr("Rename Profile"), tr("New name:"), QLineEdit::Normal, new_name, &ok);
    if (!ok)
      return;
    new_name = retry;
  }
  if (fixed == old_name)
    return;

  std::string error;
  if (!engine::profile::rename_profile(profiles_dir_, old_name.toStdString(),
                                       fixed.toStdString(), &error)) {
    // A settings sync failure can leave the renamed directory in place.
    show_error(this, tr("Rename Profile"), error);
  }
  refresh_list();
  emit profiles_changed();
}

void configure_delete_profile_dialog(TaskDialog &dlg, const QString &profile_name,
                                     const QString &profile_dir) {
  // The name leads its clause rather than dangling mid-sentence: one quoted
  // occurrence, and a wrap can only land on a clause boundary, never inside
  // the quotes or between a name and its verb.
  dlg.title(QObject::tr("Delete Profile"))
      .main(QObject::tr("Delete this profile? \"%1\" and its profile-specific "
                        "files, including save games, will be removed.")
                .arg(profile_name))
      .content(QObject::tr("This cannot be undone."))
      .details(profile_dir)
      .icon(QMessageBox::Question)
      .add_button({QObject::tr("Yes"), "", QMessageBox::Yes})
      .add_button({QObject::tr("No"), "", QMessageBox::No});
}

bool profile_needs_broken_confirm(const std::filesystem::path &dir) {
  std::error_code ec;
  return !std::filesystem::is_directory(dir, ec) ||
         !std::filesystem::exists(dir / "settings.ini", ec);
}

void ProfileManagerDialog::on_delete_profile() {
  const QString name = current_item_name();
  if (name.isEmpty()) {
    return;
  }
  if (name == active_profile_) {
    QMessageBox::warning(this, tr("Deleting active profile"),
                         tr("The active profile cannot be deleted. Please switch to a "
                            "different profile first."));
    return;
  }

  const auto dir  = profiles_dir_ / name.toStdString();
  auto dir_string = QString::fromStdString(dir.string());

  TaskDialog dlg(this, {});
  configure_delete_profile_dialog(dlg, name, dir_string);
  if (dlg.exec() != QMessageBox::Yes) {
    return;
  }

  if (profile_needs_broken_confirm(dir) &&
      QMessageBox::question(
          this, tr("Profile broken"),
          tr("This profile you're about to delete seems to be broken or the path is "
             "invalid. I'm about to delete the following folder: \"%1\". Proceed?")
              .arg(dir_string),
          QMessageBox::Yes | QMessageBox::No) == QMessageBox::No) {
    return;
  }

  engine::profile::ProfileManager profile(dir);
  const auto result = profile.remove(/*is_active=*/false);
  switch (result) {
  case engine::profile::ProfileRemoveResult::Removed:
    break;
  case engine::profile::ProfileRemoveResult::NotFound:
    show_error(this, tr("Delete Profile"), "profile directory does not exist");
    return;
  case engine::profile::ProfileRemoveResult::ActiveProfile:
    show_error(this, tr("Delete Profile"), "the active profile cannot be deleted");
    return;
  case engine::profile::ProfileRemoveResult::PermissionDenied:
    show_error(this, tr("Delete Profile"), "could not delete the profile directory");
    return;
  case engine::profile::ProfileRemoveResult::PartialFailure:
    show_error(this, tr("Delete Profile"),
               "some profile contents were deleted, but the directory still exists");
    return;
  }

  if (name == default_profile_) {
    default_profile_.clear();
    emit default_profile_changed({});
  }
  refresh_list();
  emit profiles_changed();
}

void ProfileManagerDialog::on_set_default() {
  const QString name = current_item_name();
  if (name.isEmpty()) {
    return;
  }
  default_profile_ = name;
  emit default_profile_changed(name);
  refresh_list();
}

void ProfileManagerDialog::on_select() {
  const QString name = current_item_name();
  if (name.isEmpty()) {
    return;
  }
  std::string error;
  const auto dir = engine::profile::resolve_profile_directory(
      profiles_dir_, name.toStdString(), &error);
  if (dir.empty() || !engine::profile::profile_state_readable(dir, &error)) {
    show_error(this, tr("Switch Profile"), error);
    return;
  }
  selected_ = QString::fromStdString(dir.filename().string());
  accept();
}

void ProfileManagerDialog::on_selection_changed() {
  const QString name       = current_item_name();
  const bool has_selection = !name.isEmpty();
  copy_btn_->setEnabled(has_selection);
  rename_btn_->setEnabled(has_selection);
  delete_btn_->setEnabled(has_selection);
  default_btn_->setEnabled(has_selection);
  select_btn_->setEnabled(has_selection);
  load_settings_for(name);
}

void ProfileManagerDialog::load_settings_for(const QString &name) {
  // The widget blocks its own signals while loading, so this never triggers
  // the save-on-toggle handler.
  const auto dir = profiles_dir_ / name.toStdString();
  std::string error;
  if (name.isEmpty() || !engine::profile::profile_settings_readable(dir, &error)) {
    settings_widget_->set_profile({});
    settings_widget_->setToolTip(QString::fromStdString(error));
    return;
  }
  settings_widget_->setToolTip({});
  settings_widget_->set_profile(dir);
}

}  // namespace ui