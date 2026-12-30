#include "ui/controllers/mod_actions.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/launch_controller.h"
#include "ui/controllers/mod_store.h"
#include "ui/controllers/queue_controller.h"
#include "ui/panels/downloads_tab.h"
#include "ui/widgets/mod_list_sort_proxy.h"
#include "engine/backup/backup_service.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/instance/instance_utils.h"
#include "engine/instance/toml_utils.h"
#include "engine/log/logger.h"
#include "engine/mod/meta/categories.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/profile/profile.h"
#include "engine/profile/profile_creation.h"
#include "engine/plugin_host/category_factory.h"
#include "engine/util/fs_utils.h"
#include "platform/platform.h"
#include "ui/main_window/main_window.h"
#include "ui/settings/settings.h"
#include "ui/widgets/error_popup.h"
#include "ui/widgets/exec_controls_bar.h"
#include "ui/widgets/right_panel.h"
#include "ui/widgets/list_dialog.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/mod_table_view.h"
#include "ui/widgets/task_dialog.h"
#include "ui/workers/pipeline_worker.h"

#include <QColorDialog>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QInputDialog>
#include <QPersistentModelIndex>
#include <QPromise>
#include <QThreadPool>
#include <QMessageBox>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QSet>
#include <QUuid>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "ui/widgets/status_bar.h"

namespace ui {

namespace {

  bool write_separator_color_file(const std::filesystem::path &mod_dir,
                                  const QString &color) {
    auto meta_path = mod_dir / "meta.ini";
    engine::ModMeta meta;
    std::error_code ec;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(mod_dir, ec)))
      return false;
    const auto status = std::filesystem::symlink_status(meta_path, ec);
    if (status.type() != std::filesystem::file_type::not_found) {
      if (ec || !std::filesystem::is_regular_file(status))
        return false;
      QFile file(meta_path);
      if (!file.open(QIODevice::ReadOnly))
        return false;
      const auto content = file.readAll();
      if (file.error() != QFileDevice::NoError || !meta.parse(content.toStdString()))
        return false;
    }

    const bool had_color = !meta.get("General", "color").empty();

    if (color.isEmpty()) {
      if (!had_color)
        return true;  // nothing stored - nothing to clear
      // Drop sections left empty by the reset, including a color-only file.
      engine::ModMeta rebuilt;
      for (const auto &section : meta.sections()) {
        for (const auto &key : meta.keys(section)) {
          if (section == "General" && key == "color")
            continue;
          rebuilt.set(section, key, meta.get(section, key));
        }
      }
      if (rebuilt.sections().empty())
        return QFile(meta_path).remove();
      return rebuilt.save_file(meta_path);
    }

    meta.set("General", "color", color.toStdString());
    return meta.save_file(meta_path);
  }

}  // namespace

ModActions::ModActions(MainWindow *w) : w_(w) {}

QStringList ModActions::selected_mod_ids() const {
  QStringList ids;
  const auto sel = w_->mod_view_->selectionModel()->selectedRows();
  ids.reserve(sel.size());
  for (const auto &idx : sel) {
    const int r = to_source_row_cb_ ? to_source_row_cb_(idx) : idx.row();
    if (r >= 0 && r < w_->mod_model_->mods().size())
      ids.append(w_->mod_model_->mods()[r].id);
  }
  return ids;
}

void ModActions::set_sync_mod_enable_state(
    std::function<void(const QString &, bool)> cb) {
  set_sync_mod_enable_batch([cb = std::move(cb)](const QStringList &ids, bool enabled) {
    if (cb)
      for (const auto &id : ids)
        cb(id, enabled);
  });
}

void ModActions::set_refresh_data_tab(std::function<void()> cb) {
  refresh_data_tab_cb_ = std::move(cb);
}

void ModActions::set_apply_mod_filter(std::function<void()> cb) {
  apply_mod_filter_cb_ = std::move(cb);
}

void ModActions::set_to_source_row(std::function<int(const QModelIndex &)> cb) {
  to_source_row_cb_ = std::move(cb);
}

void ModActions::set_load_mods_from_game(std::function<void()> cb) {
  load_mods_from_game_cb_ = std::move(cb);
}

void configure_remove_mods_dialog(TaskDialog &dlg, const QStringList &mod_names) {
  dlg.title(QObject::tr("Remove Mods"))
      .main(QObject::tr("Move %1 mod(s) to the trash bin?").arg(mod_names.size()))
      .content(QObject::tr("Their files stay in the system trash and can be "
                           "restored."))
      .details(mod_names.join("\n"))
      .icon(QMessageBox::Question)
      .add_button({QObject::tr("Yes"), "", QMessageBox::Yes})
      .add_button({QObject::tr("No"), "", QMessageBox::No});
}

void ModActions::remove_selected_mods() {
  auto sel = w_->mod_view_->selectionModel()->selectedRows();
  if (sel.isEmpty())
    return;

  QStringList names;
  QStringList ids;
  QStringList skipped;
  for (const auto &idx : sel) {
    int r = to_source_row_cb_ ? to_source_row_cb_(idx) : idx.row();
    if (r < 0 || r >= w_->mod_model_->mods().size())
      continue;
    const auto &entry = w_->mod_model_->mods()[r];
    const QString reason = ModStore::removal_block_reason(entry);
    if (!reason.isEmpty()) {
      skipped.append(reason);
      continue;
    }
    names.append(entry.name);
    ids.append(entry.id);
  }
  if (!skipped.isEmpty())
    QMessageBox::warning(w_, QObject::tr("Remove Mods"), skipped.join("\n\n"));
  if (names.isEmpty())
    return;

  TaskDialog dlg(w_, {});
  configure_remove_mods_dialog(dlg, names);
  if (dlg.exec() != QMessageBox::Yes)
    return;

  const auto result = store_->remove(ids);
  if (!result.all_ok()) {
    QStringList lines;
    for (const auto &f : result.failed)
      lines << f.reason;
    QMessageBox::warning(w_, QObject::tr("Remove Mods"), lines.join("\n\n"));
  }
}

void ModActions::move_to_separator(const QString &mod_id, const QString &sep_id) {
  // Placement lives in the model: the mod lands in the LAST slot inside the
  // separator's band (lowest priority / last top-down), never first.
  w_->mod_model_->move_to_separator(mod_id, sep_id);
}

void ModActions::send_to_separator(const QString &mod_id) {
  // MO2 sendModsToSeparator (modlistviewactions.cpp:661-701): collect the
  // separators in mod-list order into the shared ListDialog and move the mod
  // to the chosen one. Ids ride item data so duplicate display names can't
  // misresolve.
  QStringList names;
  QList<QVariant> ids;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.is_separator) {
      names << m.name;
      ids << m.id;
    }
  }
  if (names.isEmpty())
    return;

  ui::ListDialog dlg(w_);
  dlg.setWindowTitle(QObject::tr("Select a separator..."));
  dlg.setChoices(names);
  dlg.setChoiceData(ids);
  if (dlg.exec() != QDialog::Accepted)
    return;
  const QString sep_id = dlg.getChoiceData().toString();
  if (!sep_id.isEmpty())
    move_to_separator(mod_id, sep_id);
}

void ModActions::send_selected_to_separator(const QStringList &mod_ids) {
  if (mod_ids.isEmpty())
    return;

  // Collect separators for the list dialog (same as send_to_separator).
  QStringList names;
  QList<QVariant> ids;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.is_separator) {
      names << m.name;
      ids << m.id;
    }
  }
  if (names.isEmpty())
    return;

  ui::ListDialog dlg(w_);
  dlg.setWindowTitle(QObject::tr("Select a separator..."));
  dlg.setChoices(names);
  dlg.setChoiceData(ids);
  if (dlg.exec() != QDialog::Accepted)
    return;
  const QString sep_id = dlg.getChoiceData().toString();
  if (sep_id.isEmpty())
    return;

  for (const auto &mod_id : mod_ids)
    move_to_separator(mod_id, sep_id);
}

void ModActions::send_to_highest_priority(const QString &id) {
  if (w_->mod_model_->is_conflict_order_reversed()) {
    // Isaac: lowest priority number = highest priority = top of list
    w_->mod_model_->move_mod(id, 0);
  } else {
    // Standard (MO2): highest priority number = highest priority = bottom of
    // list
    int ow_row = w_->mod_model_->overwrite_row();
    int target = ow_row >= 0 ? ow_row - 1 : w_->mod_model_->mods().size() - 1;
    if (target < 0)
      target = 0;
    w_->mod_model_->move_mod(id, target);
  }
}

void ModActions::send_to_lowest_priority(const QString &id) {
  if (w_->mod_model_->is_conflict_order_reversed()) {
    // Isaac: highest priority number = lowest priority = bottom of list
    // (below the pinned Overwrite/MERGED which sit at the top).
    w_->mod_model_->move_mod(id, w_->mod_model_->mods().size() - 1);
  } else {
    // Standard (MO2): lowest priority number = lowest priority = top of list
    w_->mod_model_->move_mod(id, 0);
  }
}

void ModActions::send_to_highest_in_separator(const QString &id) {
  const auto &mods = w_->mod_model_->mods();
  int mod_row      = w_->mod_model_->priority_of(id);
  if (mod_row < 0)
    return;

  QString sep_id = mods[mod_row].separator_id;
  if (sep_id.isEmpty())
    return;

  int sep_row = -1;
  for (int i = mod_row - 1; i >= 0; --i) {
    if (mods[i].is_separator && mods[i].id == sep_id) {
      sep_row = i;
      break;
    }
  }
  if (sep_row < 0)
    return;
  w_->mod_model_->move_mod(id, sep_row + 1);
}

void ModActions::send_to_lowest_in_separator(const QString &id) {
  const auto &mods = w_->mod_model_->mods();
  int mod_row      = w_->mod_model_->priority_of(id);
  if (mod_row < 0)
    return;

  QString sep_id = mods[mod_row].separator_id;
  if (sep_id.isEmpty())
    return;

  int ow_row = w_->mod_model_->overwrite_row();
  int target = w_->mod_model_->is_conflict_order_reversed()
                   ? mods.size()
                   : (ow_row >= 0 ? ow_row : mods.size());

  for (int i = mod_row + 1; i < mods.size(); ++i) {
    if (mods[i].is_separator) {
      target = i;
      break;
    }
  }
  w_->mod_model_->move_mod(id, target - 1);
}

void ModActions::send_to_first_conflict(const QString &id) {
  auto *model = w_->mod_model_;
  auto it     = model->conflict_pairs().constFind(id);
  if (it == model->conflict_pairs().constEnd())
    return;
  const int target = conflict_send_target(
      *it,
      [model](const QString &other) {
        return model->priority_of(other);
      },
      true);
  if (target >= 0)
    model->move_mod(id, target);
}

void ModActions::send_to_last_conflict(const QString &id) {
  auto *model = w_->mod_model_;
  auto it     = model->conflict_pairs().constFind(id);
  if (it == model->conflict_pairs().constEnd())
    return;
  const int target = conflict_send_target(
      *it,
      [model](const QString &other) {
        return model->priority_of(other);
      },
      false);
  if (target >= 0)
    model->move_mod(id, target);
}

void ModActions::priority_move_selected(int step) {
  w_->mod_model_->step_priorities(selected_mod_ids(), step);
}

void ModActions::toggle_selected_mods(bool enabled) {
  if (w_->loading_ || !w_->knowledge_ || !w_->active_profile_ ||
      w_->current_game_id_.empty() || w_->current_game_dir_.empty() ||
      w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "").empty())
    return;
  w_->mod_model_->set_mods_enabled(selected_mod_ids(), enabled, sync_mod_enable_batch_cb_);
}

void ModActions::toggle_all_mods(bool enabled) {
  if (w_->loading_ || !w_->knowledge_ || !w_->active_profile_ ||
      w_->current_game_id_.empty() || w_->current_game_dir_.empty() ||
      w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "").empty())
    return;
  // Snapshot filter matches before changing any checkboxes. Folding alone
  // hides a row in the view but does not exclude it from the operation.
  auto *model = w_->mod_model_;
  QStringList ids;
  for (int r = 0; r < model->rowCount(); ++r)
    if (model->is_row_filter_visible(r))
      ids.append(model->mods()[r].id);
  model->set_mods_enabled(ids, enabled, sync_mod_enable_batch_cb_);
}

void ModActions::reload_mod_list() {
  if (load_mods_from_game_cb_)
    load_mods_from_game_cb_();
}

void ModActions::toggle_root_override(const QStringList &ids, bool on) {
  for (const QString &id : ids) {
    const auto *entry_p = w_->mod_model_->find_mod(id);
    if (!entry_p)
      continue;
    const auto &entry = *entry_p;
    if (entry.is_separator || entry.is_overwrite || entry.is_merged ||
        entry.is_game_native)
      continue;
    if (entry.root_override == on)
      continue;

    auto mod_dir  = w_->mods_dir_path() / entry.id.toStdString();
    auto meta_ini = mod_dir / "meta.ini";
    std::error_code ec;
    engine::ModMeta meta;
    if (std::filesystem::is_regular_file(meta_ini, ec)) {
      meta = engine::ModMeta::load_file(meta_ini);
    }
    meta.set("General", "rootOverride", on ? "1" : "0");
    if (!meta.save_file(meta_ini)) {
      engine::Logger::instance().warn("toggle_root_override: failed to write " +
                                      meta_ini.string());
      continue;
    }
    w_->mod_model_->set_root_override(entry.id, on);
  }
  if (refresh_data_tab_cb_)
    refresh_data_tab_cb_();
}

// MO2 ModListViewActions::reinstallMod: hand the archive the mod was
// installed from back to the install pipeline, resolved in the instance
// downloads dir. The pipeline's overwrite query then offers MO2's
// Merge/Replace choice, exactly as MO2's installer does for a reinstall.
//
// Provenance is replayed from the mod's own meta, because InstallStage stamps
// from_default's [GameModManager] keys over the existing meta: passing an
// empty source_type would rewrite a Nexus mod as "manual". file_id and the
// version stay empty/0 so the recorded [Nexusmods] ids and newestVersion -
// the "update available" signal - survive the reinstall untouched.
void ModActions::reinstall_mod(const QString &mod_id) {
  const auto folder = mod_id.toStdString();

  std::string why;
  const auto archive = engine::ModMeta::install_archive(w_->mods_dir_path(), folder,
                                                        w_->downloads_dir_path(), &why);
  if (archive.empty()) {
    ui::report_error(QObject::tr("Failed"), w_,
                     QObject::tr("Cannot reinstall %1: %2")
                         .arg(mod_id, QString::fromStdString(why)));
    return;
  }

  if (w_->install_pending_ || w_->downloads_->restart_pending())
    return;
  auto *worker = w_->pipeline_worker();
  if (!worker) {
    ui::report_error(QObject::tr("Failed"), w_,
                     QObject::tr("Cannot reinstall %1: the install pipeline is "
                                 "not running.")
                         .arg(mod_id));
    return;
  }

  const auto meta  = engine::ModMeta::load(w_->mods_dir_path(), folder);
  auto source_type = meta.source_type();
  auto source_id   = meta.source_id();

  // One install at a time: the UI stays locked until install_complete /
  // install_canceled, the same contract the Downloads tab uses. OutputRequired
  // because the install's output is what completes it - MO2 overrides the
  // lock_gui setting for exactly this case.
  w_->install_pending_   = true;
  w_->reinstall_archive_ = QString::fromStdString(archive.string());
  w_->lock_ui(LockReason::OutputRequired);
  QMetaObject::invokeMethod(
      worker,
      [worker, archive, source_type, source_id, folder]() {
        worker->install_mod(folder, archive.string(), source_type, source_id,
                            0, folder);
      },
      Qt::QueuedConnection);
}

// MO2 ModListViewActions::restoreHiddenFiles (modlistviewactions.cpp:1053):
// MO2 caps the confirmation list at 20 names and always asks first - the
// single-mod case gets a different title and body from the multi case.
void ModActions::restore_hidden_files(const QStringList &mod_ids) {
  if (mod_ids.isEmpty())
    return;

  constexpr int kMaxListed = 20;
  if (mod_ids.size() == 1) {
    if (QMessageBox::question(w_, QObject::tr("Are you sure?"),
                              QObject::tr("About to restore all hidden files in:\n") +
                                  mod_ids.first(),
                              QMessageBox::Ok | QMessageBox::Cancel) != QMessageBox::Ok)
      return;
  } else {
    QStringList listed = mod_ids.mid(0, kMaxListed);
    if (mod_ids.size() > kMaxListed)
      listed << "...";
    if (QMessageBox::question(
            w_, QObject::tr("Confirm"),
            QObject::tr(
                "Restore all hidden files in the following mods?<br><ul>%1</ul>")
                .arg(QStringLiteral("<li>%1</li>").arg(listed.join("</li><li>"))),
            QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
      return;
  }

  namespace fs = std::filesystem;
  int restored    = 0;
  int failed      = 0;
  bool incomplete = false;
  for (const auto &mod_id : mod_ids) {
    const auto folder = w_->mods_dir_path() / mod_id.toStdString();
    // Finish traversal before changing any directory entries. Configured skip
    // suffixes affect the row flag but only the two hide markers are reversible.
    std::vector<fs::path> candidates;
    bool still_hidden = false;
    bool scan_error   = false;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end;
         it.increment(ec)) {
      const auto &path = it->path();
      if (!engine::is_hidden_file(path))
        continue;
      std::error_code file_ec;
      if (!it->is_regular_file(file_ec)) {
        if (file_ec)
          scan_error = true;
        continue;
      }
      const auto ext = path.extension();
      if (ext != engine::kGmmHiddenSuffix && ext != engine::kMo2HiddenSuffix) {
        still_hidden = true;
        continue;
      }
      candidates.push_back(path);
    }
    scan_error = scan_error || ec;
    incomplete = incomplete || scan_error;

    for (const auto &hidden : candidates) {
      auto visible = hidden;
      visible.replace_extension();
      // Claim the visible name only if it is still free, even on a
      // filesystem that cannot create hard links.
      if (!fs::is_regular_file(fs::symlink_status(hidden, ec)) ||
          engine::rename_no_replace(hidden, visible)) {
        ++failed;
        still_hidden = true;
        continue;
      }
      ++restored;
      still_hidden = still_hidden || engine::is_hidden_file(visible);
    }
    // An incomplete walk cannot prove that the last hidden file is gone.
    if (still_hidden || !scan_error)
      w_->mod_model_->set_hidden_files(mod_id, still_hidden);
    // Restores invalidate this mod's cached conflict file list, exactly
    // as a per-file hide does (ModListController::on_data_hide).
    w_->conflict_invalidate_pending_.insert(mod_id.toStdString());
  }
  if (refresh_data_tab_cb_)
    refresh_data_tab_cb_();
  QStringList summary{QObject::tr("Restored %n hidden file(s)", "", restored)};
  if (failed)
    summary << QObject::tr("%1 file(s) could not be restored").arg(failed);
  if (incomplete)
    summary << QObject::tr("Some mod folders could not be fully scanned");
  set_action_status(summary.join(QStringLiteral(". ")));
}

void ModActions::create_mod_backup(const QString &mod_id) {
  const auto folder = w_->mods_dir_path() / mod_id.toStdString();
  const auto marker = w_->knowledge_
                          ? engine::disable_mechanism_for(*w_->knowledge_, w_->current_game_id_)
                          : engine::kDefaultDisableMechanism;
  const auto result = engine::backup::create_mod_backup(folder, marker);
  if (!result.ok) {
    QMessageBox::warning(w_, QObject::tr("Failed"),
                         QObject::tr("Failed to create backup of \"%1\":\n%2")
                             .arg(mod_id, QString::fromStdString(result.error)));
    return;
  }
  // MO2 refreshes right after the copy (modlistviewactions.cpp:1048-1049): the
  // backup is a new folder in the mods dir, so it is a new mod row, and a mod
  // list that does not show it would be showing a mods dir that is not the one
  // on disk.
  reload_mod_list();
  set_action_status(
      QObject::tr("Backup of \"%1\" created: %2")
          .arg(mod_id, QString::fromStdString(result.path.filename().string())));
}

void ModActions::restore_mod_backup(const QString &mod_id) {
  const auto restored_name = engine::backup::restored_mod_name(mod_id.toStdString());
  if (restored_name.empty())
    return;
  const auto mods_dir = w_->mods_dir_path();
  restore_backup_folder(mods_dir, mods_dir / engine::path_from_utf8(mod_id.toStdString()),
                        QString::fromStdString(restored_name));
}

void ModActions::restore_install_backup(const QString &mod_id) {
  const auto mods_dir = w_->mods_dir_path();
  const auto backups = engine::backup::list_install_backups(mods_dir, mod_id.toStdString());
  const auto title = QObject::tr("Restore Install Backup");
  if (backups.empty()) {
    QMessageBox::information(w_, title,
                             QObject::tr("No readable install backups for \"%1\".").arg(mod_id));
    return;
  }
  const auto mod_dir = mods_dir / engine::path_from_utf8(mod_id.toStdString());
  const auto matches = engine::pin_directory(mod_dir);
  QStringList names;
  for (const auto &backup : backups)
    names << QString::fromStdString(engine::path_to_utf8(backup.path.filename()));
  bool ok = false;
  const auto choice = QInputDialog::getItem(
      w_, title, QObject::tr("Choose a backup of \"%1\".").arg(mod_id), names, 0, false, &ok);
  const auto index = names.indexOf(choice);
  if (!ok || index < 0)
    return;
  const auto &selected = backups[static_cast<std::size_t>(index)];
  if (w_->mods_dir_path() != mods_dir || !matches || !matches(mod_dir) ||
      !selected.still_current()) {
    QMessageBox::warning(w_, title, QObject::tr("The mod or backup changed. Please try again."));
    return;
  }
  restore_backup_folder(mods_dir, selected.path, mod_id);
}

void ModActions::restore_backup_folder(const std::filesystem::path &mods_dir,
                                       const std::filesystem::path &backup_dir,
                                       const QString &restored_name) {
  const auto backup_name = QString::fromStdString(engine::path_to_utf8(backup_dir.filename()));
  bool cancelled = false;
  const auto confirm = [&] {
    cancelled = QMessageBox::question(
                    w_, QObject::tr("Overwrite?"),
                    QObject::tr("Replace the existing mod \"%1\" with backup \"%2\"?")
                        .arg(restored_name, backup_name),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes;
    return !cancelled && w_->mods_dir_path() == mods_dir;
  };

  const auto marker = w_->knowledge_
                          ? engine::disable_mechanism_for(*w_->knowledge_, w_->current_game_id_)
                          : engine::kDefaultDisableMechanism;
  const auto result = engine::backup::restore_mod_backup(
      mods_dir, backup_dir, restored_name.toStdString(), marker, confirm);
  if (cancelled)
    return;
  if (!result.ok) {
    QMessageBox::warning(w_, QObject::tr("Failed"),
                         QObject::tr("Failed to restore \"%1\":\n%2")
                             .arg(backup_name, QString::fromStdString(result.error)));
    return;
  }
  if (!result.error.empty())
    QMessageBox::warning(w_, QObject::tr("Backup cleanup"),
                         QString::fromStdString(result.error));
  reload_mod_list();
  if (refresh_data_tab_cb_)
    refresh_data_tab_cb_();
  set_action_status(QObject::tr("Restored \"%1\" from \"%2\"")
                        .arg(restored_name, backup_name));
}

QString ModActions::create_separator_named(const QString &name, const QString &color) {
  // Separators are instance-owned (folder under the instance mods dir);
  // no game dir required (Workspace-tnj).
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return {};

  auto mods_subpath = w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "");
  auto separator_suffix =
      w_->knowledge_->get(w_->current_game_id_, "separator_suffix", "_separator");
  if (mods_subpath.empty())
    return {};

  // CSV names bypass the interactive sanitizer. Reject unsafe components
  // without rewriting display names, and check the configured suffix too.
  static const QRegularExpression invalid(R"([/\\:*?"<>|\x00-\x1f\x7f])");
  const QString id = name + QString::fromStdString(separator_suffix);
  if (name.trimmed().isEmpty() || name == "." || name == ".." ||
      id.contains(invalid) || id.endsWith('.') || id.endsWith(' '))
    return {};

  for (const auto &mod : w_->mod_model_->mods()) {
    if (mod.id.compare(id, Qt::CaseInsensitive) == 0 ||
        (mod.is_separator && mod.name.compare(name, Qt::CaseInsensitive) == 0))
      return {};
  }

  const auto mods_dir = w_->mods_dir_path();
  std::error_code ec;
  std::filesystem::create_directories(mods_dir, ec);
  if (ec)
    return {};

  // Include unindexed entries even on case-sensitive filesystems.
  for (std::filesystem::directory_iterator it(mods_dir, ec), end; it != end;
       it.increment(ec)) {
    const auto entry = QString::fromStdString(it->path().filename().string());
    if (entry.compare(id, Qt::CaseInsensitive) == 0)
      return {};
  }
  const auto sep_dir = mods_dir / id.toStdString();
  if (ec || !std::filesystem::create_directory(sep_dir, ec))
    return {};

  // MO2 writes separator metadata into the mod folder's meta.ini; the only
  // persistent field GMM uses is the color. The display name derives from
  // the folder name minus the separator suffix (ModList::getDisplayName),
  // so no explicit name key is needed.
  if (!color.isEmpty()) {
    if (!write_separator_color_file(sep_dir, color)) {
      std::filesystem::remove(sep_dir, ec);
      return {};
    }
  }

  // Add to model
  w_->mod_model_->add_separator(id, name, color);
  engine::Logger::instance().debug("Separator created: " + name.toStdString());
  return id;
}

void ModActions::create_separator() {
  // Instance-owned (Workspace-tnj) - see create_separator_named.
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return;

  // MO2 createSeparator (modlistviewactions.cpp:152-204): a name-only prompt
  // filtered through fixDirectoryName; the previously used separator color is
  // inherited automatically - there is no color picker in w_ step.
  QString name;
  while (true) {
    bool ok = false;
    name    = QInputDialog::getText(
        w_, QObject::tr("Create Separator..."),
        QObject::tr("This will create a new separator.\nPlease enter a name:"),
        QLineEdit::Normal, name, &ok);
    if (!ok)
      return;
    name = QString::fromStdString(engine::sanitize_directory_name(name.toStdString()));
    if (!name.isEmpty())
      break;
  }

  // Check for duplicate names
  if (w_->mod_model_->existing_separator_names().contains(name)) {
    QMessageBox::warning(w_, QObject::tr("Create Separator..."),
                         QObject::tr("A separator with w_ name already exists."));
    return;
  }

  auto previous       = Settings::instance().previous_separator_color();
  const QString color = previous ? previous->name(QColor::HexArgb) : QString();
  if (create_separator_named(name, color).isEmpty()) {
    QMessageBox::warning(w_, QObject::tr("Create Separator..."),
                         QObject::tr("Failed to create separator directory."));
  }
}

void ModActions::create_empty_mod() {
  // Instance-owned: the empty mod folder is written into the instance mods
  // dir; no game dir required (Workspace-tnj).
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return;

  bool ok;
  auto name = QInputDialog::getText(w_, QObject::tr("Create Empty Mod"),
                                    QObject::tr("Mod name:"), QLineEdit::Normal,
                                    QString(), &ok);
  if (!ok)
    return;

  QString error;
  if (create_mod(name, &error).isEmpty()) {
    QMessageBox::warning(w_, QObject::tr("Create Empty Mod"), error);
    return;
  }
  if (load_mods_from_game_cb_)
    load_mods_from_game_cb_();
}

QString ModActions::create_mod(const QString &name, QString *error) {
  const auto fail = [error](const QString &message) {
    *error = message;
    return QString();
  };
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return fail(QObject::tr("No game is selected."));

  const QString trimmed = name.trimmed();
  QString folder = trimmed;
  folder.replace(QRegularExpression(R"([/\\:*?"<>|])"), "_");
  static const QRegularExpression reserved(
      R"(^(con|prn|aux|nul|com[1-9]|lpt[1-9])(?:\.|$))",
      QRegularExpression::CaseInsensitiveOption);
  if (folder.isEmpty() || folder.endsWith('.') || reserved.match(folder).hasMatch() ||
      folder.contains(QRegularExpression(R"([\x00-\x1f\x7f])"))) {
    return fail(QObject::tr("Enter a non-reserved folder name without control "
                                     "characters or a trailing dot."));
  }

  for (const auto &m : w_->mod_model_->mods()) {
    if (!m.is_separator && !m.is_overwrite && !m.is_merged &&
        (m.name.compare(trimmed, Qt::CaseInsensitive) == 0 ||
         m.id.compare(trimmed, Qt::CaseInsensitive) == 0 ||
         m.id.compare(folder, Qt::CaseInsensitive) == 0)) {
      return fail(QObject::tr("A mod with this name already exists."));
    }
  }

  auto mods_dir = w_->mods_dir_path();
  std::error_code ec;
  std::filesystem::create_directories(mods_dir, ec);
  if (ec) {
    return fail(QObject::tr("Failed to create mods directory."));
  }

  const auto encoded = QFile(folder).filesystemFileName();
  const auto limit = engine::filename_limit(mods_dir);
  if (limit > 0 && encoded.native().size() > limit) {
    return fail(QObject::tr("The folder name is too long for this drive. "
                                     "Choose a shorter name."));
  }

  const auto mod_dir = mods_dir / encoded;
  if (!std::filesystem::create_directory(mod_dir, ec)) {
    return fail(
        ec ? QObject::tr("Cannot create folder %1 (%2).")
                 .arg(folder, QString::fromStdString(ec.message()))
           : QObject::tr("A folder named %1 already exists in the mods directory.")
                 .arg(folder));
  }

  // Write the game's metadata file into the mod folder so ModScanner picks
  // the mod up. MO2-style games get a meta.ini (same keys MO2 and
  // InstallStage write); XML games (Isaac) get their metadata.xml.
  // Empty mod: no Nexus provenance, so the meta.ini modid slot must be
  // empty (writes "0", the MO2 "no Nexus id" sentinel). Without this
  // the user's mod would inherit a fake Nexus attribution just because
  // it has a folder (Workspace-rvld).
  auto metadata_file =
      w_->knowledge_->get(w_->current_game_id_, "metadata_file", "meta.ini");
  if (!engine::ModMeta::write_game_metadata(mod_dir, metadata_file,
                                            trimmed.toStdString(), "1.0", "")) {
    // Only remove an empty directory we created. Never delete partial or
    // concurrently added files on a failed write.
    const bool removed = QDir().rmdir(QFile(mod_dir).fileName());
    QString message = QObject::tr("Could not write metadata for %1. Check disk space "
                                  "and folder permissions.").arg(folder);
    if (!removed)
      message += QObject::tr("\nInspect the remaining folder before retrying: %1")
                     .arg(QString::fromStdString(mod_dir.string()));
    return fail(message);
  }

  engine::Logger::instance().debug("Empty mod created: " + folder.toStdString());
  w_->mod_model_->add_mod(folder, trimmed, QStringLiteral("1.0"));
  return folder;
}

void ModActions::create_separator_at_row(int row) {
  // Instance-owned (Workspace-tnj) - see create_separator_named.
  if (!w_->knowledge_ || w_->current_game_id_.empty())
    return;

  // Same MO2 flow as create_separator(): name-only prompt, previous color.
  QString name;
  while (true) {
    bool ok = false;
    name    = QInputDialog::getText(
        w_, QObject::tr("Create Separator..."),
        QObject::tr("This will create a new separator.\nPlease enter a name:"),
        QLineEdit::Normal, name, &ok);
    if (!ok)
      return;
    name = QString::fromStdString(engine::sanitize_directory_name(name.toStdString()));
    if (!name.isEmpty())
      break;
  }

  // Check for duplicate names
  if (w_->mod_model_->existing_separator_names().contains(name)) {
    QMessageBox::warning(w_, QObject::tr("Create Separator..."),
                         QObject::tr("A separator with w_ name already exists."));
    return;
  }

  auto previous       = Settings::instance().previous_separator_color();
  const QString color = previous ? previous->name(QColor::HexArgb) : QString();
  auto id             = create_separator_named(name, color);
  if (id.isEmpty()) {
    QMessageBox::warning(w_, QObject::tr("Create Separator..."),
                         QObject::tr("Failed to create separator directory."));
    return;
  }

  // Move the new separator to the target row (below the clicked row)
  int insert_row = row + 1;
  w_->mod_model_->move_mod(id, insert_row);
  engine::Logger::instance().debug("Separator created at row " +
                                   std::to_string(insert_row) + ": " +
                                   name.toStdString());
}

void ModActions::rename_mod_inline(int row) {
  if (row < 0 || row >= w_->mod_model_->mods().size())
    return;
  const auto &mod = w_->mod_model_->mods()[row];
  if (mod.is_overwrite || mod.is_merged || mod.is_game_native)
    return;
  QModelIndex src_idx  = w_->mod_model_->index(row, ModList::Name);
  QModelIndex view_idx = src_idx;
  if (w_->sort_proxy_)
    view_idx = w_->sort_proxy_->mapFromSource(src_idx);
  w_->mod_view_->edit(view_idx);
}

void ModActions::apply_rename(int row, const QString &name) {
  const auto revert = [this, row]() {
    emit w_->mod_model_->dataChanged(w_->mod_model_->index(row, ModList::Name),
                                     w_->mod_model_->index(row, ModList::Version));
  };

  if (row < 0 || row >= w_->mod_model_->mods().size())
    return;
  const auto entry = w_->mod_model_->mods()[row];
  if (entry.is_overwrite || entry.is_merged || entry.is_game_native) {
    revert();
    return;
  }

  if (name == entry.name) {
    revert();
    return;
  }  // unchanged

  namespace fs = std::filesystem;
  const auto mods_dir = w_->mods_dir_path();
  std::error_code ec;
  if (w_->current_instance_root_.empty() || mods_dir.empty() ||
      !fs::is_directory(mods_dir, ec) || !w_->knowledge_ || w_->current_game_id_.empty()) {
    QMessageBox::warning(w_, QObject::tr("Rename"),
                         QObject::tr("The instance mods directory is unavailable."));
    revert();
    return;
  }
  if (!entry.is_separator && (w_->running_process_pid_ > 0 || w_->launch_prep_pending_)) {
    QMessageBox::warning(w_, QObject::tr("Rename"),
                         QObject::tr("Cannot rename a mod while the game is starting or running."));
    revert();
    return;
  }
  auto separator_suffix =
      w_->knowledge_->get(w_->current_game_id_, "separator_suffix", "_separator");

  // Internal name = folder name on disk (MO2 makeInternalName): separators
  // get the suffix appended, everything else is the raw name.
  auto clean = engine::sanitize_directory_name(name.toStdString());
  if (clean.empty()) {
    QMessageBox::warning(w_, QObject::tr("Rename"), QObject::tr("Invalid name."));
    revert();
    return;
  }
  const QString display_name = QString::fromStdString(clean);
  std::string internal       = clean;
  if (entry.is_separator)
    internal += separator_suffix;
  const QString new_id = QString::fromStdString(internal);

  if (new_id == entry.id) {
    revert();
    return;
  }  // sanitized back to the same folder

  // Duplicate check (case-insensitive, excluding self) - MO2 renameMod.
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.id == entry.id)
      continue;
    if (m.id.compare(new_id, Qt::CaseInsensitive) == 0) {
      QMessageBox::warning(w_, QObject::tr("Rename"),
                           QObject::tr("Name is already in use by another mod."));
      revert();
      return;
    }
  }

  const bool separator = entry.is_separator;
  const auto old_id = entry.id.toStdString();
  const auto old_path = mods_dir / old_id;
  const auto new_path = mods_dir / internal;
  const auto valid_leaf = [](const fs::path &leaf) {
    return !leaf.empty() && !leaf.has_root_path() && !leaf.has_parent_path() &&
           leaf != "." && leaf != "..";
  };
  if (!valid_leaf(old_id) || !valid_leaf(internal) ||
      !fs::is_directory(fs::symlink_status(old_path, ec))) {
    QMessageBox::warning(w_, QObject::tr("Rename"),
                         QObject::tr("The source mod folder is unavailable or invalid."));
    revert();
    return;
  }

  using engine::profile::ModRename;
  using engine::profile::folded_mod_id;
  ModRename rename{old_id, internal, {}};
  const auto old_key = folded_mod_id(old_id);
  const auto new_key = folded_mod_id(internal);
  bool conflict = false;
  const auto inspect_id = [&](const std::string &id) {
    if (id == old_id)
      return;
    const auto key = folded_mod_id(id);
    if (key == new_key)
      conflict = true;
    if (key == old_key)
      rename.peers.push_back(id);
  };
  for (const auto &mod : w_->mod_model_->mods())
    inspect_id(mod.id.toStdString());
  // A filtered or stale model may not include every sibling on disk.
  bool exact_source = false;
  for (fs::directory_iterator it(mods_dir, ec), end; !ec && it != end; it.increment(ec)) {
    const auto id = it->path().filename().string();
    exact_source |= id == old_id;
    inspect_id(id);
  }
  auto executables = w_->right_panel_->exec_controls()->executable_entries();
  bool reroute = false;
  if (!separator) {
    for (auto &exe : executables) {
      const auto match = rename.match(exe.output_mod.toStdString());
      if (match == ModRename::Match::Conflict)
        conflict = true;
      if (match == ModRename::Match::Source) {
        exe.output_mod = new_id;
        reroute = true;
      }
    }
  }
  for (const auto &toggle : w_->deferred_disable_queue_)
    conflict |= rename.match(toggle.mod_id) == ModRename::Match::Conflict;
  for (const auto &toggle : w_->pending_changes_)
    conflict |= rename.match(toggle.mod_id.toStdString()) == ModRename::Match::Conflict;
  if (ec || !exact_source || conflict ||
      (w_->active_profile_ && !w_->active_profile_->can_rename_mod(rename))) {
    QMessageBox::warning(w_, QObject::tr("Rename"),
                         QObject::tr("Cannot uniquely identify the mod or its references."));
    revert();
    return;
  }

  // A case-insensitive lookup may resolve to the source directory itself.
  // Never follow a destination symlink, including a dangling one.
  const auto target = fs::symlink_status(new_path, ec);
  const bool alias = fs::is_directory(target) &&
                     entry.id.compare(new_id, Qt::CaseInsensitive) == 0 &&
                     fs::equivalent(old_path, new_path, ec);
  if (!alias && target.type() != fs::file_type::not_found) {
    QMessageBox::warning(w_, QObject::tr("Rename"),
                         QObject::tr("The destination %1 is in use or inaccessible.")
                             .arg(new_id));
    revert();
    return;
  }

  const auto profiles_dir = w_->profiles_dir_path();
  auto plan = engine::profile::prepare_mod_rename(profiles_dir, rename);
  const auto report_failure = [&](const std::vector<std::string> &failed) {
    QStringList names;
    for (const auto &name : failed)
      names << QString::fromStdString(name);
    QMessageBox::warning(w_, QObject::tr("Rename"),
                         QObject::tr("Cannot safely update these profiles or settings. "
                                     "Check access and conflicting names.\n%1")
                             .arg(names.join(", ")));
    revert();
  };
  if (!plan.failed.empty()) {
    report_failure(plan.failed);
    return;
  }
  const auto settings = w_->current_instance_root_ / "instance.toml";
  engine::profile::ModRenamePlan outputs;
  if (!separator && !w_->launch_->prepare_output_rename(rename, outputs)) {
    report_failure({settings.string()});
    return;
  }
  if (w_->active_profile_ &&
      !engine::profile::ProfileManager::flush_for_copy(w_->active_profile_->directory())) {
    QMessageBox::warning(w_, QObject::tr("Rename"),
                         QObject::tr("Cannot save pending changes to the active profile."));
    revert();
    return;
  }

  // A pending toggle may have replaced the active file since preflight.
  if (w_->active_profile_) {
    plan = engine::profile::prepare_mod_rename(profiles_dir, rename);
    if (!plan.failed.empty()) {
      report_failure(plan.failed);
      return;
    }
  }
  if (!separator) {
    w_->queue_->prepare_toggle_rename(entry, rename, plan);
    if (!plan.failed.empty()) {
      report_failure(plan.failed);
      return;
    }
  }
  const bool settings_changed = !outputs.edits.empty();
  for (auto &edit : outputs.edits)
    plan.edits.push_back(std::move(edit));

  const auto move_folder = [](const fs::path &from, const fs::path &to) {
    return !engine::rename_no_replace(from, to);
  };
  auto source = old_path;
  if (alias) {
    source = mods_dir / (".gmm-rename-" +
                         QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
    if (!move_folder(old_path, source)) {
      QMessageBox::warning(w_, QObject::tr("Rename"),
                           QObject::tr("Failed to move the mod to a temporary folder."));
      revert();
      return;
    }
  }
  if (!move_folder(source, new_path)) {
    if (alias && !move_folder(source, old_path)) {
      QMessageBox::critical(w_, QObject::tr("Rename"),
                            QObject::tr("Rename and rollback failed. Recover the mod from %1.")
                                .arg(QString::fromStdString(source.string())));
    } else {
      QMessageBox::warning(w_, QObject::tr("Rename"),
                           QObject::tr("Failed to rename mod folder."));
    }
    revert();
    return;
  }

  const auto outcome = plan.apply();
  if (settings_changed)
    engine::invalidate_instance_toml_cache(settings);
  if (!outcome.failed.empty()) {
    auto recovery = outcome.rollback_failed;
    auto location = new_path;
    if (alias && move_folder(new_path, source))
      location = source;
    if ((alias && location == new_path) || !move_folder(location, old_path))
      recovery.push_back(location.string());
    if (!recovery.empty()) {
      QStringList paths;
      for (const auto &path : recovery)
        paths << QString::fromStdString(path);
      QMessageBox::critical(w_, QObject::tr("Rename"),
                            QObject::tr("Rollback was incomplete. Check these paths "
                                        "before launching:\n%1").arg(paths.join("\n")));
    }
    report_failure(outcome.failed);
    return;
  }

  if (w_->active_profile_)
    w_->active_profile_->rename_cached_mod(rename);
  if (settings_changed)
    w_->launch_->load_executables();
  if (reroute)
    w_->launch_->publish_exec_entries(executables);
  for (auto &toggle : w_->pending_changes_) {
    if (rename.match(toggle.mod_id.toStdString()) == ModRename::Match::Source) {
      toggle.mod_id = new_id;
      if (toggle.content_dir.toStdString() == old_path.string())
        toggle.content_dir = QString::fromStdString(new_path.string());
    }
  }
  for (auto &toggle : w_->deferred_disable_queue_) {
    if (rename.match(toggle.mod_id) == ModRename::Match::Source) {
      toggle.mod_id = internal;
      if (toggle.content_dir == old_path.string())
        toggle.content_dir = new_path.string();
    }
  }
  if (entry.content_dir.toStdString() == old_path.string())
    w_->mod_model_->set_content_dir(entry.id, QString::fromStdString(new_path.string()));

  if (fs::exists(new_path / "meta.ini", ec)) {
    auto meta = engine::ModMeta::load(mods_dir, internal);
    meta.set("GameModManager", "folder", internal);
    if (!meta.save(mods_dir, internal))
      engine::Logger::instance().error("Failed to update renamed mod metadata: " + internal);
  }

  w_->mod_model_->rename_mod_in_place(row, new_id, display_name);
  // A unique folded spelling in a journal may now match the row exactly.
  if (!separator && w_->active_profile_ && w_->queue_->has_unresolved_toggles())
    w_->queue_->restore_toggles();
  engine::Logger::instance().debug("Renamed mod: " + old_id + " -> " + internal +
                                   " in " + std::to_string(outcome.rewritten) + " profiles");

  if (!separator) {
    const auto config = engine::deploy_config_for(w_->current_instance_root_,
                                                  w_->current_game_dir_, *w_->knowledge_,
                                                  w_->current_game_id_);
    if (!engine::retarget_deployed_mod(config, old_path, new_path)) {
      QMessageBox::warning(
          w_, QObject::tr("Rename"),
          QObject::tr("The mod was renamed, but deployment needs reconciliation. "
                      "Check deployed files and use Force re-deploy links before playing."));
    }
  }
}

void ModActions::delete_separator(int row) {
  if (row < 0 || row >= w_->mod_model_->mods().size())
    return;
  const auto &mod = w_->mod_model_->mods()[row];
  if (!mod.is_separator)
    return;

  auto reply = QMessageBox::question(
      w_, QObject::tr("Delete Separator"),
      QObject::tr("Move separator \"%1\" to the trash bin?\n\nIt can be "
                  "restored from the system trash.")
          .arg(mod.name),
      QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
  if (reply != QMessageBox::Yes)
    return;

  // Separators are pure UI/model constructs (+ an optional folder in the
  // instance mods dir); the store removes both. Children are detached by the
  // model and their metas rewritten by sync_mod_ui_state() via mod_list_changed.
  const auto result = store_->remove({mod.id});
  if (!result.all_ok())
    QMessageBox::warning(w_, QObject::tr("Delete Separator"), result.failed.first().reason);
}

void ModActions::select_color_for_selected() {
  const QStringList ids = selected_mod_ids();
  if (ids.isEmpty())
    return;

  const auto *ref = w_->mod_model_->find_mod(ids.first());
  if (!ref)
    return;
  QColor current;
  if (ref->is_separator && !ref->separator_color.isEmpty())
    current = QColor(ref->separator_color);

  // MO2 setColor (modlistviewactions.cpp:1195-1224): standalone color dialog
  // with alpha; prefills the current color or the remembered previous one.
  QColorDialog dialog(w_);
  dialog.setOption(QColorDialog::ShowAlphaChannel);
  if (current.isValid()) {
    dialog.setCurrentColor(current);
  } else if (auto prev = Settings::instance().previous_separator_color()) {
    dialog.setCurrentColor(*prev);
  }
  if (dialog.exec() != QDialog::Accepted)
    return;

  const auto color = dialog.currentColor();
  if (!color.isValid())
    return;

  const QString hex = color.name(QColor::HexArgb);
  QStringList failed;
  bool saved = false;
  for (const QString &id : ids) {
    const auto *mod = w_->mod_model_->find_mod(id);
    if (!mod || !mod->is_separator)
      continue;
    if (!write_separator_color_file(w_->mods_dir_path() / id.toStdString(), hex)) {
      failed << id;
      continue;
    }
    w_->mod_model_->set_mod_color(id, color);
    saved = true;
  }
  if (!failed.isEmpty()) {
    QMessageBox::warning(w_, QObject::tr("Select Color"),
                         QObject::tr("Could not save the color for:\n\n%1")
                             .arg(failed.join("\n")));
  } else if (saved) {
    Settings::instance().set_previous_separator_color(color);
  }
}

void ModActions::reset_color_for_selected() {
  const QStringList ids = selected_mod_ids();
  if (ids.isEmpty())
    return;

  QStringList failed;
  for (const QString &id : ids) {
    const auto *mod = w_->mod_model_->find_mod(id);
    if (!mod || !mod->is_separator)
      continue;
    if (!write_separator_color_file(w_->mods_dir_path() / id.toStdString(), QString())) {
      failed.append(id);
      continue;
    }
    w_->mod_model_->clear_mod_color(id);
  }
  if (!failed.isEmpty())
    QMessageBox::warning(w_, QObject::tr("Reset Color"),
                         QObject::tr("Could not reset the color for these separators. "
                                     "Check their meta.ini files and permissions:\n%1")
                             .arg(failed.join('\n')));
}

// ---------------------------------------------------------------------------
// Mirror/backup for external mods (Workspace-0pi5)
// ---------------------------------------------------------------------------

namespace {

  // Compare the actual snapshot, including empty directories. Only the
  // top-level meta.ini is manager bookkeeping. A directory has no digest.
  using MirrorTree = std::map<std::filesystem::path,
                              std::pair<QByteArray, std::filesystem::perms>>;

  bool plain_directory(const std::filesystem::path &path) {
    std::error_code ec;
    return std::filesystem::is_directory(std::filesystem::symlink_status(path, ec)) &&
           !ec && !QFileInfo(path).isJunction();
  }

  std::optional<MirrorTree> mirror_tree(const std::filesystem::path &root) {
    namespace fs = std::filesystem;
    MirrorTree tree;
    std::error_code ec;
    if (!plain_directory(root))
      return std::nullopt;
    tree[fs::path{}] = {{}, fs::status(root, ec).permissions()};
    if (ec)
      return std::nullopt;
    fs::recursive_directory_iterator it(root, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
      const auto relative = it->path().lexically_relative(root);
      const auto status = it->symlink_status(ec);
      if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status)))
        return std::nullopt;
      if (fs::is_directory(status)) {
        if (QFileInfo(it->path()).isJunction())
          return std::nullopt;
        tree[relative] = {{}, status.permissions()};
        continue;
      }
      if (relative == "meta.ini")
        continue;

      QFile file(it->path());
      QCryptographicHash hash(QCryptographicHash::Sha256);
      if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file) ||
          file.error() != QFileDevice::NoError)
        return std::nullopt;
      tree[relative] = {hash.result(), status.permissions()};
    }
    if (ec)
      return std::nullopt;
    return tree;
  }

  // Treat dangling links as occupied too. Never use an existing directory
  // as the target of a rename, even when it is empty.
  bool move_mirror(const std::filesystem::path &from,
                   const std::filesystem::path &to) {
    const auto ec = engine::rename_no_replace(from, to);
    if (!ec)
      return true;
    engine::Logger::instance().warn("mirror_mod: cannot move " + from.string() +
                                    " to " + to.string() + ": " +
                                    ec.message());
    return false;
  }

  bool read_mirror_meta(const std::filesystem::path &path, QByteArray &data) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (status.type() == fs::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory)) {
      data.clear();
      return true;
    }
    if (ec || !fs::is_regular_file(status))
      return false;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
      return false;
    data = file.readAll();
    return file.error() == QFileDevice::NoError && data.size() == file.size();
  }

}  // namespace

// Resolve the live external source folder for a mod row: content_dir when it
// is still a directory, else the game's external mods dir. Empty when
// neither exists (not an external mod, or its source is gone).
std::filesystem::path ModActions::mirror_source_for(const ModEntry &entry) {
  std::error_code ec;
  if (!entry.content_dir.isEmpty()) {
    std::filesystem::path c(entry.content_dir.toStdString());
    if (std::filesystem::is_directory(c, ec))
      return c;
  }
  auto game_mods = w_->current_game_mods_dir();
  if (!game_mods.empty()) {
    auto p = game_mods / entry.id.toStdString();
    if (std::filesystem::is_directory(p, ec))
      return p;
  }
  return {};
}

void ModActions::set_action_status(const QString &text) {
  if (w_->status_bar_)
    w_->status_bar_->set_status(text);
}

namespace {

enum class MirrorResult { Mirrored, AlreadyMirrored, Removed, Absent, Failed };

struct MirrorOutcome {
  MirrorResult result = MirrorResult::Failed;
  QString source;
  QString recovery;
};

// A missing sidecar and an existing empty file are distinct snapshots.
struct ExternalRecord {
  std::filesystem::path target;
  std::optional<QByteArray> bytes;

  bool operator==(const ExternalRecord &) const = default;
};

std::optional<ExternalRecord> external_record(const std::filesystem::path &instance,
                                               const std::string &name) {
  const auto files = engine::ManagerMetadata::external(instance, name, {});
  if (files.target.empty() || QFileInfo(files.target.parent_path()).isJunction())
    return std::nullopt;
  ExternalRecord record{files.target, std::nullopt};
  if (!files.source.empty() && !read_mirror_meta(files.source, record.bytes.emplace()))
    return std::nullopt;
  return record;
}

// Keep tracking in the instance backup. Only use the live external folder
// resolved from the row or game, never a path supplied by backup metadata.
MirrorResult mirror_single(const ModEntry &entry, const std::filesystem::path &mods_dir,
                           const std::filesystem::path &instance,
                           const std::filesystem::path &game_mods, MirrorOutcome &out) {
  const auto &mod_id = entry.id;
  std::filesystem::path source(entry.content_dir.toStdString());
  if (source.empty() || !plain_directory(source)) {
    source.clear();
    if (!game_mods.empty() && plain_directory(game_mods / mod_id.toStdString()))
      source = game_mods / mod_id.toStdString();
  }
  if (source.empty()) {
    engine::Logger::instance().warn("mirror_mod: no live source for '" +
                                    mod_id.toStdString() + "'");
    return MirrorResult::Failed;
  }

  namespace fs = std::filesystem;
  const auto fail = [&](const std::string &reason) {
    engine::Logger::instance().warn("mirror_mod: " + mod_id.toStdString() +
                                    ": " + reason);
    return MirrorResult::Failed;
  };
  const fs::path name(entry.id.toStdString());

  std::error_code ec;
  const auto live = fs::canonical(source, ec);
  if (ec)
    return fail(ec.message());
  const auto absolute = fs::absolute(mods_dir, ec);
  if (ec)
    return fail(ec.message());
  const auto root = fs::weakly_canonical(absolute, ec);
  if (ec)
    return fail(ec.message());
  const auto backup = root / name;
  const auto relative = backup.lexically_relative(live);
  const auto reverse = live.lexically_relative(backup);
  if ((!relative.empty() && *relative.begin() != "..") ||
      (!reverse.empty() && *reverse.begin() != ".."))
    return fail("source and backup overlap");

  const auto content = mirror_tree(live);
  if (!content)
    return fail("cannot verify source content");
  std::optional<MirrorTree> snapshot;
  const auto source_str = source.string();
  out.source = QString::fromStdString(source_str);
  QByteArray original;
  engine::ModMeta meta;
  if (!read_mirror_meta(source / "meta.ini", original))
    return fail("cannot read source metadata");

  fs::create_directories(root, ec);
  if (ec)
    return fail(ec.message());
  const auto status = fs::symlink_status(backup, ec);
  if (ec && ec != std::errc::no_such_file_or_directory)
    return fail(ec.message());
  const bool replacing = status.type() != fs::file_type::not_found;
  std::optional<ExternalRecord> external;
  QByteArray previous_data;
  fs::path previous_source;
  if (replacing) {
    // The instance owns the entire root metadata file after creation.
    // Parse it into the object we will stamp, including custom sections.
    if (!plain_directory(backup) || fs::equivalent(backup, live, ec) || ec ||
        !read_mirror_meta(backup / "meta.ini", previous_data) ||
        !meta.parse(previous_data.toStdString()) || !meta.is_mirrored())
      return fail("destination is not a verified mirror");
    previous_source = meta.mirror_source_path();
    if (!fs::equivalent(previous_source, live, ec) || ec)
      return fail("destination is not a verified mirror of this source");
    snapshot = mirror_tree(backup);
    if (!snapshot)
      return fail("cannot verify backup content");
    if (*content == *snapshot)
      return MirrorResult::AlreadyMirrored;
  } else if (entry.is_mirrored) {
    return fail("cannot refresh without the previous mirror metadata");
  } else {
    external = external_record(instance, name.string());
    if (!external || !meta.parse((external->bytes ? *external->bytes : original).toStdString()))
      return fail("cannot read external mod metadata");
  }

  QTemporaryDir work(QFile(root / ".mirror-XXXXXX").fileName());
  if (!work.isValid())
    return fail(work.errorString().toStdString());
  // A case alias or mount can defeat the lexical overlap check. Never
  // recursively copy a source containing our staging directory.
  for (auto parent = root;; parent = parent.parent_path()) {
    if (fs::equivalent(parent, live, ec) || ec)
      return fail("cannot verify separation of source and staging directory");
    if (parent == parent.parent_path())
      break;
  }
  const auto dir = QFile(work.path()).filesystemFileName();
  const auto staged = dir / "new";
  const auto old = dir / "previous";
  // Copy only the verified entries. Never recursively expand a link that
  // appeared after the scan. The root meta.ini is written separately.
  for (const auto &[path, item] : *content) {
    const auto from = path.empty() ? live : live / path;
    const auto to = path.empty() ? staged : staged / path;
    if (item.first.isEmpty()) {
      if (!plain_directory(from) || !fs::create_directory(to, ec))
        return fail("cannot stage directory");
    } else if (!fs::is_regular_file(fs::symlink_status(from, ec)) || ec ||
               !fs::copy_file(from, to, ec)) {
      return fail("cannot stage file");
    }
  }
  meta.set_mirror(source_str, 0);
  const auto stamped = QByteArray::fromStdString(meta.serialize());
  QByteArray current;
  if (fs::symlink_status(staged / "meta.ini", ec).type() != fs::file_type::not_found ||
      (ec && ec != std::errc::no_such_file_or_directory) ||
      !meta.save_file(staged / "meta.ini"))
    return fail("cannot stamp staged metadata");

  ec.clear();
  // Directory creation can be affected by umask. Restore ordinary modes
  // from leaves to root, then verify them along with the copied content.
  for (auto it = content->rbegin(); it != content->rend(); ++it) {
    const auto target = staged / it->first;
    const auto status = fs::symlink_status(target, ec);
    if (ec || (!fs::is_regular_file(status) && !plain_directory(target)))
      return fail("unexpected staged entry");
    const auto mode = it->second.second;
    if (status.permissions() != mode) {
      if ((mode & ~fs::perms::all) != fs::perms::none)
        return fail("cannot restore special permissions");
      fs::permissions(target, mode, fs::perm_options::replace, ec);
      if (ec)
        return fail(ec.message());
    }
  }
  if (mirror_tree(staged) != content || mirror_tree(live) != content ||
      !read_mirror_meta(staged / "meta.ini", current) || current != stamped ||
      !read_mirror_meta(source / "meta.ini", current) || current != original)
    return fail("snapshot verification failed");

  const auto source_unchanged = [&]() {
    return plain_directory(source) && fs::canonical(source, ec) == live && !ec &&
           (replacing ? fs::equivalent(previous_source, live, ec) && !ec
                      : external_record(instance, name.string()) == external);
  };
  if (!source_unchanged() ||
      (replacing && (!plain_directory(backup) ||
                     !read_mirror_meta(backup / "meta.ini", current) ||
                     current != previous_data)))
    return fail("source or mirror metadata changed during copy");

  if (replacing && !move_mirror(backup, old))
    return MirrorResult::Failed;
  // From here on automatic cleanup could destroy the only good snapshot.
  work.setAutoRemove(false);
  const auto rollback = [&]() {
    if (replacing && !move_mirror(old, backup)) {
      out.recovery = QFile(old).fileName();
      return fail("rollback blocked: " + old.string());
    }
    if (!work.remove())
      return fail("cannot clean up " + dir.string());
    return MirrorResult::Failed;
  };
  // Copying may take a long time. Recheck what we actually moved before
  // committing to delete it.
  // Read metadata last so edits during the tree scan also force rollback.
  if ((replacing && mirror_tree(old) != snapshot) || !source_unchanged() ||
      !read_mirror_meta(source / "meta.ini", current) || current != original ||
      !read_mirror_meta(staged / "meta.ini", current) || current != stamped ||
      (replacing && (!plain_directory(old) ||
                     !read_mirror_meta(old / "meta.ini", current) ||
                     current != previous_data))) {
    engine::Logger::instance().warn("mirror_mod: source or destination changed during copy");
    return rollback();
  }
  if (!move_mirror(staged, backup))
    return rollback();
  if (!work.remove())
    engine::Logger::instance().warn("mirror_mod: cannot clean up " + dir.string());

  engine::Logger::instance().info("mirror_mod: '" + mod_id.toStdString() +
                                  "' mirrored from " + source_str);
  return MirrorResult::Mirrored;
}

MirrorResult unmirror_single(const ModEntry &entry, const std::filesystem::path &mods_dir,
                             const std::filesystem::path &instance) {
  namespace fs = std::filesystem;
  const auto backup = mods_dir / entry.id.toStdString();
  std::error_code ec;
  const auto status = fs::symlink_status(backup, ec);
  const bool absent = status.type() == fs::file_type::not_found &&
                      (!ec || ec == std::errc::no_such_file_or_directory);
  const fs::path source(entry.mirror_source_path.toStdString());
  QByteArray data;
  if (!absent) {
    engine::ModMeta meta;
    if (ec || !plain_directory(backup) || source.empty() ||
        !read_mirror_meta(backup / "meta.ini", data) ||
        !meta.parse(data.toStdString()) || !meta.is_mirrored() ||
        fs::path(meta.mirror_source_path()) != source ||
        source.lexically_normal() == backup.lexically_normal())
      return MirrorResult::Failed;
    if (fs::exists(source, ec) && fs::equivalent(source, backup, ec))
      return MirrorResult::Failed;
    if (ec)
      return MirrorResult::Failed;

    // The backup owns all edits while mirrored. Hand them back to the
    // instance before removing it, even when the game source is gone.
    const auto name = entry.id.toStdString();
    const auto prior = external_record(instance, name);
    if (!prior)
      return MirrorResult::Failed;
    meta.clear_mirror();
    QByteArray current;
    const auto unchanged = [&] {
      return plain_directory(backup) && read_mirror_meta(backup / "meta.ini", current) &&
             current == data;
    };
    if (!meta.sections().empty()) {
      // Custom layouts must not put the sidecar inside either mod tree.
      const auto directory = fs::weakly_canonical(prior->target.parent_path(), ec);
      if (ec)
        return MirrorResult::Failed;
      for (const auto &tree : {backup, source}) {
        const auto canonical = fs::weakly_canonical(tree, ec);
        if (ec)
          return MirrorResult::Failed;
        const auto relative = directory.lexically_relative(canonical);
        if (!relative.empty() && *relative.begin() != "..")
          return MirrorResult::Failed;
      }
      if (!unchanged() || external_record(instance, name) != prior ||
          !meta.save_file(prior->target))
        return MirrorResult::Failed;
      const auto saved = external_record(instance, name);
      if (!saved || !saved->bytes || *saved->bytes != QByteArray::fromStdString(meta.serialize()))
        return MirrorResult::Failed;
    }
    if (!unchanged() || !engine::remove_path(backup) ||
        fs::symlink_status(backup, ec).type() != fs::file_type::not_found ||
        (ec && ec != std::errc::no_such_file_or_directory))
      return MirrorResult::Failed;
  }
  return absent ? MirrorResult::Absent : MirrorResult::Removed;
}

}  // namespace

void ModActions::start_mirrors(const QStringList &ids, MirrorAction action) {
  if (mirror_busy_) {
    set_action_status(QObject::tr("A mirror operation is already running"));
    return;
  }
  const auto instance = w_->current_instance_root_;
  const auto mods_dir = w_->mods_dir_path();
  const auto game_mods = w_->current_game_mods_dir();
  QList<ModEntry> entries;
  QList<QPersistentModelIndex> rows;
  for (const auto &id : ids) {
    const auto *entry = w_->mod_model_->find_mod(id);
    if (!entry || entry->is_separator || entry->is_overwrite || entry->is_merged ||
        entry->is_game_native || entry->is_mirrored != (action != MirrorAction::Create))
      continue;
    entries.append(*entry);
    rows.append(QPersistentModelIndex(w_->mod_model_->index(w_->mod_model_->row_of(id), 0)));
  }
  if (entries.isEmpty() || mods_dir.empty() || instance.empty()) {
    set_action_status(QObject::tr("No eligible mods for this mirror operation"));
    return;
  }

  mirror_busy_ = true;
  set_action_status(QObject::tr("Processing %1 mirror backup(s)…").arg(entries.size()));
  auto *watcher = new QFutureWatcher<MirrorOutcome>(&mirror_context_);
  QObject::connect(watcher, &QFutureWatcher<MirrorOutcome>::resultReadyAt, watcher,
                   [this, watcher, entries, rows, mods_dir, instance, game_mods](int index) {
    const auto outcome = watcher->resultAt(index);
    if (!outcome.recovery.isEmpty())
      QMessageBox::warning(w_, QObject::tr("Mirror recovery"),
                           QObject::tr("Could not roll back the mirror. Check %1")
                               .arg(outcome.recovery));
    const auto &before = entries.at(index);
    const auto &row = rows.at(index);
    if (!row.isValid() || row.model() != w_->mod_model_ ||
        w_->current_instance_root_ != instance ||
        w_->mods_dir_path() != mods_dir || w_->current_game_mods_dir() != game_mods ||
        row.row() != w_->mod_model_->row_of(before.id))
      return;
    const auto *now = w_->mod_model_->find_mod(before.id);
    if (!now || now->is_separator || now->is_overwrite || now->is_merged ||
        now->is_game_native || now->content_dir != before.content_dir ||
        now->is_mirrored != before.is_mirrored ||
        now->mirror_source_path != before.mirror_source_path ||
        now->mirror_source_missing != before.mirror_source_missing)
      return;
    if (outcome.result != MirrorResult::Failed) {
      const bool mirrored = outcome.result == MirrorResult::Mirrored ||
                            outcome.result == MirrorResult::AlreadyMirrored;
      w_->mod_model_->set_mirror_info(before.id, mirrored, false, outcome.source);
    }
    set_action_status(QObject::tr("Processed %1 of %2 mirror backups")
                          .arg(index + 1).arg(entries.size()));
  });
  QObject::connect(watcher, &QFutureWatcher<MirrorOutcome>::finished, watcher,
                   [this, watcher, action, mods_dir, instance, rows]() {
    mirror_busy_ = false;
    watcher->deleteLater();
    if (w_->current_instance_root_ != instance || w_->mods_dir_path() != mods_dir ||
        !rows.first().isValid())
      return;
    int failed = 0, absent = 0;
    for (int i = 0; i < watcher->future().resultCount(); ++i) {
      const auto result = watcher->resultAt(i).result;
      failed += result == MirrorResult::Failed;
      absent += result == MirrorResult::Absent;
    }
    if (action == MirrorAction::Remove && rows.size() == 1) {
      set_action_status(failed ? QObject::tr("Failed to remove mirror backup")
                               : absent ? QObject::tr("Mirror backup already absent")
                                        : QObject::tr("Mirror backup removed"));
    } else if (action == MirrorAction::Remove) {
      set_action_status(QObject::tr("Mirror backups removed %1, absent %2, failed %3")
                            .arg(rows.size() - failed - absent).arg(absent).arg(failed));
    } else if (rows.size() == 1 && !failed) {
      set_action_status(watcher->resultAt(0).result == MirrorResult::AlreadyMirrored
                            ? QObject::tr("Mirror backup already current")
                            : QObject::tr("Mod mirrored to instance"));
    } else {
      set_action_status(QObject::tr("Mirror backups current %1, failed %2")
                            .arg(rows.size() - failed).arg(failed));
    }
  });

  auto promise = std::make_shared<QPromise<MirrorOutcome>>();
  promise->start();
  watcher->setFuture(promise->future());
  QThreadPool::globalInstance()->start([promise, entries, mods_dir, instance, game_mods, action]() {
    for (const auto &entry : entries) {
      MirrorOutcome outcome;
      try {
        const std::filesystem::path name(entry.id.toStdString());
        if (!name.empty() && name == name.filename() && name != "." && name != ".." &&
            !entry.id.contains(QChar::Null))
          outcome.result = action == MirrorAction::Remove
                               ? unmirror_single(entry, mods_dir, instance)
                               : mirror_single(entry, mods_dir, instance, game_mods, outcome);
      } catch (const std::exception &error) {
        engine::Logger::instance().warn(std::string("Mirror failed: ") + error.what());
      }
      promise->addResult(outcome);
    }
    promise->finish();
  });
}

void ModActions::mirror_mod(const QString &mod_id) {
  const auto *entry = w_->mod_model_->find_mod(mod_id);
  start_mirrors({mod_id}, entry && entry->is_mirrored ? MirrorAction::Refresh
                                                      : MirrorAction::Create);
}

void ModActions::unmirror_mod(const QString &mod_id) {
  start_mirrors({mod_id}, MirrorAction::Remove);
}

void ModActions::mirror_selected_mods() {
  start_mirrors(selected_mod_ids(), MirrorAction::Create);
}

void ModActions::refresh_selected_mirrors() {
  start_mirrors(selected_mod_ids(), MirrorAction::Refresh);
}

void ModActions::unmirror_selected_mods() {
  start_mirrors(selected_mod_ids(), MirrorAction::Remove);
}

}  // namespace ui
