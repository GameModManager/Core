#include "ui/controllers/mod_store.h"

#include "engine/events/event_bus.h"
#include "engine/instance/instance_lock.h"
#include "engine/instance/instance_utils.h"
#include "engine/log/logger.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/util/fs_utils.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/notifications_controller.h"
#include "ui/main_window/main_window.h"
#include "ui/panels/downloads_tab.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/right_panel.h"

#include <QCoreApplication>
#include <filesystem>
#include <optional>
#include <set>
#include <string>

namespace ui {

ModStore::ModStore(MainWindow *w) : w_(w) {}

QString ModStore::removal_block_reason(const ModEntry &entry) {
  if (is_phantom_row(entry))
    return QCoreApplication::translate(
               "ModStore", "The game or manager controls \"%1\". It cannot be removed.")
        .arg(entry.name);
  if (entry.is_mirrored || !entry.mirror_source_path.isEmpty())
    return QCoreApplication::translate(
               "ModStore", "Remove Mods cannot delete the external source or backup "
                           "of \"%1\". Uncheck Mirror to instance to remove only the backup.")
        .arg(entry.name);
  if (!entry.content_dir.isEmpty())
    return QCoreApplication::translate(
               "ModStore", "\"%1\" is managed outside this instance. "
                           "Remove it at its source and refresh the mod list.")
        .arg(entry.name);
  const std::filesystem::path leaf(entry.id.toStdString());
  if (leaf.empty() || leaf.has_root_path() || leaf.has_parent_path() ||
      leaf == "." || leaf == ".." || entry.id.contains(QChar::Null))
    return QCoreApplication::translate(
               "ModStore", "Cannot identify a safe instance folder for \"%1\".")
        .arg(entry.name);
  return {};
}

ModStore::RemoveResult ModStore::remove(const QStringList &ids) {
  RemoveResult result;
  const auto mods_dir = w_->mods_dir_path();

  std::set<std::string> uninstalled_archives;
  std::optional<engine::InstanceLock> instance_lock;
  std::string lock_error;
  bool lock_failed = false;

  for (const QString &id : ids) {
    const auto *entry = w_->mod_model_->find_mod(id);
    if (!entry) {
      result.failed.append(
          {id, QCoreApplication::translate("ModStore", "The mod no longer exists.")});
      continue;
    }
    const QString reason = removal_block_reason(*entry);
    if (!reason.isEmpty()) {
      result.failed.append({id, reason});
      continue;
    }
    if (mods_dir.empty()) {
      result.failed.append(
          {id, QCoreApplication::translate("ModStore", "There is no mods directory.")});
      continue;
    }
    // The running game holds the deployed links/files of its mods open;
    // trashing the folder under it leaves dangling links and a ledger that
    // still points at them. Separators have no files, so they are fine.
    if (!entry->is_separator && w_->running_process_pid_ > 0) {
      result.failed.append(
          {id, QCoreApplication::translate(
                   "ModStore", "\"%1\" cannot be removed while the game is running.")
                   .arg(entry->name)});
      continue;
    }

    // Only separators can legitimately have no folder. Never follow a
    // link to decide ownership or read metadata from an external target.
    const auto folder = mods_dir / id.toStdString();
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(folder, ec);
    const bool absent_separator =
        entry->is_separator && status.type() == std::filesystem::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory);
    if (!absent_separator && (ec || !std::filesystem::is_directory(status))) {
      result.failed.append(
          {id, QCoreApplication::translate(
                   "ModStore", "Cannot verify the instance folder for \"%1\". "
                               "Refresh the mod list and try again.")
                   .arg(entry->name)});
      continue;
    }

    // MO2's MainWindow::modRemoved marks the mod's source download as
    // Uninstalled. The meta.ini that names it lives in the folder, so read it
    // before the folder goes.
    std::string archive;
    if (!entry->is_separator) {
      auto meta = engine::ModMeta::load(mods_dir, id.toStdString());
      archive   = meta.get("General", "installationFile");
      if (archive.empty())
        archive = meta.get("General", "installationfile");
    }

    if (!w_->current_instance_root_.empty() && !instance_lock) {
      if (!lock_failed) {
        instance_lock = engine::InstanceLock::acquire(w_->current_instance_root_, 5000,
                                                      &lock_error);
        if (!instance_lock) {
          lock_failed = true;
          engine::Logger::instance().warn("ModStore::remove: " + lock_error);
        }
      }
      if (lock_failed) {
        result.failed.append({id, QString::fromStdString(lock_error)});
        continue;
      }
    }

    if (!entry->is_separator && !w_->current_instance_root_.empty()) {
      bool ready = !w_->launch_prep_pending_;
      try {
        const auto ledger = w_->current_instance_root_ / ".gmm_deploy_ledger";
        if (ready && (std::filesystem::exists(std::filesystem::symlink_status(ledger)) ||
                      std::filesystem::exists(std::filesystem::symlink_status(
                          ledger.string() + ".pending")))) {
          ready = w_->knowledge_ && engine::reconcile_mod_removal(
              engine::deploy_config_for(w_->current_instance_root_, w_->current_game_dir_,
                                        *w_->knowledge_, w_->current_game_id_),
              id.toStdString());
        }
      } catch (const std::exception &error) {
        engine::Logger::instance().error(error.what());
        ready = false;
      }
      if (!ready) {
        result.failed.append(
            {id, QCoreApplication::translate(
                     "ModStore", "Cannot safely update deployed files for \"%1\". "
                                 "Finish deployment or check the deployment log.")
                     .arg(entry->name)});
        continue;
      }
    }

    std::filesystem::path recovery;
    if (!absent_separator && !engine::remove_path_with_recovery(folder, false, recovery)) {
      if (!recovery.empty()) {
        result.failed.append(
            {id, QCoreApplication::translate(
                     "ModStore", "Cleanup of \"%1\" was incomplete. Recover the folder from %2.")
                     .arg(entry->name, QString::fromStdString(recovery.string()))});
        continue;
      }
      engine::Logger::instance().error("Failed to move mod folder to trash: " +
                                       folder.string());
      result.failed.append(
          {id, QCoreApplication::translate("ModStore",
                                           "The folder of \"%1\" could not be moved to "
                                           "the trash; the mod was left in place.")
                   .arg(entry->name)});
      continue;
    }

    // Only now: the row (children of a separator are detached by the model),
    // the plugin notification, the download state.
    w_->mod_model_->remove_mod(id);
    engine::EventBus::instance().dispatch(
        engine::events::kModRemoved, engine::json_obj({{"mod", id.toStdString()}}));
    if (!archive.empty())
      uninstalled_archives.insert(archive);
    result.removed.append(id);
  }

  if (!uninstalled_archives.empty() && w_->right_panel_) {
    if (auto *dt = w_->right_panel_->downloads_tab()) {
      for (const auto &archive : uninstalled_archives)
        dt->mark_uninstalled(archive);
      if (w_->downloads_)
        w_->downloads_->save_download_manifest();
    }
  }
  if (!result.removed.isEmpty() && w_->notifications_)
    w_->notifications_->schedule_check();
  return result;
}

}  // namespace ui
