#pragma once

#include <QStringList>

#include <string>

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

}  // namespace plugin_v3
