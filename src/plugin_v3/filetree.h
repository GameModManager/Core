// IFileTree over folders on disk.
#pragma once

#include <QMap>
#include <QStringList>

#include <uibase/ifiletree.h>

#include <memory>

namespace plugin_v3 {

// One tree for several folders, later ones winning, as the game would see them.
// Names match case-insensitively. Read lazily.
std::shared_ptr<MOBase::IFileTree> makeDiskTree(const QStringList &roots);

// Writes a (possibly rearranged) disk tree out under destination. `created`
// maps tree paths to files an installer wrote with createFile(). False when an
// entry has no content or a copy fails.
bool writeTree(const MOBase::IFileTree &tree, const QString &destination,
               const QMap<QString, QString> &created);

}  // namespace plugin_v3
