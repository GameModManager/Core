#include "ui/controllers/mod_actions.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/launch_controller.h"
#include "ui/controllers/mod_store.h"
#include "ui/panels/downloads_tab.h"
#include "ui/widgets/mod_list_sort_proxy.h"
#include "engine/backup/backup_service.h"
#include "engine/game/registry/game_knowledge.h"
#include "engine/instance/instance_utils.h"
#include "engine/instance/toml_utils.h"
#include "engine/log/logger.h"
#include "platform/platform.h"
#include "engine/mod/meta/categories.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/profile/profile.h"
#include "engine/profile/profile_creation.h"
#include "engine/plugin_host/category_factory.h"
#include "engine/util/file_time.h"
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
#include <QDesktopServices>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QMessageBox>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QUuid>
#include <filesystem>
#include <fstream>
#include <vector>

#include "ui/widgets/status_bar.h"

namespace ui {

namespace {

  bool save_selected_separator_color(const std::filesystem::path &mod_dir,
                                     const QString &color) {
    std::error_code ec;
    if (!std::filesystem::is_directory(std::filesystem::symlink_status(mod_dir, ec)))
      return false;

    const auto path = mod_dir / "meta.ini";
    const auto status = std::filesystem::symlink_status(path, ec);
    engine::ModMeta meta;
    if (status.type() != std::filesystem::file_type::not_found) {
      if (!std::filesystem::is_regular_file(status))
        return false;
      QFile input(path);
      if (!input.open(QIODevice::ReadOnly))
        return false;
      const auto bytes = input.readAll();
      if (input.error() != QFileDevice::NoError || !meta.parse(bytes.toStdString()))
        return false;
    }

    meta.set("General", "color", color.toStdString());
    const auto content = QByteArray::fromStdString(meta.serialize());
    QSaveFile output(QFileInfo(path).filePath());
    return output.open(QIODevice::WriteOnly) &&
           output.write(content) == content.size() && output.commit();
  }

  bool write_separator_color_file(const std::filesystem::path &mod_dir,
                                  const QString &color) {
    auto meta_path = mod_dir / "meta.ini";
    engine::ModMeta meta;
    if (std::filesystem::exists(meta_path)) {
      std::ifstream f(meta_path);
      if (f) {
        std::string content((std::istreambuf_iterator<char>(f)),
                            std::istreambuf_iterator<char>());
        meta.parse(content);
      }
    }

    const bool had_color = !meta.get("General", "color").empty();

    if (color.isEmpty()) {
      if (!had_color)
        return true;  // nothing stored - nothing to clear
      // Rebuild the meta without the color key (ModMeta has no remove).
      engine::ModMeta rebuilt;
      for (const auto &section : meta.sections()) {
        for (const auto &key : meta.keys(section)) {
          if (section == "General" && key == "color")
            continue;
          rebuilt.set(section, key, meta.get(section, key));
        }
      }
      if (rebuilt.sections().empty()) {
        std::error_code ec;
        std::filesystem::remove(meta_path, ec);
        return true;
      }
      std::ofstream out(meta_path);
      if (!out)
        return false;
      out << rebuilt.serialize();
      return out.good();
    }

    meta.set("General", "color", color.toStdString());
    std::ofstream out(meta_path);
    if (!out)
      return false;
    out << meta.serialize();
    return out.good();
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
  sync_mod_enable_state_cb_ = std::move(cb);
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
  const QStringList ids = selected_mod_ids();
  if (ids.isEmpty())
    return;

  const int r      = w_->mod_model_->row_of(ids.first());
  const auto &mods = w_->mod_model_->mods();
  if (r < 0)
    return;
  const auto &e = mods[r];
  if (e.is_separator || e.is_overwrite || e.is_merged)
    return;

  int target = r + step;
  if (target < 0 || target >= mods.size())
    return;
  if (mods[target].is_separator || mods[target].is_overwrite || mods[target].is_merged)
    return;

  w_->mod_model_->move_mod(e.id, target);
}

void ModActions::toggle_selected_mods(bool enabled) {
  // Ids, not rows: setData emits mod_list_changed, whose handlers can
  // invalidate the sort proxy and shift rows under a half-finished loop.
  for (const QString &id : selected_mod_ids()) {
    const int r = w_->mod_model_->row_of(id);
    if (r < 0)
      continue;
    const auto &entry = w_->mod_model_->mods()[r];
    if (entry.is_separator || entry.is_overwrite || entry.is_game_native)
      continue;
    if (entry.enabled == enabled)
      continue;

    w_->mod_model_->setData(w_->mod_model_->index(r, ModList::Name),
                            enabled ? Qt::Checked : Qt::Unchecked, Qt::CheckStateRole);
    if (sync_mod_enable_state_cb_)
      sync_mod_enable_state_cb_(id, enabled);
  }
}

void ModActions::toggle_all_mods(bool enabled) {
  // The filter verdict decides inclusion, read off the model
  // (ModList::is_row_filter_visible, recorded by apply_mod_filter before the
  // fold override): MO2's setAllMatchingModsEnabled walks the model via
  // flatIndex (modlistviewactions.cpp:214, modelutils.cpp:8-17), so mods
  // inside folded separators are toggled even though the view hides them -
  // the view's isRowHidden conflates the filter with folding and silently
  // skipped those mods. Pseudo-rows never toggle, the same guard
  // toggle_selected_mods applies.
  const int rows = w_->mod_model_->rowCount();
  for (int r = 0; r < rows; ++r) {
    if (!w_->mod_model_->is_row_filter_visible(r))
      continue;
    const auto &entry = w_->mod_model_->mods()[r];
    if (entry.is_separator || entry.is_overwrite || entry.is_game_native ||
        entry.is_merged || entry.enabled == enabled)
      continue;
    w_->mod_model_->setData(w_->mod_model_->index(r, ModList::Name),
                            enabled ? Qt::Checked : Qt::Unchecked, Qt::CheckStateRole);
    if (sync_mod_enable_state_cb_)
      sync_mod_enable_state_cb_(entry.id, enabled);
  }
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
  w_->install_pending_ = true;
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
  const auto mods_dir   = w_->mods_dir_path();
  const auto backup_dir = mods_dir / mod_id.toStdString();
  bool cancelled = false;
  const auto confirm = [&] {
    cancelled = QMessageBox::question(
                    w_, QObject::tr("Overwrite?"),
                    QObject::tr("This will replace the existing mod \"%1\". Continue?")
                        .arg(QString::fromStdString(restored_name)),
                    QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes;
    return !cancelled;
  };

  const auto marker = w_->knowledge_
                          ? engine::disable_mechanism_for(*w_->knowledge_, w_->current_game_id_)
                          : engine::kDefaultDisableMechanism;
  const auto result =
      engine::backup::restore_mod_backup(mods_dir, backup_dir, restored_name, marker, confirm);
  if (cancelled)
    return;
  if (!result.ok) {
    QMessageBox::warning(w_, QObject::tr("Failed"),
                         QObject::tr("Failed to restore \"%1\":\n%2")
                             .arg(mod_id, QString::fromStdString(result.error)));
    return;
  }
  if (!result.error.empty())
    QMessageBox::warning(w_, QObject::tr("Backup cleanup"),
                         QString::fromStdString(result.error));
  reload_mod_list();
  if (refresh_data_tab_cb_)
    refresh_data_tab_cb_();
  set_action_status(QObject::tr("Restored \"%1\" from \"%2\"")
                        .arg(QString::fromStdString(restored_name), mod_id));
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
    engine::ModMeta meta;
    meta.set("General", "color", color.toStdString());
    const auto bytes = QByteArray::fromStdString(meta.serialize());
    const auto write_color = [&] {
      QSaveFile file(QFileInfo(sep_dir / "meta.ini").filePath());
      return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() &&
             file.commit();
    };
    if (!write_color()) {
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
  if (!ok || name.trimmed().isEmpty())
    return;

  // Check for duplicate names
  QString trimmed = name.trimmed();
  for (const auto &m : w_->mod_model_->mods()) {
    if (!m.is_separator && !m.is_overwrite && !m.is_merged &&
        (m.name.compare(trimmed, Qt::CaseInsensitive) == 0 ||
         m.id.compare(trimmed, Qt::CaseInsensitive) == 0)) {
      QMessageBox::warning(w_, QObject::tr("Create Empty Mod"),
                           QObject::tr("A mod with w_ name already exists."));
      return;
    }
  }

  // Sanitize the folder name (drop path separators and reserved characters)
  QString folder = trimmed;
  folder.replace(QRegularExpression(R"([/\\:*?"<>|])"), "_");

  auto mods_dir = w_->mods_dir_path();
  std::error_code ec;
  std::filesystem::create_directories(mods_dir, ec);
  if (ec) {
    QMessageBox::warning(w_, QObject::tr("Create Empty Mod"),
                         QObject::tr("Failed to create mods directory."));
    return;
  }

  auto mod_dir = mods_dir / folder.toStdString();
  if (std::filesystem::exists(mod_dir, ec)) {
    QMessageBox::warning(
        w_, QObject::tr("Create Empty Mod"),
        QObject::tr("A folder named %1 already exists in the mods directory.")
            .arg(folder));
    return;
  }
  std::filesystem::create_directories(mod_dir, ec);
  if (ec) {
    QMessageBox::warning(w_, QObject::tr("Create Empty Mod"),
                         QObject::tr("Failed to create mod folder."));
    return;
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
  engine::ModMeta::write_game_metadata(mod_dir, metadata_file, trimmed.toStdString(),
                                       "1.0", "");

  engine::Logger::instance().debug("Empty mod created: " + folder.toStdString());
  if (load_mods_from_game_cb_)
    load_mods_from_game_cb_();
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
    if (!save_selected_separator_color(w_->mods_dir_path() / id.toStdString(), hex)) {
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

  for (const QString &id : ids) {
    const auto *mod = w_->mod_model_->find_mod(id);
    if (!mod || !mod->is_separator)
      continue;
    write_separator_color_file(w_->mods_dir_path() / id.toStdString(), QString());
    w_->mod_model_->clear_mod_color(id);
  }
  Settings::instance().remove_previous_separator_color();
}

// ---------------------------------------------------------------------------
// Mirror/backup for external mods (Workspace-0pi5)
// ---------------------------------------------------------------------------

namespace {

  // Folder mtime as epoch seconds (the [Mirror] sourceTimestamp). 0 on error.
  int64_t folder_mtime_secs(const std::filesystem::path &dir) {
    std::error_code ec;
    auto mtime = std::filesystem::last_write_time(dir, ec);
    if (ec)
      return 0;
    return engine::file_epoch_seconds(mtime);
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

// Copy the external source folder into instance/mods/ and stamp [Mirror]
// (sourcePath + source mtime) in BOTH the source meta and the backup meta:
// the source copy drives the mirrored badge while the source is present,
// the backup copy drives source-missing detection and the prune skip after
// the source is gone. Re-mirroring compares the live source mtime against
// the stored timestamp and refreshes the backup on mismatch.
ModActions::MirrorResult ModActions::mirror_single(const QString &mod_id) {
  const ModEntry *found = nullptr;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.id == mod_id) {
      found = &m;
      break;
    }
  }
  if (!found)
    return MirrorResult::Failed;
  const ModEntry entry = *found;
  if (entry.is_separator || entry.is_overwrite || entry.is_merged ||
      entry.is_game_native)
    return MirrorResult::Failed;

  const auto mods_dir = w_->mods_dir_path();
  if (mods_dir.empty())
    return MirrorResult::Failed;

  const auto source = mirror_source_for(entry);
  if (source.empty()) {
    engine::Logger::instance().warn("mirror_mod: no live source for '" +
                                    mod_id.toStdString() + "'");
    return MirrorResult::Failed;
  }

  const int64_t source_mtime = folder_mtime_secs(source);
  const auto backup          = mods_dir / entry.id.toStdString();

  // Already mirrored: compare the live source mtime to the stored
  // timestamp (source meta first, backup meta as fallback for XML games
  // whose source meta may be absent). Match + backup present = no-op.
  if (entry.is_mirrored && source_mtime != 0) {
    int64_t stored      = 0;
    const auto src_meta = engine::ModMeta::load_file(source / "meta.ini");
    if (src_meta.is_mirrored())
      stored = src_meta.mirror_source_timestamp();
    if (stored == 0) {
      const auto bak_meta = engine::ModMeta::load(mods_dir, entry.id.toStdString());
      if (bak_meta.is_mirrored())
        stored = bak_meta.mirror_source_timestamp();
    }
    std::error_code ec;
    if (stored == source_mtime && std::filesystem::is_directory(backup, ec))
      return MirrorResult::AlreadyMirrored;
  }

  // Snapshot copy: drop any stale backup first so files deleted from the
  // source vanish from the backup too.
  std::error_code ec;
  std::filesystem::create_directories(mods_dir, ec);
  if (ec) {
    engine::Logger::instance().warn("mirror_mod: cannot create mods dir: " +
                                    ec.message());
    return MirrorResult::Failed;
  }
  std::filesystem::remove_all(backup, ec);
  ec.clear();
  std::filesystem::copy(source, backup,
                        std::filesystem::copy_options::recursive |
                            std::filesystem::copy_options::overwrite_existing,
                        ec);
  if (ec) {
    engine::Logger::instance().warn("mirror_mod: copy failed for '" +
                                    mod_id.toStdString() + "': " + ec.message());
    return MirrorResult::Failed;
  }

  // Stamp the marker in the source meta (the marker belongs to the source
  // mod) and in the backup meta (drives source-missing UI + prune skip).
  const std::string source_str = source.string();
  {
    auto src_meta = engine::ModMeta::load_file(source / "meta.ini");
    src_meta.set_mirror(source_str, source_mtime);
    if (!src_meta.save_file(source / "meta.ini"))
      engine::Logger::instance().warn("mirror_mod: failed to stamp source meta for '" +
                                      mod_id.toStdString() + "'");
  }
  {
    auto bak_meta = engine::ModMeta::load(mods_dir, entry.id.toStdString());
    bak_meta.set_mirror(source_str, source_mtime);
    if (!bak_meta.save(mods_dir, entry.id.toStdString()))
      engine::Logger::instance().warn("mirror_mod: failed to stamp backup meta for '" +
                                      mod_id.toStdString() + "'");
  }

  w_->mod_model_->set_mirror_info(mod_id, true, false,
                                  QString::fromStdString(source_str));
  engine::Logger::instance().info("mirror_mod: '" + mod_id.toStdString() +
                                  "' mirrored from " + source_str);
  return MirrorResult::Mirrored;
}

// Delete the instance backup and clear the source marker (when the source
// still exists). The model row keeps pointing at the source.
ModActions::MirrorResult ModActions::unmirror_single(const QString &mod_id) {
  const ModEntry *found = nullptr;
  for (const auto &m : w_->mod_model_->mods()) {
    if (m.id == mod_id) {
      found = &m;
      break;
    }
  }
  if (!found || !found->is_mirrored)
    return MirrorResult::Failed;
  const ModEntry entry = *found;

  const auto mods_dir = w_->mods_dir_path();
  if (mods_dir.empty())
    return MirrorResult::Failed;

  // The recorded source path (backup meta first, source meta as fallback),
  // then the row's content_dir, for the marker cleanup below.
  std::string stored_path;
  {
    const auto bak_meta = engine::ModMeta::load(mods_dir, entry.id.toStdString());
    if (bak_meta.is_mirrored())
      stored_path = bak_meta.mirror_source_path();
  }
  if (stored_path.empty() && !entry.content_dir.isEmpty()) {
    std::error_code ec;
    std::filesystem::path c(entry.content_dir.toStdString());
    if (std::filesystem::exists(c, ec))
      stored_path = c.string();
  }

  // Delete the backup copy (to the system trash, like mod removal).
  const auto backup = mods_dir / entry.id.toStdString();
  {
    std::error_code ec;
    if (std::filesystem::is_directory(backup, ec) && !engine::remove_path(backup)) {
      engine::Logger::instance().warn("unmirror_mod: failed to remove backup for '" +
                                      mod_id.toStdString() + "'");
      return MirrorResult::Failed;
    }
  }

  // Remove the [Mirror] section from the source meta when it still exists.
  if (!stored_path.empty()) {
    std::error_code ec;
    std::filesystem::path src(stored_path);
    if (std::filesystem::is_directory(src, ec)) {
      auto src_meta = engine::ModMeta::load_file(src / "meta.ini");
      if (src_meta.is_mirrored()) {
        src_meta.clear_mirror();
        if (!src_meta.save_file(src / "meta.ini"))
          engine::Logger::instance().warn(
              "unmirror_mod: failed to clear source marker for '" +
              mod_id.toStdString() + "'");
      }
    }
  }

  w_->mod_model_->set_mirror_info(mod_id, false, false, {});
  engine::Logger::instance().info("unmirror_mod: backup removed for '" +
                                  mod_id.toStdString() + "'");
  return MirrorResult::Mirrored;
}

void ModActions::mirror_mod(const QString &mod_id) {
  switch (mirror_single(mod_id)) {
  case MirrorResult::Mirrored:
    set_action_status(QObject::tr("Mod mirrored to instance"));
    break;
  case MirrorResult::AlreadyMirrored:
    set_action_status(QObject::tr("Mod already mirrored to instance"));
    break;
  case MirrorResult::Failed:
    set_action_status(QObject::tr("Failed to mirror mod to instance"));
    break;
  }
}

void ModActions::unmirror_mod(const QString &mod_id) {
  switch (unmirror_single(mod_id)) {
  case MirrorResult::Mirrored:
    set_action_status(QObject::tr("Mirror backup removed"));
    break;
  case MirrorResult::AlreadyMirrored:
    set_action_status(QObject::tr("Mod is not mirrored"));
    break;
  case MirrorResult::Failed:
    set_action_status(QObject::tr("Failed to remove mirror backup"));
    break;
  }
}

void ModActions::mirror_selected_mods() {
  int total = 0;
  int done  = 0;
  for (const QString &id : selected_mod_ids()) {
    const auto *entry = w_->mod_model_->find_mod(id);
    if (!entry)
      continue;
    if (entry->is_separator || entry->is_overwrite || entry->is_merged ||
        entry->is_game_native || entry->is_mirrored)
      continue;
    ++total;
    if (mirror_single(id) != MirrorResult::Failed)
      ++done;
  }
  if (total == 0)
    return;
  if (done == total)
    set_action_status(QObject::tr("%1 mod(s) mirrored to instance").arg(done));
  else
    set_action_status(QObject::tr("Mirrored %1 of %2 selected mods to instance")
                          .arg(done)
                          .arg(total));
}

void ModActions::unmirror_selected_mods() {
  int total = 0;
  int done  = 0;
  for (const QString &id : selected_mod_ids()) {
    const auto *entry = w_->mod_model_->find_mod(id);
    if (!entry || !entry->is_mirrored)
      continue;
    ++total;
    if (unmirror_single(id) != MirrorResult::Failed)
      ++done;
  }
  if (total == 0)
    return;
  if (done == total)
    set_action_status(QObject::tr("%1 mirror backup(s) removed").arg(done));
  else
    set_action_status(
        QObject::tr("Removed %1 of %2 mirror backups").arg(done).arg(total));
}

}  // namespace ui
