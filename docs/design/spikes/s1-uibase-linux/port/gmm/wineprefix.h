#pragma once
// GMM addition (Linux/macOS): where Windows locations of the current game live.
#include <QString>
#include <uibase/dllimport.h>

namespace MOBase::gmm
{
// Proton/Wine prefix of the managed game: the folder holding drive_c, or its
// parent holding pfx/. Empty for a native game. GMM sets it on instance change.
QDLLEXPORT void setWinePrefix(const QString& prefix);
QDLLEXPORT QString winePrefix();  // normalised to the folder holding drive_c

// Host path of a Windows folder by KNOWNFOLDERID name ("Documents",
// "LocalAppData", ...). Empty without a prefix or for an unmapped name.
QDLLEXPORT QString windowsFolder(const QString& name);
}  // namespace MOBase::gmm
