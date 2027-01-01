// v3 plugins that extend GMM's own registries: animation formats, mod sorters
// and categories.
#include <algorithm>
#include <filesystem>
#include <memory>

#include <uibase/gmm/animation.h>
#include <uibase/gmm/archives.h>
#include <uibase/gmm/categories.h>
#include <uibase/gmm/sorting.h>
#include <uibase/iplugin.h>
#include <uibase/iplugingame.h>
#include <uibase/game_features/dataarchives.h>
#include <uibase/game_features/gameplugins.h>
#include <uibase/game_features/igamefeatures.h>
#include <uibase/game_features/localsavegames.h>
#include <uibase/game_features/scriptextender.h>
#include <uibase/game_features/unmanagedmods.h>

#include "engine/log/logger.h"
#include "engine/game/registry/game_features/game_feature.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/plugin_host/category_factory.h"
#include "engine/sort/sorter/registry.h"
#include "plugin_v3/extensions.h"
#include "plugin_v3/host.h"

namespace plugin_v3 {

namespace {

  using Feature = engine::AnimationParserFeature;

  std::vector<Feature::Frame> toFrames(const QList<MOBase::gmm::AnimationFrame> &in) {
    std::vector<Feature::Frame> out;
    for (const auto &frame : in) {
      Feature::Frame f;
      f.delay_ms = frame.delayMs;
      for (const auto &layer : frame.layers) {
        const QImage image = layer.image.convertToFormat(QImage::Format_RGBA8888);
        if (image.isNull())
          continue;
        Feature::LayerItem item;
        item.x      = static_cast<float>(layer.position.x());
        item.y      = static_cast<float>(layer.position.y());
        item.width  = image.width();
        item.height = image.height();
        for (int row = 0; row < image.height(); ++row) {
          const uchar *line = image.constScanLine(row);
          item.rgba_pixels.insert(item.rgba_pixels.end(), line,
                                  line + image.width() * 4);
        }
        f.layers.push_back(std::move(item));
      }
      out.push_back(std::move(f));
    }
    return out;
  }

  Feature::AnimationData toData(const MOBase::gmm::Animation &in) {
    Feature::AnimationData out;
    out.fps = in.fps;
    for (const auto &state : in.states) {
      Feature::AnimationState s;
      s.name          = state.name.toStdString();
      s.frames        = toFrames(state.frames);
      s.canvas_width  = state.canvasWidth;
      s.canvas_height = state.canvasHeight;
      out.states.push_back(std::move(s));
    }
    out.frames        = out.states.front().frames;
    out.canvas_width  = out.states.front().canvas_width;
    out.canvas_height = out.states.front().canvas_height;
    return out;
  }

  class Sorter : public engine::Sorter::Interface {
  public:
    Sorter(Host &host, MOBase::IPlugin &owner, MOBase::gmm::IModSorter *plugin)
        : host_(host), owner_(owner), plugin_(plugin),
          name_(plugin->sorterName().toStdString()) {}

    engine::Sorter::Result
    sort(const std::vector<engine::Sorter::ModInfo> &mods) const override {
      QList<MOBase::gmm::SortableMod> in;
      for (const auto &m : mods) {
        QStringList tags;
        for (const auto &t : m.tags)
          tags << QString::fromStdString(t);
        in.push_back({QString::fromStdString(m.folder_name),
                      QString::fromStdString(m.display_name), m.workshop_id, tags});
      }
      engine::Sorter::Result out;
      if (!host_.active(owner_)) {  // switched off: leave the order alone
        for (const auto &m : mods)
          out.sorted_folders.push_back(m.folder_name);
        return out;
      }
      const auto result = plugin_->sortMods(in);
      for (const auto &name : result.order)
        out.sorted_folders.push_back(name.toStdString());
      for (const auto &note : result.notes)
        out.tags.push_back({note.mod.toStdString(), note.type.toStdString(),
                            note.message.toStdString()});
      return out;
    }

    const char *name() const override { return name_.c_str(); }

  private:
    Host &host_;
    MOBase::IPlugin &owner_;
    MOBase::gmm::IModSorter *plugin_;
    std::string name_;
  };

  // Where MO2's Bethesda plugins put sLocalSavePath: the *custom.ini if the game
  // has one, else its first INI.
  std::string savesIni(const MOBase::IPluginGame &game) {
    const QStringList inis = game.iniFiles();
    for (const auto &ini : inis)
      if (ini.contains(u"custom", Qt::CaseInsensitive))
        return ini.toStdString();
    return inis.isEmpty() ? std::string() : inis.first().toStdString();
  }

}  // namespace

void registerGameFeatures(Host &host, MOBase::IPluginGame &game,
                          const std::string &id) {
  namespace features = engine::Game::Features;
  auto &registry     = features::Registry::instance();
  auto *mine         = host.organizer.gameFeatures();
  registry.clear_owner(mine);

  const std::string ini = savesIni(game);
  if (mine->gameFeature<MOBase::LocalSavegames>() && !ini.empty())
    registry.register_feature(
        id, engine::LocalSavegamesFeature::type_key(), 5,
        std::make_shared<engine::LocalSavegamesFeature>("Saves", ini), "plugin-v3",
        mine);

  const auto archives = mine->gameFeature<MOBase::DataArchives>();
  if (const auto *list = dynamic_cast<const MOBase::gmm::IArchiveListKey *>(
          archives.get())) {
    std::vector<std::string> vanilla;
    for (const auto &name : archives->vanillaArchives())
      vanilla.push_back(name.toStdString());
    registry.register_feature(
        id, engine::DataArchivesFeature::type_key(), 5,
        std::make_shared<engine::DataArchivesFeature>(
            std::move(vanilla), list->archiveListSection().toStdString(),
            list->archiveListKey().toStdString(),
            list->archiveListIni().toStdString()),
        "plugin-v3", mine);
  }

  if (const auto unmanaged = mine->gameFeature<MOBase::UnmanagedMods>()) {
    std::vector<std::string> mods;
    for (const auto &mod : unmanaged->mods(false))
      mods.push_back(mod.toStdString());
    registry.register_feature(
        id, engine::UnmanagedModsFeature::type_key(), 5,
        std::make_shared<engine::UnmanagedModsFeature>(std::move(mods)), "plugin-v3",
        mine);
  }

  if (const auto extender = mine->gameFeature<MOBase::ScriptExtender>()) {
    auto probe = [extender]() {
      engine::ScriptExtenderFeature::Status st;
      st.installed   = extender->isInstalled();
      st.loader_path = extender->loaderPath().toStdString();
      st.version     = extender->getExtenderVersion().toStdString();
      st.arch        = static_cast<std::uint16_t>(extender->getArch());
      return st;
    };
    registry.register_feature(
        id, engine::ScriptExtenderFeature::type_key(), 5,
        std::make_shared<engine::ScriptExtenderFeature>(
            extender->BinaryName().toStdString(),
            extender->PluginPath().toStdString(),
            extender->loaderName().toStdString(),
            extender->savegameExtension().toStdString(), std::move(probe)),
        "plugin-v3", mine);
  }
}

QStringList registerExtensions(Host &host) {
  namespace features = engine::Game::Features;
  QStringList extensions;
  const auto parsers = host.interfaces<MOBase::gmm::IAnimationParser>();
  if (!parsers.isEmpty()) {
    auto &registry = features::Registry::instance();
    // The registry resolves one parser, so ours passes other files on.
    const auto previous = registry.resolve_feature<Feature>("");
    for (const auto &[object, parser] : parsers)
      for (const auto &extension : parser->animationExtensions())
        if (!extensions.contains(extension.toLower()))
          extensions << extension.toLower();
    auto combined = std::make_shared<Feature>(
        [host = &host, parsers, previous](
            const std::string &file,
            const std::string &baseDir) -> std::optional<Feature::AnimationData> {
          const QString path = QString::fromStdString(file);
          for (const auto &[object, parser] : parsers) {
            auto *plugin = qobject_cast<MOBase::IPlugin *>(object);
            if (!plugin || !host->active(*plugin))
              continue;
            for (const auto &extension : parser->animationExtensions()) {
              if (!path.endsWith(u'.' + extension, Qt::CaseInsensitive))
                continue;
              const auto animation =
                  parser->parseAnimation(path, QString::fromStdString(baseDir));
              if (!animation.states.isEmpty())
                return toData(animation);
            }
          }
          return previous ? previous->parse(file, baseDir) : std::nullopt;
        });
    registry.register_feature("", "animation_parser", 1000, std::move(combined),
                              "plugin-v3");
  }

  const auto sorters    = host.interfaces<MOBase::gmm::IModSorter>();
  const auto categories = host.interfaces<MOBase::gmm::ICategorySource>();
  for (const auto &[gameId, shortName] : host.games()) {
    for (const auto &[object, sorter] : sorters)
      if (auto *owner = qobject_cast<MOBase::IPlugin *>(object);
          owner && sorter->sortsGame(shortName))
        engine::Sorter::Registry::instance().register_provider(
            gameId, std::make_unique<Sorter>(host, *owner, sorter), &host);
    for (const auto &[object, source] : categories) {
      auto *owner = qobject_cast<MOBase::IPlugin *>(object);
      if (!owner || !host.active(*owner))
        continue;
      std::vector<int> ids, parents;
      std::vector<std::string> names;
      for (const auto &c : source->categories(shortName)) {
        ids.push_back(c.id);
        parents.push_back(c.parentId);
        names.push_back(c.name.toStdString());
      }
      std::vector<const char *> raw;
      for (const auto &n : names)
        raw.push_back(n.c_str());
      if (!ids.empty())
        engine::Category::Factory::instance().merge(gameId, ids.data(), raw.data(),
                                                    parents.data(), ids.size());
    }
  }
  return extensions;
}

bool commit_game_plugins(Host &host, const engine::PluginDb::LaunchOrder &order,
                         std::string &error) {
  auto gamePlugins =
      host.organizer.gameFeatures()->gameFeature<MOBase::GamePlugins>();
  if (!gamePlugins)
    return order.commit(error);

  namespace fs = std::filesystem;
  const auto fail = [&error](const std::string &reason) {
    error = reason;
    return false;
  };
  const fs::path profile_dir = order.profiles_dir / order.profile;
  std::error_code ec;
  fs::create_directories(profile_dir, ec);
  if (ec)
    return fail("Cannot create " + profile_dir.string() + ": " + ec.message());
  if (order.first_run) {
    if (!order.db.save_profile(order.profiles_dir, order.profile))
      return fail("Cannot save the plugin profile in " + profile_dir.string() +
                  ". Check write permissions and free space, then retry.");
  } else if (!order.db.write_load_order_txt(profile_dir / "loadorder.txt")) {
    return fail("Cannot write " + (profile_dir / "loadorder.txt").string() +
                ". Check the path, write permissions and free space, then retry.");
  }
  const fs::path profile_txt = profile_dir / "plugins.txt";
  if (!order.db.write_game_plugins_txt(profile_txt))
    return fail("Cannot write " + profile_txt.string() +
                ". Check the path, write permissions and free space, then retry.");

  auto *list = host.organizer.pluginList();
  gamePlugins->readPluginLists(list);
  gamePlugins->writePluginLists(list);

  const auto out = order.bind_source.empty() ? order.target : order.bind_source;
  if (!out.empty()) {
    fs::create_directories(out.parent_path(), ec);
    if (ec)
      return fail("Cannot create " + out.parent_path().string() + ": " +
                  ec.message());
    fs::copy_file(profile_txt, out, fs::copy_options::overwrite_existing, ec);
    if (ec)
      return fail("Cannot deploy " + profile_txt.string() + " to " + out.string() +
                  ": " + ec.message());
    engine::Logger::instance().debug("v3 GamePlugins: wrote " + out.string());
  }
  return true;
}

}  // namespace plugin_v3
