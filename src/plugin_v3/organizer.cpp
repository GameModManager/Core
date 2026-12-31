#include "plugin_v3/organizer.h"

#include "plugin_v3/filetree.h"

#include <QRegularExpression>
#include <QSet>

#include <uibase/guessedvalue.h>

namespace plugin_v3 {

using MOBase::FileTreeEntry;
using MOBase::IPlugin;

// -- Installation

QString Installation::extractFile(std::shared_ptr<const FileTreeEntry> entry, bool) {
  return entry ? backend_.extractFromArchive(entry->path("/")) : QString();
}

QStringList Installation::extractFiles(
    const std::vector<std::shared_ptr<const FileTreeEntry>> &entries, bool silent) {
  QStringList out;
  for (const auto &entry : entries)
    out << extractFile(entry, silent);
  return out;
}

QString Installation::createFile(std::shared_ptr<const FileTreeEntry> entry) {
  if (!entry)
    return {};
  if (!temp_)
    temp_ = std::make_unique<QTemporaryDir>();
  const QString path = temp_->filePath(QString::number(createdCount_++) + "_" +
                                       entry->name());
  QFile file(path);
  if (!file.open(QIODevice::WriteOnly))
    return {};
  created_.insert(entry.get(), path);
  entries_.push_back(entry);
  return path;
}

MOBase::IPluginInstaller::EInstallResult
Installation::installArchive(MOBase::GuessedValue<QString> &name,
                             const QString &archive, int) {
  const QString installed = backend_.installMod(archive, name);
  if (installed.isEmpty())
    return MOBase::IPluginInstaller::RESULT_FAILED;
  name.update(installed);
  return MOBase::IPluginInstaller::RESULT_SUCCESS;
}

// -- Organizer

Organizer::Organizer(Backend &b)
    : backend(b), store(b), mods(b, store), plugins(b), executables(b), instances(b),
      downloads(b) {
  features.managedGameName = [this] { return currentGameName; };
}

MOBase::IModRepositoryBridge *Organizer::createNexusBridge() const {
  return new Bridge(backend);  // the plugin owns it, as with MO2
}

MOBase::Version Organizer::version() const {
  return MOBase::Version::parse(backend.appVersion(),
                                MOBase::Version::ParseMode::MO2);
}

MOBase::IModInterface *
Organizer::createMod(MOBase::GuessedValue<QString> &name) {
  const QString id = backend.createMod(name);
  if (id.isEmpty())
    return nullptr;
  name.update(id);
  return mods.mod(id);
}

MOBase::IPluginGame *Organizer::getGame(const QString &name) const {
  for (const auto &[gameName, game] : games)
    if (gameName.compare(name, Qt::CaseInsensitive) == 0 ||
        game->gameShortName().compare(name, Qt::CaseInsensitive) == 0)
      return game;
  return nullptr;
}

bool Organizer::enabled(const IPlugin &plugin) const {
  const QString master = plugin.master();
  if (!master.isEmpty() && !isPluginEnabled(master))
    return false;
  return store
      .value("enabled/" + plugin.name(), plugin.enabledByDefault())
      .toBool();
}

bool Organizer::isPluginEnabled(const QString &name) const {
  const auto found = loaded.find(name);
  return found != loaded.end() && enabled(*found->second);
}

void Organizer::setEnabled(IPlugin &plugin, bool on) {
  if (store.value("enabled/" + plugin.name(), plugin.enabledByDefault()).toBool() == on)
    return;
  store.set("enabled/" + plugin.name(), on);
  (on ? pluginEnabled_ : pluginDisabled_)(&plugin);
}

QVariant Organizer::pluginSetting(const QString &plugin, const QString &key) const {
  QVariant fallback;
  if (const auto found = loaded.find(plugin); found != loaded.end())
    for (const auto &setting : found->second->settings())
      if (setting.key == key)
        fallback = setting.defaultValue;
  return store.value("settings/" + plugin + "/" + key, fallback);
}

void Organizer::setPluginSetting(const QString &plugin, const QString &key,
                                 const QVariant &value) {
  const QVariant old = pluginSetting(plugin, key);
  store.set("settings/" + plugin + "/" + key, value);
  if (old != value)
    settingChanged_(plugin, key, old, value);
}

bool Organizer::onPluginEnabled(const QString &name,
                                const std::function<void()> &fn) {
  return fn && pluginEnabled_.connect([name, fn](const IPlugin *p) {
    if (p->name() == name)
      fn();
  });
}

bool Organizer::onPluginDisabled(const QString &name,
                                 const std::function<void()> &fn) {
  return fn && pluginDisabled_.connect([name, fn](const IPlugin *p) {
    if (p->name() == name)
      fn();
  });
}

MOBase::IModInterface *Organizer::installMod(const QString &file,
                                             const QString &suggestion) {
  const QString id = backend.installMod(file, suggestion);
  return id.isEmpty() ? nullptr : mods.mod(id);
}

// -- virtual file system

QList<QPair<QString, QString>> Organizer::layers() const {
  QList<QPair<QString, QString>> out;
  const QString data = backend.instance().dataDirectory;
  if (!data.isEmpty())
    out.append({data, "data"});
  for (const auto &mod : backend.mods())
    if (mod.enabled && !mod.separator && !mod.foreign && !mod.overwrite &&
        !mod.path.isEmpty())
      out.append({mod.path, mod.id});
  const QString overwrite = backend.paths().overwrite;
  if (!overwrite.isEmpty())
    out.append({overwrite, "overwrite"});
  return out;
}

namespace {

// relative path under root, matching each part case-insensitively
QString findUnder(const QString &root, const QString &relative) {
  QString at = root;
  for (const auto &part :
       QString(relative).replace('\\', '/').split('/', Qt::SkipEmptyParts)) {
    if (part == "..")
      return {};
    QString next;
    for (const auto &entry :
         QDir(at).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot))
      if (entry.compare(part, Qt::CaseInsensitive) == 0) {
        next = entry;
        break;
      }
    if (next.isEmpty())
      return {};
    at += '/' + next;
  }
  return at;
}

}  // namespace

QString Organizer::resolvePath(const QString &file) const {
  const auto all = layers();
  for (auto it = all.crbegin(); it != all.crend(); ++it) {
    const QString found = findUnder(it->first, file);
    if (!found.isEmpty())
      return found;
  }
  return {};
}

QStringList Organizer::listDirectories(const QString &directory) const {
  QMap<QString, QString> found;  // lower-case -> shown name
  for (const auto &[root, origin] : layers()) {
    const QString dir = findUnder(root, directory);
    if (!dir.isEmpty())
      for (const auto &name : QDir(dir).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        found.insert(name.toLower(), name);
  }
  return found.values();
}

QList<Organizer::FileInfo> Organizer::findFileInfos(
    const QString &path, const std::function<bool(const FileInfo &)> &filter) const {
  QMap<QString, FileInfo> found;  // by lower-case name
  for (const auto &[root, origin] : layers()) {
    const QString dir = findUnder(root, path);
    if (dir.isEmpty())
      continue;
    for (const auto &info : QDir(dir).entryInfoList(QDir::Files | QDir::Hidden)) {
      auto &file    = found[info.fileName().toLower()];
      file.filePath = info.absoluteFilePath();  // later layers win
      file.origins.prepend(origin);
    }
  }
  QList<FileInfo> out;
  for (const auto &file : found)
    if (!filter || filter(file))
      out << file;
  return out;
}

QStringList Organizer::findFiles(
    const QString &path, const std::function<bool(const QString &)> &filter) const {
  QStringList out;
  for (const auto &file : findFileInfos(path, {}))
    if (!filter || filter(file.filePath))
      out << file.filePath;
  return out;
}

QStringList Organizer::findFiles(const QString &path,
                                 const QStringList &filters) const {
  QList<QRegularExpression> patterns;
  for (const auto &glob : filters)
    patterns << QRegularExpression::fromWildcard(glob, Qt::CaseInsensitive);
  return findFiles(path, [&](const QString &file) {
    const QString name = QFileInfo(file).fileName();
    return std::any_of(patterns.cbegin(), patterns.cend(),
                       [&](const auto &p) { return p.match(name).hasMatch(); });
  });
}

QStringList Organizer::getFileOrigins(const QString &file) const {
  QStringList out;
  for (const auto &[root, origin] : layers())
    if (!findUnder(root, file).isEmpty())
      out.prepend(origin);
  return out;
}

std::shared_ptr<const MOBase::IFileTree> Organizer::virtualFileTree() const {
  QStringList roots;
  for (const auto &layer : layers())
    roots << layer.first;
  return makeDiskTree(roots);
}

// -- profiles

std::shared_ptr<Profile> Organizer::makeProfile(const QString &name) const {
  auto profile           = std::make_shared<Profile>(backend, name);
  profile->gameDocuments = [this] {
    const auto *game = managedGame();
    return game ? game->documentsDirectory().absolutePath() : QString();
  };
  return profile;
}

std::shared_ptr<MOBase::IProfile> Organizer::profile() const {
  return makeProfile(backend.currentProfile());
}

QStringList Organizer::profileNames() const {
  QStringList names;
  for (const auto &p : backend.profiles())
    names << p.name;
  return names;
}

std::shared_ptr<const MOBase::IProfile>
Organizer::getProfile(const QString &name) const {
  return profileNames().contains(name) ? makeProfile(name) : nullptr;
}

void Organizer::profileCreated(const QString &name) {
  profileCreated_(makeProfile(name).get());
}
void Organizer::profileRenamed(const QString &from, const QString &to) {
  profileRenamed_(makeProfile(to).get(), from, to);
}
void Organizer::profileChanged(const QString &from, const QString &to) {
  const auto a = from.isEmpty() ? nullptr : makeProfile(from);
  profileChanged_(a.get(), makeProfile(to).get());
}

// -- running programs

HANDLE Organizer::startApplication(const QString &executable, const QStringList &args,
                                   const QString &cwd, const QString &profile,
                                   const QString &forced, bool ignore) {
  const qint64 pid =
      backend.startApplication({executable, args, cwd, profile, forced, ignore});
  return pid < 0 ? INVALID_HANDLE_VALUE
                 : reinterpret_cast<HANDLE>(static_cast<intptr_t>(pid));
}

bool Organizer::waitForApplication(HANDLE handle, bool refresh,
                                   LPDWORD exitCode) const {
  if (handle == INVALID_HANDLE_VALUE)
    return false;
  quint32 code  = 0;
  const bool ok = backend.waitForApplication(
      static_cast<qint64>(reinterpret_cast<intptr_t>(handle)), refresh, &code);
  if (ok && exitCode)
    *exitCode = code;
  return ok;
}

bool Organizer::aboutToRun(const QString &binary, const QDir &cwd,
                           const QString &args) const {
  bool go = true;
  for (const auto &fn : aboutToRun_) {
    try {
      go = fn(binary, cwd, args) && go;
    } catch (const std::exception &e) {
      engine::Logger::instance().warn(std::string("Plugin callback failed: ") +
                                      e.what());
    }
  }
  return go;
}

bool Organizer::onAboutToRun(const std::function<bool(const QString &)> &fn) {
  if (!fn)
    return false;
  aboutToRun_.push_back(
      [fn](const QString &binary, const QDir &, const QString &) { return fn(binary); });
  return true;
}

bool Organizer::onAboutToRun(
    const std::function<bool(const QString &, const QDir &, const QString &)> &fn) {
  if (!fn)
    return false;
  aboutToRun_.push_back(fn);
  return true;
}

// -- UI and refresh

void Organizer::userInterfaceInitialized(QMainWindow *window) {
  window_ = window;
  uiReady_(window);
}

bool Organizer::onUserInterfaceInitialized(
    const std::function<void(QMainWindow *)> &fn) {
  if (!uiReady_.connect(fn))
    return false;
  if (window_)
    fn(window_);
  return true;
}

void Organizer::refresh(bool saveChanges) {
  backend.refresh(saveChanges);
}

void Organizer::refreshed() {
  const auto once = std::exchange(nextRefresh_, {});
  for (const auto &fn : once)
    fn();
  plugins.refreshed();
}

bool Organizer::onNextRefresh(const std::function<void()> &fn, bool immediate) {
  if (!fn)
    return false;
  if (immediate && window_)
    fn();  // the app is up and no refresh is running on this thread
  else
    nextRefresh_.push_back(fn);
  return true;
}

}  // namespace plugin_v3
