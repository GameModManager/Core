#pragma once

#include <QString>
#include <QStringList>

namespace ui::preview {

// Suffixes (without the dot) the previews play as animations. UI thread only.
inline QStringList &animation_extensions() {
  static QStringList extensions = {QStringLiteral("anm2")};
  return extensions;
}

inline bool is_animation_file(const QString &path) {
  for (const auto &extension : animation_extensions())
    if (path.endsWith(u'.' + extension, Qt::CaseInsensitive))
      return true;
  return false;
}

}  // namespace ui::preview
