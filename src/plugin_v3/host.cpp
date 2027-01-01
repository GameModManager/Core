#include "plugin_v3/extensions.h"
#include "plugin_v3/host.h"

#include "engine/game/registry/game_registration_sink.h"
#include "engine/game/saves/save_game.h"
#include "engine/log/logger.h"

#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QLibrary>
#include <QPluginLoader>
#include <QSysInfo>

#include <uibase/executableinfo.h>
#include <uibase/gmm/game.h>
#include <uibase/gmm/saves.h>
#include <uibase/gmm/version.h>
#include <uibase/gmm/wineprefix.h>
#include <uibase/iplugindiagnose.h>
#include <uibase/iplugingame.h>
#include <uibase/filemapping.h>
#include <uibase/pluginrequirements.h>
#include <uibase/guessedvalue.h>
#include <uibase/ifiletree.h>
#include <uibase/iplugintool.h>
#include <uibase/ipluginproxy.h>
#include <uibase/log.h>
#include <uibase/ipluginpreview.h>
#include <uibase/ipluginmodpage.h>
#include <uibase/iplugininstallersimple.h>
#include <uibase/iplugininstallercustom.h>
#include <uibase/ipluginfilemapper.h>
#include <uibase/iplugin.h>

#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>

#include "engine/plugin_host/diagnose_registry.h"
#include "gmm_abi_v2.h"

namespace plugin_v3 {
namespace {

using engine::PluginLoader;
using Result = PluginLoader::ForeignResult;

std::string str(const QString &s) {
  return s.toStdString();
}

std::vector<std::string> strings(const QStringList &list) {
  std::vector<std::string> out;
  out.reserve(static_cast<size_t>(list.size()));
  for (const auto &s : list)
    out.push_back(s.toStdString());
  return out;
}

const char *platform_name(MOBase::gmm::Platform p) {
  switch (p) {
  case MOBase::gmm::Platform::Linux:
    return "linux";
  case MOBase::gmm::Platform::MacOS:
    return "macos";
  default:
    return "windows";
  }
}

// A Windows build runs everywhere (natively, or through Proton/Wine); native
// builds only on their own system.
bool runs_here(MOBase::gmm::Platform p) {
  if (p == MOBase::gmm::Platform::Windows)
    return true;
  const QString kernel = QSysInfo::kernelType();  // "linux", "darwin", "winnt"
  return p == MOBase::gmm::Platform::Linux ? kernel == "linux" : kernel == "darwin";
}

// plugins.txt, one plugin per line, for PluginsTxt games.
int write_plugins_txt(const char *const *ids, size_t count, const char *path, void *) {
  FILE *f = std::fopen(path, "w");
  if (!f)
    return 0;
  for (size_t i = 0; i < count; ++i)
    std::fprintf(f, "%s\n", ids[i]);
  return std::fclose(f) == 0 ? 1 : 0;
}

engine::SaveGame read_save(const MOBase::gmm::ISaveReader &reader,
                           const std::filesystem::path &path,
                           const std::string &game_id) {
  engine::SaveGame out;
  out.file_path = path;
  out.game_id   = game_id;
  try {
    const auto save = reader.readSave(QString::fromStdString(path.string()));
    if (!save)
      return out;
    out.creation_time = save->getCreationTime().toSecsSinceEpoch();
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    out.file_size   = ec ? 0 : size;
    for (const auto &file : save->allFiles())
      out.all_files.push_back(str(file));

    const auto *extra = dynamic_cast<const MOBase::gmm::ISaveDetails *>(save.get());
    if (!extra) {
      out.pc_name = str(save->getName());
      return out;
    }
    const auto d      = extra->details();
    out.pc_name       = str(d.characterName);
    out.pc_level      = static_cast<std::uint16_t>(d.level);
    out.pc_location   = str(d.location);
    out.save_number   = d.saveNumber;
    out.plugins       = strings(d.plugins);
    out.light_plugins = strings(d.lightPlugins);
    out.medium_plugins = strings(d.mediumPlugins);
    if (!d.screenshot.isNull()) {
      const QImage image = d.screenshot.convertToFormat(QImage::Format_RGBA8888);
      out.screenshot_width  = image.width();
      out.screenshot_height = image.height();
      // 4 bytes per pixel, so scan lines have no padding
      out.screenshot.assign(image.constBits(), image.constBits() + image.sizeInBytes());
    }
    out.overlay.push_back({"Save #", std::to_string(d.saveNumber)});
    out.overlay.push_back({"Plugins", std::to_string(d.plugins.size())});
    out.overlay.push_back({"Light plugins", std::to_string(d.lightPlugins.size())});
    for (const auto &[label, value] : d.rows)
      out.overlay.push_back({str(label), str(value)});
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Save reader failed on " + path.string() + ": " +
                                    e.what());
  }
  return out;
}

// MO2's diagnose interface, in the shape the engine's registry collects.
GmmDiagnosticProblem *diagnose(size_t *count, void *data, std::shared_ptr<void> &lease) {
  const auto &plugin = *static_cast<const MOBase::IPluginDiagnose *>(data);
  struct Batch {
    std::vector<std::string> text;
    std::vector<GmmDiagnosticProblem> problems;
  };
  const auto keys = plugin.activeProblems();
  auto batch      = std::make_shared<Batch>();
  batch->text.reserve(keys.size() * 2);  // c_str() pointers must not move
  for (const auto key : keys) {
    batch->text.push_back(str(plugin.shortDescription(key)));
    const char *summary = batch->text.back().c_str();
    batch->text.push_back(str(plugin.fullDescription(key)));
    batch->problems.push_back(
        {summary, batch->text.back().c_str(), 0, nullptr, nullptr});
  }
  *count = batch->problems.size();
  lease  = batch;
  return batch->problems.empty() ? nullptr : batch->problems.data();
}

// Feeds a game plugin into the registries the engine already reads.
// A plugin's own code (a Python one especially) may throw. Whatever the answer
// was for is then left out.
template <class F>
void ask_plugin(const std::string &game, F &&question) {
  try {
    question();
  } catch (const std::exception &error) {
    engine::Logger::instance().debug("Game plugin " + game + ": " + error.what());
  }
}

void register_game(PluginLoader &loader, engine::PluginInfo &info, QObject *object,
                   MOBase::IPluginGame &game) {
  engine::RegistrationSink sink(loader, info);

  const std::string id = str(game.gameShortName());
  engine::GameDescriptor desc;
  desc.id           = id;
  desc.display_name = str(game.displayGameName());
  bool numeric      = false;
  const auto appid  = game.steamAPPId().toUInt(&numeric);
  if (numeric)
    desc.steam_appid = appid;
  if (!game.gameNexusName().isEmpty())
    desc.nexus_domain = str(game.gameNexusName());
  for (const auto &build : info.builds) {
    if (build.executable.empty())
      continue;
    auto &slot = build.platform == "linux"   ? desc.exe_linux
                 : build.platform == "macos" ? desc.exe_macos
                                             : desc.exe_windows;
    slot = build.executable;
  }
  sink.add_entity(desc, id);
  info.game_id           = id;
  info.game_display_name = desc.display_name;

  sink.plugin_meta(str(game.name()).c_str(), str(game.author()).c_str(),
                   str(game.version().canonicalString()).c_str(),
                   str(game.description()).c_str());
  sink.category_register("Game Support");

  // What MO2's interface already says, under the engine's knowledge keys.
  QMap<QString, QString> knowledge;
  const auto put = [&](const char *key, const QString &value) {
    if (!value.isEmpty())
      knowledge.insert(QString::fromLatin1(key), value);
  };
  put("steam_appid", game.steamAPPId());
  put("game_native_plugins", game.primaryPlugins().join(','));
  put("download_sources", game.primarySources().join(','));
  put("loot_game_id", game.lootGameName());

  QStringList executables;
  ask_plugin(id, [&] {
    for (const auto &exe : game.executables())
      executables << exe.binary().fileName();
  });
  if (!game.binaryName().isEmpty() && !executables.contains(game.binaryName()))
    executables.prepend(game.binaryName());
  put("executables", executables.join(','));

  // dataDirectory() is only meaningful with a game path set
  ask_plugin(id, [&] {
    const QString placeholder = QDir::temp().filePath("gmm-no-game");
    game.setGamePath(placeholder);
    const auto data = QDir(placeholder).relativeFilePath(game.dataDirectory().absolutePath());
    game.setGamePath(QString());
    if (data != "." && !data.startsWith(".."))
      put("mods_subpath", data);
  });

  if (const auto *layout = qobject_cast<MOBase::gmm::IGameLayout *>(object)) {
    const auto extra = layout->gameKnowledge();
    for (auto it = extra.cbegin(); it != extra.cend(); ++it)
      knowledge.insert(it.key(), it.value());
    for (const auto &tab : layout->gameTabs()) {
      const auto opt = [](const std::string &v) {
        return v.empty() ? nullptr : v.c_str();
      };
      const std::string tab_id = str(tab.id), title = str(tab.title),
                        dir = str(tab.dataPath), about = str(tab.description),
                        protocol = str(tab.protocolHandler), site = str(tab.website),
                        before = str(tab.insertBefore), after = str(tab.insertAfter);
      sink.capability_register(tab_id.c_str(), title.c_str(), dir.c_str(),
                               about.c_str(), opt(protocol), opt(site), nullptr,
                               opt(before), opt(after));
    }
  }
  for (auto it = knowledge.cbegin(); it != knowledge.cend(); ++it)
    sink.knowledge_set(id, str(it.key()), str(it.value()));

  const QStringList variants = game.gameVariants();
  for (const auto &variant : variants.size() > 1 ? variants : QStringList()) {
    const std::string name = str(variant), key = str(variant.toLower());
    sink.game_variant_register(id.c_str(), key.c_str(), name.c_str());
  }

  using Game = MOBase::IPluginGame;
  if (game.loadOrderMechanism() == Game::LoadOrderMechanism::PluginsTxt)
    sink.order_encoding_register(reinterpret_cast<void *>(&write_plugins_txt), nullptr);
  if (game.sortMechanism() == Game::SortMechanism::LOOT)
    sink.tool_register("loot", "advisory", nullptr, nullptr, true);

  if (const auto *reader = qobject_cast<MOBase::gmm::ISaveReader *>(object)) {
    sink.save_parser_register(
        id,
        [reader](const std::filesystem::path &path, const std::string &game_id) {
          return read_save(*reader, path, game_id);
        },
        0, nullptr);
  }
}

// Plugins log through uibase, which has no logger until the host makes one:
// without this the first MOBase::log call crashes.
void forward_plugin_log() {
  static const bool done = [] {
    MOBase::log::createDefault({"gmm", MOBase::log::Debug, "%v", false, {}});
    MOBase::log::getDefault().setCallback([](MOBase::log::Entry entry) {
      auto &logger = engine::Logger::instance();
      const std::string text = "[plugin] " + entry.message;
      switch (entry.level) {
      case MOBase::log::Error:
        logger.error(text);
        break;
      case MOBase::log::Warning:
        logger.warn(text);
        break;
      default:  // plugins' info is detail to GMM
        logger.debug(text);
      }
    });
    return true;
  }();
  static_cast<void>(done);
}

}  // namespace

Host::Host(Backend &backend) : organizer(backend), installation(backend) {
  forward_plugin_log();
}

std::optional<Result> Host::load(PluginLoader &loader, const std::string &path) {
  const QString file = QString::fromStdString(path);
  auto qt            = std::make_unique<QPluginLoader>(file);
  // Reads the embedded metadata without running any plugin code.
  if (qt->metaData().value("IID").toString().isEmpty())
    return std::nullopt;

  using Stamp = unsigned (*)();
  if (auto stamp = reinterpret_cast<Stamp>(QLibrary::resolve(file, "gmm_uibase_api"));
      stamp && stamp() > GMM_UIBASE_API) {
    return Result{false, "Built for plugin API " + std::to_string(stamp()) +
                             ", this GameModManager has " +
                             std::to_string(GMM_UIBASE_API) + ". Update GameModManager."};
  }

  QObject *object = qt->instance();
  if (!object)
    return Result{false, str(qt->errorString())};
  loaders_.push_back(std::move(qt));  // never unloaded: plugins hand out objects
  return add(loader, object, path);
}

Result Host::add(PluginLoader &loader, QObject *object, const std::string &path) {
  auto *plugin = qobject_cast<MOBase::IPlugin *>(object);
  if (!plugin)
    return {false, "Not a plugin: it does not implement IPlugin"};
  if (organizer.loaded.contains(plugin->name()))
    return {false, "A plugin called " + str(plugin->name()) + " is already loaded"};
  auto *game = qobject_cast<MOBase::IPluginGame *>(object);

  engine::PluginInfo info;
  info.path              = path;
  info.game_id           = std::filesystem::path(path).stem().string();
  info.game_display_name = info.game_id;
  info.abi_version       = GMM_UIBASE_API;
  info.loaded            = true;

  if (game) {
    QList<MOBase::gmm::GameBuild> builds;
    if (const auto *declared = qobject_cast<MOBase::gmm::IGameBuilds *>(object))
      builds = declared->gameBuilds();
    bool runnable = builds.isEmpty();  // undeclared = a Windows build
    for (const auto &b : builds) {
      info.builds.push_back({platform_name(b.platform), str(b.variant),
                             strings(b.versions), str(b.executable)});
      runnable = runnable || runs_here(b.platform);
    }
    if (!runnable)
      return {false, "Only supports builds of the game for another platform"};
  }

  if (!plugin->init(&organizer))
    return {false, "The plugin's init() failed"};
  organizer.loaded.emplace(plugin->name(), plugin);
  objects_.push_back(object);
  setUp(object);

  if (game) {
    register_game(loader, info, object, *game);
    organizer.games.emplace(game->gameName(), game);
    gamesById_.emplace(info.game_id, game);
    loader.add_loaded_plugin(std::move(info));
  }
  if (auto *checks = qobject_cast<MOBase::IPluginDiagnose *>(object)) {
    // a game plugin's problems show for its game, anything else's always
    engine::DiagnoseRegistry::instance().register_leased(
        game ? str(game->gameShortName()) : std::string(), &diagnose, checks, path);
  }
  loader.set_game_activation(
      [this](const std::string &id, const std::filesystem::path &dir,
             const std::filesystem::path &prefix) { activateGame(id, dir, prefix); });

  if (auto *proxy = qobject_cast<MOBase::IPluginProxy *>(object)) {
    const QDir folder = QFileInfo(QString::fromStdString(path)).dir();
    for (const auto &identifier : proxy->pluginList(folder)) {
      for (QObject *child : proxy->load(identifier)) {
        Result result{false, {}};
        try {
          result = add(loader, child, str(identifier));
        } catch (const std::exception &error) {
          result.detail = error.what();
        }
        if (!result.loaded)
          engine::Logger::instance().warn("Plugin not loaded: " + str(identifier) +
                                          " - " + result.detail);
      }
    }
  }
  return {true, "Loaded plugin API " + std::to_string(GMM_UIBASE_API)};
}

void Host::setUp(QObject *object) {
  if (auto *installer = qobject_cast<MOBase::IPluginInstaller *>(object))
    installer->setInstallationManager(&installation);
  if (!window_)
    return;
  if (auto *tool = qobject_cast<MOBase::IPluginTool *>(object))
    tool->setParentWidget(window_);
  if (auto *installer = qobject_cast<MOBase::IPluginInstaller *>(object))
    installer->setParentWidget(window_);
  if (auto *page = qobject_cast<MOBase::IPluginModPage *>(object))
    page->setParentWidget(window_);
  if (auto *proxy = qobject_cast<MOBase::IPluginProxy *>(object))
    proxy->setParentWidget(window_);
}

QList<MOBase::IPlugin *> Host::plugins() {
  QList<MOBase::IPlugin *> out;
  for (QObject *object : objects_)
    if (auto *plugin = qobject_cast<MOBase::IPlugin *>(object))
      out << plugin;
  return out;
}

std::vector<std::pair<std::string, QString>> Host::games() const {
  std::vector<std::pair<std::string, QString>> out;
  for (const auto &[id, game] : gamesById_)
    out.emplace_back(id, game->gameShortName());
  return out;
}

QString Host::nexusDomain(const QString &game) const {
  for (const auto &[id, plugin] : gamesById_)
    for (const auto &name : {plugin->gameShortName(), plugin->gameName()})
      if (name.compare(game, Qt::CaseInsensitive) == 0 &&
          !plugin->gameNexusName().isEmpty())
        return plugin->gameNexusName();
  return game.toLower();
}

void Host::userInterfaceInitialized(QMainWindow *window) {
  window_ = window;
  for (QObject *object : objects_)
    setUp(object);
  organizer.userInterfaceInitialized(window);
}

void Host::activateGame(const std::string &id, const std::filesystem::path &dir,
                        const std::filesystem::path &prefix) {
  const auto found = gamesById_.find(id);
  if (found == gamesById_.end()) {
    MOBase::gmm::setWinePrefix(QString());
    organizer.currentGameName.clear();
    return;
  }
  MOBase::gmm::setWinePrefix(QString::fromStdString(prefix.string()));
  found->second->setGamePath(QString::fromStdString(dir.string()));
  organizer.currentGameName = found->second->gameName();
  registerGameFeatures(*this, *found->second, id);
}

QStringList Host::problems(MOBase::IPlugin &plugin) {
  QStringList out;
  for (const auto &requirement : plugin.requirements())
    if (const auto problem = requirement->check(&organizer))
      out << problem->shortDescription();
  return out;
}

bool Host::active(MOBase::IPlugin &plugin) {
  return organizer.enabled(plugin) && problems(plugin).isEmpty();
}

template <class T> QList<T *> Host::activeOfKind() {
  QList<T *> out;
  for (QObject *object : objects_)
    if (auto *wanted = qobject_cast<T *>(object))
      if (active(*qobject_cast<MOBase::IPlugin *>(object)))
        out << wanted;
  return out;
}

QList<MOBase::IPluginTool *> Host::tools() {
  return activeOfKind<MOBase::IPluginTool>();
}

QList<MOBase::IPluginModPage *> Host::modPages() {
  return activeOfKind<MOBase::IPluginModPage>();
}

QList<MOBase::IPluginPreview *> Host::previewers(const QString &fileName) {
  const QString ext = QFileInfo(fileName).suffix().toLower();
  QList<MOBase::IPluginPreview *> out;
  for (auto *preview : activeOfKind<MOBase::IPluginPreview>())
    for (const auto &supported : preview->supportedExtensions())
      if (supported.compare(ext, Qt::CaseInsensitive) == 0) {
        out << preview;
        break;
      }
  return out;
}

MappingType Host::fileMappings() {
  MappingType out;
  for (auto *mapper : activeOfKind<MOBase::IPluginFileMapper>()) {
    const auto mappings = mapper->mappings();
    out.insert(out.end(), mappings.begin(), mappings.end());
  }
  return out;
}

MOBase::IPluginInstaller::EInstallResult
Host::install(MOBase::GuessedValue<QString> &name,
              std::shared_ptr<MOBase::IFileTree> &tree, const QString &archive,
              const QString &game, QString &version, int &nexusId,
              bool reinstallation) {
  using Installer = MOBase::IPluginInstaller;
  auto installers = activeOfKind<Installer>();
  std::stable_sort(installers.begin(), installers.end(),
                   [](Installer *a, Installer *b) {
                     return a->priority() > b->priority();
                   });
  MOBase::IModInterface *current = organizer.mods.mod(name);
  for (auto *installer : installers)
    installer->onInstallationStart(archive, reinstallation, current);

  auto result = Installer::RESULT_NOTATTEMPTED;
  for (auto *installer : installers) {
    if (auto *simple = dynamic_cast<MOBase::IPluginInstallerSimple *>(installer)) {
      if (tree && simple->isArchiveSupported(tree))
        result = simple->install(name, tree, version, nexusId);
    } else if (auto *custom =
                   dynamic_cast<MOBase::IPluginInstallerCustom *>(installer)) {
      if (custom->isArchiveSupported(archive))
        result = custom->install(name, game, archive, version, nexusId);
    }
    if (result != Installer::RESULT_NOTATTEMPTED)
      break;
  }
  for (auto *installer : installers)
    installer->onInstallationEnd(result, organizer.mods.mod(name));
  return result;
}

}  // namespace plugin_v3
