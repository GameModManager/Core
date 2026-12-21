#include "ui/controllers/queue_controller.h"
#include "ui/controllers/downloads_controller.h"
#include "ui/controllers/mod_list_controller.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QLabel>
#include <QSaveFile>
#include <QSet>

#include "engine/game/detect/mod_scanner.h"
#include "engine/events/event_bus.h"
#include "engine/log/logger.h"
#include "engine/profile/profile_creation.h"
#include "engine/uri/router.h"
#include "engine/game/registry/game_knowledge.h"
#include "ui/main_window/main_window.h"
#include "ui/widgets/mod_list_model.h"
#include "ui/widgets/status_bar.h"

namespace ui {

QueueController::QueueController(MainWindow *w, QObject *parent)
    : QObject(parent), w_(w) {}

namespace {
bool read_journal(const QString &path, QJsonObject &records, QByteArray *original = nullptr,
                  QString *failure = nullptr) {
  auto fail = [failure](const QString &reason) {
    if (failure)
      *failure = reason;
    return false;
  };
  if (path.isEmpty())
    return fail(QStringLiteral("journal path is unavailable (instance or game context is incomplete)"));
  if (failure)
    failure->clear();
  const QFileInfo info(path);
  if (info.isSymLink())
    return fail(QStringLiteral("journal path is a symbolic link"));
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(info.filesystemFilePath(), ec);
  if (status.type() == std::filesystem::file_type::not_found &&
      (!ec || ec == std::errc::no_such_file_or_directory))
    return true;
  if (ec)
    return fail(QStringLiteral("could not inspect journal: %1")
                    .arg(QString::fromLocal8Bit(ec.message().c_str())));
  if (!std::filesystem::is_regular_file(status))
    return fail(QStringLiteral("journal path is not a regular file"));
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly))
    return fail(QStringLiteral("could not open journal: %1").arg(file.errorString()));
  const auto bytes = file.readAll();
  if (file.error() != QFileDevice::NoError)
    return fail(QStringLiteral("could not read journal: %1").arg(file.errorString()));
  QJsonParseError parse_error;
  const auto doc = QJsonDocument::fromJson(bytes, &parse_error);
  if (parse_error.error != QJsonParseError::NoError)
    return fail(QStringLiteral("invalid JSON at byte %1: %2")
                    .arg(parse_error.offset)
                    .arg(parse_error.errorString()));
  if (!doc.isObject())
    return fail(QStringLiteral("journal JSON root is not an object"));
  records = doc.object();
  if (original)
    *original = bytes;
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
  return journal_path(w_->active_profile_->directory());
}

QString QueueController::journal_path(const std::filesystem::path &directory) const {
  // Keep the journal outside the profile so copies never inherit pending edits.
  const QFileInfo profile(directory);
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
  const auto marker = engine::disable_mechanism_for(*w_->knowledge_, w_->current_game_id_);
  if (marker.empty() || marker == "." || marker == ".." ||
      std::filesystem::path(marker).filename() != marker)
    return {};

  // Never fall back from a vanished external source to a same-named local mod.
  const auto folder = row.content_dir.isEmpty()
                          ? w_->mods_dir_path() / row.id.toStdString()
                          : std::filesystem::path(row.content_dir.toStdString());
  const QFileInfo target(folder);
  const auto canonical = target.canonicalFilePath();
  if (!folder.is_absolute() || target.isSymLink() || !target.isDir() ||
      canonical.isEmpty() || !target.birthTime().isValid())
    return {};
  return {{"game", QString::fromStdString(w_->current_game_id_)},
          {"source", row.content_dir}, {"folder", canonical},
          {"created", QString::number(target.birthTime().toMSecsSinceEpoch())},
          {"marker", QString::fromStdString(marker)}, {"enabled", enabled},
          {"exit", at_exit}};
}

void QueueController::prepare_toggle_rename(const ModEntry &row,
                                            const engine::profile::ModRename &rename,
                                            engine::profile::ModRenamePlan &plan) const {
  using Match = engine::profile::ModRename::Match;
  const auto new_id = QString::fromStdString(rename.to);
  const auto mods = w_->mods_dir_path();
  const bool local = row.content_dir.isEmpty() ||
                     row.content_dir.toStdString() == (mods / rename.from).string();
  for (const auto &directory : plan.profile_dirs) {
    const auto path = journal_path(directory);
    QJsonObject records;
    QByteArray original;
    if (!read_journal(path, records, &original)) {
      plan.failed.push_back(directory.string());
      continue;
    }

    // Apply the modlist's exact-peer rule to the entire journal before
    // replacing any key, including for a case-only rename.
    QString source;
    bool conflict = false;
    for (auto it = records.constBegin(); it != records.constEnd(); ++it) {
      const auto match = rename.match(it.key().toStdString());
      if (match == Match::Conflict || (match == Match::Source && !source.isEmpty())) {
        conflict = true;
        break;
      }
      if (match == Match::Source)
        source = it.key();
    }
    if (!conflict && source.isEmpty())
      continue;
    auto record = records.value(source).toObject();
    // Each profile owns its own intent. Only the scanned row can establish
    // the old folder, creation time, game and marker for that intent.
    if (conflict || record.isEmpty() ||
        record != toggle_record(row, record.value("enabled").toBool(),
                                record.value("exit").toBool())) {
      plan.failed.push_back(path.toStdString());
      continue;
    }
    // External content stays in place. Local content moves with its folder,
    // retaining the original creation time for replay's identity check.
    if (local) {
      const auto parent = QFileInfo(record.value("folder").toString()).absoluteDir();
      record.insert("folder", parent.filePath(new_id));
      if (!row.content_dir.isEmpty())
        record.insert("source", QString::fromStdString((mods / rename.to).string()));
    }
    records.remove(source);
    records.insert(new_id, record);
    plan.edits.push_back({QFileInfo(path).filesystemFilePath(), original.toStdString(),
                          QJsonDocument(records).toJson(QJsonDocument::Compact).toStdString()});
  }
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
  // An automatic profile sync must not supersede a blocked user edit.
  if (has_unresolved_toggles())
    return false;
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
    if (records.contains(row.id)) {
      const auto previous = records.value(row.id).toObject();
      auto expected = record;
      expected.insert("exit", previous.value("exit").toBool());
      if (previous != expected)
        continue;
    }
    records.insert(row.id, record);
  }
  if (!save_journal(path, records))
    return false;
  restore_toggles();
  return !has_unresolved_toggles();
}

void QueueController::restore_toggles() { reconcile(Replay::Restore); }

bool QueueController::flush_before_launch() { return reconcile(Replay::Launch); }

void QueueController::flush_pending_changes() {
  const auto generation = w_->launch_context_generation_;
  const auto scan = w_->mod_scan_generation_;
  if (w_->mod_model_)
    w_->mod_list_->sync_priorities_now();
  // Priority synchronization can process a profile switch or a new scan.
  if (generation == w_->launch_context_generation_ && scan == w_->mod_scan_generation_)
    reconcile(Replay::Exit);
}

bool QueueController::reconcile(Replay mode) {
  const auto path = journal_path();
  QJsonObject records;
  unresolved_toggles_ = false;
  if (!w_->active_profile_)
    return w_->pending_changes_.empty() && w_->deferred_disable_queue_.empty();
  QString read_failure;
  if (!read_journal(path, records, nullptr, &read_failure)) {
    unresolved_toggles_ = true;
    engine::Logger::instance().warn(
        "Could not read pending mod changes (path=" + path.toStdString() + ", reason=" +
        read_failure.toStdString() + ")");
    return false;
  }
  w_->pending_changes_.clear();
  w_->deferred_disable_queue_.clear();
  update_queue_label();
  if (records.isEmpty())
    return true;

  // A scan restores intent only. After restart the old game may still be alive.
  bool apply = mode != Replay::Restore && w_->running_process_pid_ <= 0 &&
               !w_->loading_ && (mode == Replay::Launch || !w_->launch_prep_pending_);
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
  QSet<QString> matched;
  for (const auto &row : w_->mod_model_->mods()) {
    if (!records.contains(row.id) || !desired.contains(row.id))
      continue;
    const auto record = records.value(row.id).toObject();
    const bool enabled = desired.value(row.id);
    const bool at_exit = record.value("exit").toBool();
    const auto current = toggle_record(row, enabled, at_exit);
    if (record.isEmpty() || record != current)
      continue;
    matched.insert(row.id);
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
  // Missing rows, malformed records and replacement folders have no safe
  // in-memory operation. Keep their journal entries and block reconciliation
  // until a fresh scan verifies them or an explicit edit supersedes them.
  unresolved_toggles_ = matched.size() != count;
  update_queue_label();
  if (records.size() != count && !save_journal(path, records)) {
    engine::Logger::instance().warn("Could not save reconciled toggles, will retry");
    return false;
  }
  const auto generation = w_->launch_context_generation_;
  const auto scan = w_->mod_scan_generation_;
  for (const auto &pt : events) {
    engine::EventBus::instance().dispatch(engine::events::kModStateChanged,
                                          engine::json_obj({
                                              {"mod", pt.mod_id.toStdString()},
                                              {"enabled", pt.enabled ? "1" : "0"},
                                          }));
    if (generation != w_->launch_context_generation_ || scan != w_->mod_scan_generation_)
      return false;
  }
  return !unresolved_toggles_ && w_->pending_changes_.empty() &&
         w_->deferred_disable_queue_.empty();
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
