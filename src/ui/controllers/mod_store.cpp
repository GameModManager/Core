#include "ui/controllers/mod_store.h"

#include "engine/events/event_bus.h"
#include "engine/instance/instance_utils.h"
#include "engine/log/logger.h"
#include "engine/mod/meta/mod_meta.h"
#include "engine/util/fs_utils.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/main_window/main_window.h"
#include "ui/panels/downloads_tab.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/right_panel.h"

#include <QCoreApplication>
#include <QHash>
#include <filesystem>
#include <set>
#include <string>

namespace ui {

ModStore::ModStore(MainWindow *w) : w_(w) {}

ModStore::RemoveResult ModStore::remove(const QStringList &ids) {
  RemoveResult result;
  const auto mods_dir = w_->mods_dir_path();

  // Resolve ids against the model once, by value: nothing below keeps a row
  // index or a reference into the model (removing a mod shifts every later row).
  struct Info {
    bool is_overwrite = false;
    bool is_separator = false;
    bool native       = false;
    QString name;
  };
  QHash<QString, Info> info;
  for (const auto &m : w_->mod_model_->mods())
    info.insert(m.id, {m.is_overwrite, m.is_separator, m.is_game_native, m.name});

  std::set<std::string> uninstalled_archives;

  for (const QString &id : ids) {
    const auto it = info.constFind(id);
    if (it == info.constEnd()) {
      result.failed.append(
          {id, QCoreApplication::translate("ModStore", "The mod no longer exists.")});
      continue;
    }
    if (it->is_overwrite || it->native) {
      result.failed.append(
          {id, QCoreApplication::translate(
                   "ModStore", "\"%1\" is managed by the game or the manager and cannot "
                               "be removed.")
                   .arg(it->name)});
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
    if (!it->is_separator && w_->running_process_pid_ > 0) {
      result.failed.append(
          {id, QCoreApplication::translate(
                   "ModStore", "\"%1\" cannot be removed while the game is running.")
                   .arg(it->name)});
      continue;
    }

    // MO2's MainWindow::modRemoved marks the mod's source download as
    // Uninstalled. The meta.ini that names it lives in the folder, so read it
    // before the folder goes.
    std::string archive;
    if (!it->is_separator) {
      auto meta = engine::ModMeta::load(mods_dir, id.toStdString());
      archive   = meta.get("General", "installationFile");
      if (archive.empty())
        archive = meta.get("General", "installationfile");
    }

    if (!it->is_separator && !w_->current_instance_root_.empty()) {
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
                     .arg(it->name)});
        continue;
      }
    }

    // Disk first. The folder is mods_dir/<id> for every game; a separator may
    // have none.
    const auto folder = mods_dir / id.toStdString();
    std::error_code ec;
    if (std::filesystem::exists(folder, ec) && !engine::remove_path(folder)) {
      engine::Logger::instance().error("Failed to move mod folder to trash: " +
                                       folder.string());
      result.failed.append(
          {id, QCoreApplication::translate("ModStore",
                                           "The folder of \"%1\" could not be moved to "
                                           "the trash; the mod was left in place.")
                   .arg(it->name)});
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
  return result;
}

}  // namespace ui
