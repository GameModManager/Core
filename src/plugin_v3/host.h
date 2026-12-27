// Hosts v3 plugins: Qt plugins built against uibase (MO2's plugin interface).
#pragma once

#include "engine/plugin_host/plugin_loader.h"

namespace plugin_v3 {

// Install with PluginLoader::set_foreign_loader().
std::optional<engine::PluginLoader::ForeignResult> load(engine::PluginLoader &loader,
                                                        const std::string &path);

}  // namespace plugin_v3
