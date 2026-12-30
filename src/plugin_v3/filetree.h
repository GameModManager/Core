// IFileTree over folders on disk.
#pragma once

#include <QHash>
#include <QStringList>

#include <uibase/game_features/moddatachecker.h>
#include <uibase/ifiletree.h>

#include <memory>

namespace plugin_v3 {

// One tree for several folders, later ones winning, as the game would see them.
// Names match case-insensitively. Read lazily.
std::shared_ptr<MOBase::IFileTree> makeDiskTree(const QStringList &roots);

// MO2's quick-install rule with a game's ModDataChecker: the part of an archive
// that is the mod's data, when it is not the archive as it stands. Null when GMM
// should decide: already valid, nothing recognised, or a FOMOD installer.
std::shared_ptr<MOBase::IFileTree>
findDataRoot(std::shared_ptr<MOBase::IFileTree> tree,
             const MOBase::ModDataChecker &checker);

// Writes a (possibly rearranged) disk tree out under destination. `created`
// maps tree paths to files an installer wrote with createFile(). False when an
// entry has no content or a copy fails.
bool writeTree(const MOBase::IFileTree &tree, const QString &destination,
               const QHash<const MOBase::FileTreeEntry *, QString> &created);

}  // namespace plugin_v3
