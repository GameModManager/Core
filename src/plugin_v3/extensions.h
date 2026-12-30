#pragma once

#include <QStringList>

namespace plugin_v3 {

class Host;

// Hands the loaded plugins' animation parsers, mod sorters and categories to
// the engine. Returns the animation suffixes, without the dot, for the previews.
QStringList registerExtensions(Host &host);

}  // namespace plugin_v3
