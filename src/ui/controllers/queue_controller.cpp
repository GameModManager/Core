#include "ui/controllers/queue_controller.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/mod_list_controller.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QLabel>
#include <QSaveFile>

#include "engine/game/detect/mod_scanner.h"
#include "engine/events/event_bus.h"
#include "engine/log/logger.h"
#include "engine/uri/router.h"
#include "engine/game/registry/game_knowledge.h"
#include "ui/main_window/main_window.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/status_bar.h"

namespace ui {

QueueController::QueueController(MainWindow *w, QObject *parent)
    : QObject(parent), w_(w) {}

namespace {
bool read_journal(const QString &path, QJsonObject &records) {
  if (path.isEmpty())
    return false;
  QFileInfo info(path);
  if (info.isSymLink())
    return false;
  if (!info.exists())
    return true;
  QFile file(path);
  if (!info.isFile() || !file.open(QIODevice::ReadOnly))
    return false;
  const auto doc = QJsonDocument::fromJson(file.readAll());
  if (file.error() != QFileDevice::NoError || !doc.isObject())
    return false;
  records = doc.object();
  return true;
}

bool save_journal(const QString &path, const QJsonObject &records) {
  QSaveFile file(path);
  const auto bytes = QJsonDocument(records).toJson(QJsonDocument::Compact);
  return !QFileInfo(path).isSymLink() && file.open(QIODevice::WriteOnly) &&
         file.write(bytes) == bytes.size() && file.commit();
}
}  // namespace

QString QueueController::journal_path() const {
  if (!w_->active_profile_ || w_->current_instance_root_.empty() ||
      !w_->knowledge_ || !w_->mod_model_ || w_->current_game_id_.empty() ||
      w_->current_game_dir_.empty())
    return {};
  // Keep the journal outside the profile so copies never inherit pending edits.
  const QFileInfo profile(w_->active_profile_->directory());
  if (!profile.isDir() || !profile.birthTime().isValid() ||
      profile.canonicalFilePath().isEmpty())
    return {};
  const auto scope = profile.canonicalFilePath().toUtf8() + '\0' +
                     QByteArray::number(profile.birthTime().toMSecsSinceEpoch());
  const auto key = QCryptographicHash::hash(scope, QCryptographicHash::Sha256);
  return QFileInfo(w_->current_instance_root_).absoluteFilePath() +
         "/.pending-toggles-" + QString::fromLatin1(key.toHex()) + ".json";
}

QJsonObject QueueController::toggle_record(const ModEntry &row, bool enabled,
                                            bool at_exit) const {
  if (row.is_separator || row.is_merged || row.is_overwrite || row.is_game_native ||
      row.mirror_source_missing || row.id.isEmpty() || row.id == "." || row.id == ".." ||
      QFileInfo(row.id).fileName() != row.id)
    return {};
  const auto subpath = w_->knowledge_->get(w_->current_game_id_, "mods_subpath", "");
  const auto marker = engine::disable_mechanism_for(*w_->knowledge_, w_->current_game_id_);
  if (subpath.empty() || marker.empty() || marker == "." || marker == ".." ||
      std::filesystem::path(marker).filename() != marker)
    return {};

  // Never fall back from a vanished external source to a same-named local mod.
  const auto folder = row.content_dir.isEmpty()
                          ? w_->mods_dir_path() / row.id.toStdString()
                          : std::filesystem::path(row.content_dir.toStdString());
  const QFileInfo target(folder);
  const auto canonical = target.canonicalFilePath();
  if (!folder.is_absolute() || !target.isDir() || canonical.isEmpty() ||
      !target.birthTime().isValid())
    return {};
  return {{"game", QString::fromStdString(w_->current_game_id_)},
          {"source", row.content_dir}, {"folder", canonical},
          {"created", QString::number(target.birthTime().toMSecsSinceEpoch())},
          {"marker", QString::fromStdString(marker)}, {"enabled", enabled},
          {"exit", at_exit}};
}

bool QueueController::queue_toggle(const QString &id, bool enabled) {
  const auto path = journal_path();
  QJsonObject records;
  if (!read_journal(path, records))
    return false;
  const bool at_exit = w_->running_process_pid_ > 0;
  for (const auto &row : w_->mod_model_->mods()) {
    if (row.id != id)
      continue;
    const auto record = toggle_record(row, enabled, at_exit);
    if (record.isEmpty())
      return false;
    for (const auto &pm : w_->active_profile_->mods()) {
      if (pm.foreign || pm.mod_id != id.toStdString())
        continue;
      // Write ahead of modlist.txt. Replay requires both files to agree.
      records.insert(id, record);
      if (!save_journal(path, records))
        return false;
      w_->active_profile_->set_mod_enabled(pm.mod_id, enabled);
      if (!w_->active_profile_->flush_modlist_checked()) {
        w_->active_profile_->write_modlist();
        engine::Logger::instance().warn("Queued toggle: profile save failed, retrying");
        if (w_->status_bar_)
          w_->status_bar_->set_status(tr("Could not save the profile change for %1. "
                                         "Will retry.").arg(id));
      }
      restore_toggles();
      return true;
    }
  }
  return false;
}

void QueueController::complete_immediate_toggle(const QString &id) {
  const auto path = journal_path();
  QJsonObject records;
  if (!read_journal(path, records) || !records.contains(id))
    return;
  // A subsequent successful direct edit supersedes an earlier failed retry.
  if (!w_->active_profile_->flush_modlist_checked()) {
    w_->active_profile_->write_modlist();
    return;
  }
  records.remove(id);
  if (!save_journal(path, records))
    engine::Logger::instance().warn("Could not retire superseded pending toggle");
  restore_toggles();
}

bool QueueController::queue_profile() {
  const auto path = journal_path();
  QJsonObject records;
  if (!read_journal(path, records))
    return false;
  QHash<QString, bool> desired;
  for (const auto &pm : w_->active_profile_->mods())
    if (!pm.foreign)
      desired.insert(QString::fromStdString(pm.mod_id), pm.enabled);
  for (const auto &row : w_->mod_model_->mods()) {
    if (!desired.contains(row.id))
      continue;
    const auto record =
        toggle_record(row, desired.value(row.id), w_->running_process_pid_ > 0);
    if (record.isEmpty())
      continue;
    auto previous = records.value(row.id).toObject();
    if (records.contains(row.id)) {
      previous.insert("enabled", desired.value(row.id));
      previous.insert("exit", w_->running_process_pid_ > 0);
      if (previous != record)
        continue;
    }
    records.insert(row.id, record);
  }
  if (!save_journal(path, records))
    return false;
  restore_toggles();
  return true;
}

void QueueController::restore_toggles() { reconcile(Replay::Restore); }

void QueueController::flush_before_launch() { reconcile(Replay::Launch); }

void QueueController::flush_pending_changes() {
  if (w_->mod_model_)
    w_->mod_list_->sync_priorities_now();
  reconcile(Replay::Exit);
}

void QueueController::reconcile(Replay mode) {
  w_->pending_changes_.clear();
  w_->deferred_disable_queue_.clear();
  update_queue_label();
  const auto path = journal_path();
  QJsonObject records;
  if (path.isEmpty())
    return;
  if (!read_journal(path, records)) {
    engine::Logger::instance().warn("Could not read pending mod changes");
    return;
  }
  if (records.isEmpty())
    return;

  // A scan restores intent only. After restart the old game may still be alive.
  bool apply = mode != Replay::Restore && w_->running_process_pid_ <= 0 &&
               !w_->loading_ && !w_->launch_prep_pending_;
  if (apply && !w_->active_profile_->flush_modlist_checked()) {
    w_->active_profile_->write_modlist();
    engine::Logger::instance().warn(
        "Pending mod changes retained after profile save failure");
    apply = false;
  }
  QHash<QString, bool> desired;
  for (const auto &pm : w_->active_profile_->mods())
    if (!pm.foreign)
      desired.insert(QString::fromStdString(pm.mod_id), pm.enabled);
  std::vector<PendingToggle> events;
  const auto count = records.size();
  for (const auto &row : w_->mod_model_->mods()) {
    if (!records.contains(row.id) || !desired.contains(row.id))
      continue;
    const auto record = records.value(row.id).toObject();
    const bool enabled = desired.value(row.id);
    const bool at_exit = record.value("exit").toBool();
    const auto current = toggle_record(row, enabled, at_exit);
    if (record.isEmpty() || record != current)
      continue;
    if (apply && (mode == Replay::Launch || at_exit)) {
      // The persisted path is never used as authority for a filesystem write.
      const auto folder = row.content_dir.isEmpty()
                              ? w_->mods_dir_path() / row.id.toStdString()
                              : std::filesystem::path(row.content_dir.toStdString());
      const auto marker = folder / current.value("marker").toString().toStdString();
      std::error_code ec;
      const auto status = std::filesystem::symlink_status(marker, ec);
      const bool absent = status.type() == std::filesystem::file_type::not_found;
      std::string reason;
      bool ok = false;
      if (absent || std::filesystem::is_regular_file(status)) {
        ok = enabled == absent;
        if (!ok && enabled && std::filesystem::file_size(marker, ec) == 0 && !ec) {
          ok = engine::ModScanner::enable_mod(*w_->knowledge_, w_->current_game_id_,
                                              folder, &reason) || reason.empty();
        } else if (!ok && !enabled) {
          ok = engine::ModScanner::disable_mod(*w_->knowledge_, w_->current_game_id_,
                                               folder, &reason);
        }
      }
      if (ok) {
        records.remove(row.id);
        w_->mod_model_->set_toggle_error(row.id, QString());
        if (at_exit)
          events.push_back({row.id, enabled, row.content_dir});
        continue;
      }
      if (reason.empty())
        reason = "unsafe or unreadable disable marker";
      engine::Logger::instance().warn("Queued toggle: " + row.id.toStdString() +
                                      ": " + reason);
      w_->mod_model_->set_toggle_error(
          row.id, ui::toggle_badge_reason(
                      engine::game_native_disable_for(*w_->knowledge_, w_->current_game_id_),
                      reason));
    }
    if (at_exit)
      w_->pending_changes_.push_back({row.id, enabled, row.content_dir});
    else
      w_->deferred_disable_queue_.push_back(
          {row.id.toStdString(), enabled, row.content_dir.toStdString()});
  }
  update_queue_label();
  if (records.size() != count && !save_journal(path, records)) {
    engine::Logger::instance().warn("Could not save reconciled toggles, will retry");
    return;
  }
  for (const auto &pt : events)
    engine::EventBus::instance().dispatch(engine::events::kModStateChanged,
                                          engine::json_obj({
                                              {"mod", pt.mod_id.toStdString()},
                                              {"enabled", pt.enabled ? "1" : "0"},
                                          }));
}

void QueueController::update_queue_label() {
  if (!w_->pending_queue_label_)
    return;
  if (w_->pending_changes_.empty()) {
    w_->pending_queue_label_->hide();
    return;
  }
  w_->pending_queue_label_->setText(
      tr("Changes queued: %1 (apply on game exit)").arg(w_->pending_changes_.size()));
  w_->pending_queue_label_->show();
}

void QueueController::flush_pending_nxm() {
  if (w_->pending_nxm_url_.empty())
    return;

  auto link = engine::Uri::Router::parse(w_->pending_nxm_url_);
  w_->pending_nxm_url_.clear();

  if (link.valid()) {
    w_->downloads_->handle_nxm_download(link);
  }
}

}  // namespace ui