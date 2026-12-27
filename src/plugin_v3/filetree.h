// IFileTree over folders on disk.
#pragma once

#include <QStringList>

#include <uibase/ifiletree.h>

#include <memory>

namespace plugin_v3 {

// One tree for several folders, later ones winning, as the game would see them.
// Names match case-insensitively. Read lazily.
std::shared_ptr<MOBase::IFileTree> makeDiskTree(const QStringList &roots);

}  // namespace plugin_v3
