// v3 plugins that extend GMM's own registries: animation formats, mod sorters
// and categories.
#include <algorithm>
#include <memory>

#include <uibase/gmm/animation.h>
#include <uibase/gmm/categories.h>
#include <uibase/gmm/sorting.h>
#include <uibase/iplugin.h>
#include <uibase/iplugingame.h>
#include <uibase/game_features/igamefeatures.h>
#include <uibase/game_features/localsavegames.h>
#include <uibase/game_features/unmanagedmods.h>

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

  if (const auto unmanaged = mine->gameFeature<MOBase::UnmanagedMods>()) {
    std::vector<std::string> mods;
    for (const auto &mod : unmanaged->mods(false))
      mods.push_back(mod.toStdString());
    registry.register_feature(
        id, engine::UnmanagedModsFeature::type_key(), 5,
        std::make_shared<engine::UnmanagedModsFeature>(std::move(mods)), "plugin-v3",
        mine);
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

}  // namespace plugin_v3
