// Linux replacement for registry.cpp (WritePrivateProfileString semantics).
// Works on bytes: game INIs are often not UTF-8 and must not be re-encoded.
#include "registry.h"
#include <QByteArrayList>
#include <QFile>
#include <QSaveFile>
#include <QString>

namespace MOBase
{
namespace
{
  bool isHeader(const QByteArray& line) { return line.trimmed().startsWith('['); }
  bool sameName(const QByteArray& a, const QByteArray& b)
  {
    return a.trimmed().compare(b, Qt::CaseInsensitive) == 0;
  }
}  // namespace

bool WriteRegistryValue(LPCWSTR appName, LPCWSTR keyName, LPCWSTR value,
                        LPCWSTR fileName)
{
  if (!appName || !fileName)
    return false;
  const QString path       = QString::fromWCharArray(fileName);
  const QByteArray section = "[" + QString::fromWCharArray(appName).toUtf8() + "]";

  QByteArray data, bom;
  QFile in(path);
  if (in.exists()) {
    if (!in.open(QIODevice::ReadOnly) || !in.permissions().testFlag(QFile::WriteOwner))
      return false;
    data = in.readAll();
    in.close();
  }
  if (data.startsWith("\xFF\xFE") || data.startsWith("\xFE\xFF"))
    return false;  // UTF-16: refuse rather than corrupt
  if (data.startsWith("\xEF\xBB\xBF")) {
    bom  = data.left(3);
    data = data.mid(3);
  }

  const QByteArray eol = data.isEmpty() || data.contains("\r\n") ? "\r\n" : "\n";
  QByteArrayList lines = data.split('\n');
  if (!lines.isEmpty() && lines.last().isEmpty())
    lines.removeLast();
  for (QByteArray& line : lines)
    if (line.endsWith('\r'))
      line.chop(1);

  qsizetype begin = -1;
  for (qsizetype i = 0; i < lines.size() && begin < 0; ++i)
    if (sameName(lines[i], section))
      begin = i;
  qsizetype end = begin + 1;
  while (begin >= 0 && end < lines.size() && !isHeader(lines[end]))
    ++end;

  if (!keyName) {  // delete the section
    if (begin < 0)
      return true;
    lines.remove(begin, end - begin);
  } else {
    const QByteArray key = QString::fromWCharArray(keyName).toUtf8();
    qsizetype found      = -1;
    for (qsizetype i = begin + 1; begin >= 0 && i < end && found < 0; ++i) {
      const qsizetype eq = lines[i].indexOf('=');
      if (eq >= 0 && sameName(lines[i].left(eq), key))
        found = i;
    }
    if (!value) {  // delete the key
      if (found < 0)
        return true;
      lines.removeAt(found);
    } else {
      const QByteArray entry = key + "=" + QString::fromWCharArray(value).toUtf8();
      if (found >= 0) {
        lines[found] = entry;
      } else if (begin < 0) {
        lines << section << entry;
      } else {
        qsizetype at = end;
        while (at > begin + 1 && lines[at - 1].trimmed().isEmpty())
          --at;
        lines.insert(at, entry);
      }
    }
  }

  QByteArray result = bom;
  for (const QByteArray& line : lines)
    result += line + eol;
  QSaveFile out(path);
  if (!out.open(QIODevice::WriteOnly))
    return false;
  out.write(result);
  return out.commit();
}
}  // namespace MOBase
