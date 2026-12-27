#include <QDir>
#include <QFileInfo>
#include <uibase/gmm/wineprefix.h>

namespace MOBase::gmm
{
namespace
{
  QString g_prefix;

  // follow existing entries whatever their case, as Windows would
  QString descend(QString base, const QString& relative)
  {
    for (const QString& part : relative.split('/', Qt::SkipEmptyParts)) {
      QString next = part;
      if (!QFileInfo::exists(base + "/" + part))
        for (const QString& entry :
             QDir(base).entryList(QDir::AllEntries | QDir::NoDotAndDotDot))
          if (entry.compare(part, Qt::CaseInsensitive) == 0) {
            next = entry;
            break;
          }
      base += "/" + next;
    }
    return base;
  }

  // same choice as GMM's platform layer: steamuser, else the first real user
  QString userDir()
  {
    const QString users = g_prefix + "/drive_c/users";
    if (QFileInfo(users + "/steamuser").isDir())
      return users + "/steamuser";
    for (const QString& name :
         QDir(users).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name))
      if (name != "Public" && name != "Default" && name != "Default User" &&
          name != "All Users")
        return users + "/" + name;
    return users + "/steamuser";  // prefix not populated yet
  }
}  // namespace

void setWinePrefix(const QString& prefix)
{
  QString p = prefix.isEmpty() ? QString() : QDir::cleanPath(prefix);
  if (!p.isEmpty() && !QFileInfo(p + "/drive_c").isDir() &&
      QFileInfo(p + "/pfx").isDir())
    p += "/pfx";
  g_prefix = p;
}

QString winePrefix()
{
  return g_prefix;
}

QString windowsFolder(const QString& name)
{
  if (g_prefix.isEmpty())
    return {};
  struct Entry {
    const char* name;
    bool user;  // under the user's profile, else under drive_c
    const char* path;
  };
  static const Entry table[] = {
      {"Profile", true, ""},
      {"Documents", true, "Documents"},
      {"Desktop", true, "Desktop"},
      {"Downloads", true, "Downloads"},
      {"Music", true, "Music"},
      {"Pictures", true, "Pictures"},
      {"Videos", true, "Videos"},
      {"SavedGames", true, "Saved Games"},
      {"RoamingAppData", true, "AppData/Roaming"},
      {"LocalAppData", true, "AppData/Local"},
      {"LocalAppDataLow", true, "AppData/LocalLow"},
      {"StartMenu", true, "AppData/Roaming/Microsoft/Windows/Start Menu"},
      {"ProgramData", false, "ProgramData"},
      {"ProgramFiles", false, "Program Files"},
      {"ProgramFilesX86", false, "Program Files (x86)"},
      {"Public", false, "users/Public"},
      {"PublicDocuments", false, "users/Public/Documents"},
      {"Windows", false, "windows"},
      {"Fonts", false, "windows/Fonts"},
  };
  for (const Entry& e : table)
    if (name == e.name)
      return descend(e.user ? userDir() : g_prefix + "/drive_c", e.path);
  return {};
}
}  // namespace MOBase::gmm
