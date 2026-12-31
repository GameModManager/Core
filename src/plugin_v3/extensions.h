#pragma once

#include <QStringList>

#include <functional>
#include <string>

#include "engine/game/esp/plugin_database.h"


namespace MOBase {
class IPluginGame;
}

namespace plugin_v3 {

class Host;

// Hands the features GMM acts on (local saves, unmanaged mods) to the engine.
// Run when a plugin's game becomes the managed one.
void registerGameFeatures(Host &host, MOBase::IPluginGame &game, const std::string &id);

// Hands the loaded plugins' animation parsers, mod sorters and categories to
// the engine. Returns the animation suffixes, without the dot, for the previews.
QStringList registerExtensions(Host &host);

// Commit the launch's plugin list through a v3 GamePlugins feature when the
// active game registers one: profile first, then deploy the plugin's output to
// the game's Plugins.txt target (or its bind source). Falls back to the
// built-in LaunchOrder::commit when no GamePlugins is registered.
// Run on the GUI thread. Returns false with `error` set on failure.
bool commit_game_plugins(Host &host, const engine::PluginDb::LaunchOrder &order,
                         std::string &error);

}  // namespace plugin_v3
