// Linux replacement for registry.cpp (WritePrivateProfileString semantics).
#include "registry.h"
#include <QFile>
#include <QSaveFile>
#include <QString>

namespace MOBase
{
bool WriteRegistryValue(LPCWSTR appName, LPCWSTR keyName, LPCWSTR value,
                        LPCWSTR fileName)
{
  const QString path = QString::fromWCharArray(fileName);
  const QString section = "[" + QString::fromWCharArray(appName) + "]";
  const QString key = QString::fromWCharArray(keyName);
  QStringList lines;
  QFile in(path);
  if (in.exists()) {
    if (!in.open(QIODevice::ReadOnly))
      return false;
    lines = QString::fromUtf8(in.readAll()).split('\n');
    in.close();
    if (!lines.isEmpty() && lines.last().isEmpty())
      lines.removeLast();
  }
  const QString eol = lines.isEmpty() || lines[0].endsWith('\r') ? "\r" : "";
  const QString entry = key + "=" + QString::fromWCharArray(value) + eol;

  qsizetype at = -1;
  for (qsizetype i = 0; i < lines.size(); ++i)
    if (lines[i].trimmed().compare(section, Qt::CaseInsensitive) == 0) {
      at = i;
      break;
    }
  if (at < 0) {
    lines << section + eol << entry;
  } else {
    qsizetype i = at + 1;
    for (; i < lines.size() && !lines[i].trimmed().startsWith('['); ++i)
      if (lines[i].section('=', 0, 0).trimmed().compare(key, Qt::CaseInsensitive) == 0) {
        lines[i] = entry;
        break;
      }
    if (i == lines.size() || lines[i].trimmed().startsWith('['))
      lines.insert(at + 1, entry);
  }
  QSaveFile out(path);
  if (!out.open(QIODevice::WriteOnly))
    return false;
  out.write((lines.join('\n') + "\n").toUtf8());
  return out.commit();
}
}  // namespace MOBase
