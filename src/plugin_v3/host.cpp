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

#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>

#include "engine/plugin_host/diagnose_registry.h"
#include "gmm_abi_v2.h"
#include "organizer_stubs.h"

namespace plugin_v3 {
namespace {

using engine::PluginLoader;
using Result = PluginLoader::ForeignResult;

// The IOrganizer plugins receive. What is not overridden warns and returns
// nothing; see the generated organizer_stubs.h.
class Organizer : public UnimplementedIOrganizer {
public:
  MOBase::IPluginGame const *managedGame() const override { return game_; }
  MOBase::IPluginGame const *game_ = nullptr;
};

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
  for (const auto &exe : game.executables())
    executables << exe.binary().fileName();
  if (!game.binaryName().isEmpty() && !executables.contains(game.binaryName()))
    executables.prepend(game.binaryName());
  put("executables", executables.join(','));

  // dataDirectory() is only meaningful with a game path set
  const QString placeholder = QDir::temp().filePath("gmm-no-game");
  game.setGamePath(placeholder);
  const auto data = QDir(placeholder).relativeFilePath(game.dataDirectory().absolutePath());
  game.setGamePath(QString());
  if (data != "." && !data.startsWith(".."))
    put("mods_subpath", data);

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

  if (auto *checks = qobject_cast<MOBase::IPluginDiagnose *>(object))
    engine::DiagnoseRegistry::instance().register_leased(id, &diagnose, checks, info.path);

  if (const auto *reader = qobject_cast<MOBase::gmm::ISaveReader *>(object)) {
    sink.save_parser_register(
        id,
        [reader](const std::filesystem::path &path, const std::string &game_id) {
          return read_save(*reader, path, game_id);
        },
        0, nullptr);
  }
}

}  // namespace

std::optional<Result> load(PluginLoader &loader, const std::string &path) {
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
  auto *plugin = qobject_cast<MOBase::IPlugin *>(object);
  auto *game   = qobject_cast<MOBase::IPluginGame *>(object);
  if (!plugin || !game)
    return Result{false, "Only game plugins can be loaded so far"};

  engine::PluginInfo info;
  info.path              = path;
  info.game_id           = std::filesystem::path(path).stem().string();
  info.game_display_name = info.game_id;
  info.abi_version       = GMM_UIBASE_API;
  info.loaded            = true;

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
    return Result{false, "Only supports builds of the game for another platform"};

  // Plugins keep this pointer and objects for the whole run; never unloaded.
  static std::vector<std::unique_ptr<QPluginLoader>> loaders;
  static std::vector<std::unique_ptr<Organizer>> organizers;
  auto organizer = std::make_unique<Organizer>();
  if (!plugin->init(organizer.get()))
    return Result{false, "The plugin's init() failed"};
  organizer->game_ = game;

  register_game(loader, info, object, *game);
  static std::map<std::string, MOBase::IPluginGame *> games;
  games.emplace(info.game_id, game);
  loader.set_game_activation([](const std::string &id,
                                const std::filesystem::path &dir,
                                const std::filesystem::path &prefix) {
    const auto found = games.find(id);
    MOBase::gmm::setWinePrefix(found == games.end()
                                   ? QString()
                                   : QString::fromStdString(prefix.string()));
    if (found != games.end())
      found->second->setGamePath(QString::fromStdString(dir.string()));
  });
  loader.add_loaded_plugin(std::move(info));
  organizers.push_back(std::move(organizer));
  loaders.push_back(std::move(qt));
  return Result{true, "Loaded plugin API " + std::to_string(GMM_UIBASE_API)};
}

}  // namespace plugin_v3
