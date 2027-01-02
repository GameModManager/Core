#include "plugin_v3/objects.h"

#include "plugin_v3/filetree.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>

namespace plugin_v3 {

using MOBase::IModInterface;
using MOBase::IModList;

// -- Store

QSettings &Store::settings() const {
  const QString file = backend_.paths().settingsFile;
  if (!settings_ || settings_->fileName() != file)
    settings_ = std::make_unique<QSettings>(file, QSettings::IniFormat);
  return *settings_;
}

QVariant Store::value(const QString &key, const QVariant &fallback) const {
  return settings().value(key, fallback);
}

void Store::set(const QString &key, const QVariant &value, bool sync) {
  settings().setValue(key, value);
  if (sync)
    settings().sync();
}

std::map<QString, QVariant> Store::group(const QString &prefix) const {
  std::map<QString, QVariant> out;
  for (const auto &key : settings().allKeys())
    if (key.startsWith(prefix))
      out.emplace(key.mid(prefix.size()), settings().value(key));
  return out;
}

void Store::remove(const QString &prefix) {
  for (const auto &key : settings().allKeys())
    if (key.startsWith(prefix))
      settings().remove(key);
  settings().sync();
}

// -- Mod

ModData Mod::data() const {
  return mods_.find(id_).value_or(ModData{});
}

void Mod::set(ModField field, const QVariant &value) {
  mods_.backend().setModField(id_, field, value);
}

std::set<std::pair<int, int>> Mod::installedFiles() const {
  std::set<std::pair<int, int>> out;
  for (const auto &[mod, file] : data().installedFiles)
    out.emplace(mod, file);
  return out;
}

std::shared_ptr<const MOBase::IFileTree> Mod::fileTree() const {
  return makeDiskTree({data().path});
}

void Mod::addNexusCategory(int category) {
  addCategory(QString::number(category));
}

void Mod::addCategory(const QString &category) {
  auto categories = data().categories;
  if (!categories.contains(category)) {
    categories << category;
    set(ModField::Categories, categories);
  }
}

bool Mod::removeCategory(const QString &category) {
  auto categories = data().categories;
  if (!categories.removeAll(category))
    return false;
  set(ModField::Categories, categories);
  return true;
}

QVariant Mod::pluginSetting(const QString &plugin, const QString &key,
                            const QVariant &fallback) const {
  return mods_.store().value(settingsKey(plugin) + key, fallback);
}

std::map<QString, QVariant> Mod::pluginSettings(const QString &plugin) const {
  return mods_.store().group(settingsKey(plugin));
}

bool Mod::setPluginSetting(const QString &plugin, const QString &key,
                           const QVariant &value) {
  mods_.store().set(settingsKey(plugin) + key, value);
  return true;
}

std::map<QString, QVariant> Mod::clearPluginSettings(const QString &plugin) {
  auto old = pluginSettings(plugin);
  mods_.store().remove(settingsKey(plugin));
  return old;
}

// -- Mods

std::optional<ModData> Mods::find(const QString &id) const {
  for (auto &mod : backend_.mods())
    if (mod.id.compare(id, Qt::CaseInsensitive) == 0)
      return mod;
  return std::nullopt;
}

Mod *Mods::mod(const QString &id) {
  const auto data = find(id);
  if (!data)
    return nullptr;
  auto &slot = mods_[data->id];
  if (!slot)
    slot = std::make_unique<Mod>(*this, data->id);
  return slot.get();
}

QString Mods::displayName(const QString &id) const {
  const auto data = find(id);
  return data && !data->displayName.isEmpty() ? data->displayName : id;
}

// In the mod list's row order, as MO2 has it: plugins that read the model pair
// row i with allMods()[i].
QStringList Mods::allMods() const {
  auto mods = backend_.mods();
  std::stable_sort(mods.begin(), mods.end(), [](const ModData &a, const ModData &b) {
    if (a.row != b.row)
      return a.row < b.row;
    return a.id.compare(b.id, Qt::CaseInsensitive) < 0;
  });
  QStringList names;
  for (const auto &mod : mods)
    names << mod.id;
  return names;
}

QStringList Mods::allModsByProfilePriority(MOBase::IProfile *profile) const {
  QStringList names;
  for (const auto &mod : backend_.mods(profile ? profile->name() : QString()))
    names << mod.id;
  return names;
}

IModInterface *Mods::getMod(const QString &name) const {
  return const_cast<Mods *>(this)->mod(name);
}

bool Mods::removeMod(IModInterface *mod) {
  return mod && backend_.removeMod(mod->name());
}

IModInterface *Mods::renameMod(IModInterface *mod, const QString &name) {
  if (!mod)
    return nullptr;
  const QString old = mod->name();
  if (!backend_.renameMod(old, name))
    return nullptr;
  // the object the plugin holds follows the mod
  if (auto node = mods_.extract(old); !node.empty()) {
    node.mapped()->rename(name);
    node.key() = name;
    mods_.insert(std::move(node));
  }
  return this->mod(name);
}

IModList::ModStates Mods::state(const QString &name) const {
  const auto data = find(name);
  if (!data)
    return {};
  ModStates states = STATE_EXISTS | STATE_VALID;
  if (data->enabled)
    states |= STATE_ACTIVE;
  if (data->essential || data->foreign)
    states |= STATE_ESSENTIAL;
  if (data->endorsed == 1)
    states |= STATE_ENDORSED;
  const QDir dir(data->path);
  if (!data->separator && !data->path.isEmpty() &&
      dir.isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot))
    states |= STATE_EMPTY;
  return states;
}

bool Mods::setActive(const QString &name, bool active) {
  return backend_.setModActive(name, active);
}

int Mods::setActive(const QStringList &names, bool active) {
  int changed = 0;
  for (const auto &name : names)
    changed += setActive(name, active) ? 1 : 0;
  return changed;
}

int Mods::priority(const QString &name) const {
  int priority = 0;
  for (const auto &mod : backend_.mods()) {
    if (mod.id.compare(name, Qt::CaseInsensitive) == 0)
      return priority;
    ++priority;
  }
  return -1;
}

bool Mods::setPriority(const QString &name, int priority) {
  return backend_.setModPriority(name, priority);
}

// -- Plugins

PluginData Plugins::get(const QString &name) const {
  for (auto &plugin : backend_.plugins())
    if (plugin.name.compare(name, Qt::CaseInsensitive) == 0)
      return plugin;
  return {};
}

QStringList Plugins::pluginNames() const {
  QStringList names;
  for (const auto &plugin : backend_.plugins())
    names << plugin.name;
  return names;
}

MOBase::IPluginList::PluginStates Plugins::state(const QString &name) const {
  const auto plugin = get(name);
  if (plugin.name.isEmpty() || plugin.missing)
    return STATE_MISSING;
  return plugin.active ? STATE_ACTIVE : STATE_INACTIVE;
}

// -- Profile

ProfileData Profile::data() const {
  for (auto &profile : backend_.profiles())
    if (profile.name == name_)
      return profile;
  return {};
}

QString Profile::absoluteIniFilePath(QString ini) const {
  const auto d       = data();
  const QString name = QFileInfo(ini).fileName();
  if (d.localSettings || !gameDocuments)
    return QDir(d.path).filePath(name);
  return QDir(gameDocuments()).filePath(name);
}

// -- Executables

const Executable *Executables::keep(const ExecutableData &d) const {
  auto &slot = cache_[d.title];
  if (!slot || slot->binaryInfo().filePath() != QFileInfo(d.binary).filePath() ||
      slot->arguments() != d.arguments)
    slot = std::make_unique<Executable>(d);
  return slot.get();
}

std::generator<const MOBase::IExecutable &> Executables::executables() const {
  for (const auto &d : backend_.executables())
    co_yield *keep(d);
}

const MOBase::IExecutable *Executables::getByTitle(const QString &title) const {
  for (const auto &d : backend_.executables())
    if (d.title.compare(title, Qt::CaseInsensitive) == 0)
      return keep(d);
  return nullptr;
}

const MOBase::IExecutable *Executables::getByBinary(const QFileInfo &info) const {
  for (const auto &d : backend_.executables())
    if (QFileInfo(d.binary).absoluteFilePath() == info.absoluteFilePath())
      return keep(d);
  return nullptr;
}

// -- Game features

bool GameFeatures::registerFeature(const QStringList &games,
                                   std::shared_ptr<MOBase::GameFeature> feature,
                                   int priority, bool replace) {
  if (!feature)
    return false;
  if (replace) {
    std::erase_if(entries_, [&](const Entry &e) {
      return e.feature->typeInfo() == feature->typeInfo() && e.games == games;
    });
  }
  entries_.push_back({games, std::move(feature), priority});
  return true;
}

bool GameFeatures::registerFeature(MOBase::IPluginGame *game,
                                   std::shared_ptr<MOBase::GameFeature> feature,
                                   int priority, bool replace) {
  return game && registerFeature(QStringList{game->gameName()}, std::move(feature),
                                 priority, replace);
}

bool GameFeatures::registerFeature(std::shared_ptr<MOBase::GameFeature> feature,
                                   int priority, bool replace) {
  return registerFeature(QStringList(), std::move(feature), priority, replace);
}

bool GameFeatures::unregisterFeature(std::shared_ptr<MOBase::GameFeature> feature) {
  return std::erase_if(entries_, [&](const Entry &e) { return e.feature == feature; }) >
         0;
}

std::shared_ptr<MOBase::GameFeature>
GameFeatures::gameFeatureImpl(const std::type_info &info) const {
  const QString game = managedGameName ? managedGameName() : QString();
  const Entry *best  = nullptr;
  for (const auto &e : entries_) {
    if (e.feature->typeInfo() != info ||
        (!e.games.isEmpty() && !e.games.contains(game, Qt::CaseInsensitive)))
      continue;
    if (!best || e.priority > best->priority)
      best = &e;
  }
  return best ? best->feature : nullptr;
}

int GameFeatures::unregisterFeaturesImpl(const std::type_info &info) {
  return static_cast<int>(std::erase_if(
      entries_, [&](const Entry &e) { return e.feature->typeInfo() == info; }));
}

}  // namespace plugin_v3
