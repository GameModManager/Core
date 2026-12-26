// Linux implementations of the Win32-backed parts of uibase/utility.h.
// A process "HANDLE" here carries the child pid.
#include "utility.h"
#include "log.h"
#include <QDesktopServices>
#include <QFileIconProvider>
#include <QProcess>
#include <QStandardPaths>
#include <cerrno>
#include <cstring>

namespace MOBase
{
namespace
{
  bool removePath(const QString& path, bool recycle)
  {
    if (recycle)
      return QFile::moveToTrash(path);
    const QFileInfo info(path);
    if (info.isDir() && !info.isSymLink())
      return QDir(path).removeRecursively();
    return QFile::remove(path);
  }

  bool copyPath(const QString& from, const QString& to, bool overwrite)
  {
    const QFileInfo info(from);
    if (info.isDir() && !info.isSymLink()) {
      if (!QDir().mkpath(to))
        return false;
      const auto entries = QDir(from).entryList(
          QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
      for (const QString& name : entries)
        if (!copyPath(from + "/" + name, to + "/" + name, overwrite))
          return false;
      return true;
    }
    if (QFileInfo::exists(to) && (!overwrite || !QFile::remove(to)))
      return false;
    QDir().mkpath(QFileInfo(to).absolutePath());
    return QFile::copy(from, to);
  }

  // one destination per source, or a single destination directory
  bool transfer(const QStringList& from, const QStringList& to, bool move, bool yesToAll)
  {
    if (to.size() != from.size() && to.size() != 1)
      return false;
    for (qsizetype i = 0; i < from.size(); ++i) {
      QString target = to.size() == from.size() ? to[i] : to[0];
      if (from.size() != to.size() || (from.size() == 1 && QFileInfo(target).isDir() &&
                                       !QFileInfo(from[i]).isDir()))
        target += "/" + QFileInfo(from[i]).fileName();
      if (move && !QFileInfo::exists(target)) {
        QDir().mkpath(QFileInfo(target).absolutePath());
        if (QFile::rename(from[i], target))
          continue;
      }
      if (!copyPath(from[i], target, yesToAll) || (move && !removePath(from[i], false)))
        return false;
    }
    return true;
  }
}  // namespace

bool shellCopy(const QStringList& from, const QStringList& to, QWidget*)
{
  return transfer(from, to, false, false);
}
bool shellCopy(const QString& from, const QString& to, bool yesToAll, QWidget*)
{
  return transfer({from}, {to}, false, yesToAll);
}
bool shellMove(const QStringList& from, const QStringList& to, QWidget*)
{
  return transfer(from, to, true, false);
}
bool shellMove(const QString& from, const QString& to, bool yesToAll, QWidget*)
{
  return transfer({from}, {to}, true, yesToAll);
}
bool shellRename(const QString& from, const QString& to, bool yesToAll, QWidget*)
{
  return transfer({from}, {to}, true, yesToAll);
}
bool shellDelete(const QStringList& names, bool recycle, QWidget*)
{
  bool ok = true;
  for (const QString& name : names)
    ok = removePath(name, recycle) && ok;
  return ok;
}

namespace shell
{
  Result::Result(bool success, DWORD error, QString message, HANDLE process)
      : m_success(success), m_error(error), m_message(std::move(message)),
        m_process(process)
  {
    if (m_message.isEmpty())
      m_message = QString::fromLocal8Bit(std::strerror(static_cast<int>(error)));
  }
  Result Result::makeFailure(DWORD error, QString message)
  {
    return Result(false, error, std::move(message), INVALID_HANDLE_VALUE);
  }
  Result Result::makeSuccess(HANDLE process) { return Result(true, 0, {}, process); }
  bool Result::success() const { return m_success; }
  Result::operator bool() const { return m_success; }
  DWORD Result::error() { return m_error; }
  const QString& Result::message() const { return m_message; }
  HANDLE Result::processHandle() const { return m_process.get(); }
  HANDLE Result::stealProcessHandle() { return m_process.release(); }
  QString Result::toString() const
  {
    return m_success ? QString()
                     : QString("error %1: %2").arg(m_error).arg(m_message);
  }
  QString formatError(int i) { return QString::fromLocal8Bit(std::strerror(i)); }

  static Result openUrl(const QUrl& url)
  {
    return QDesktopServices::openUrl(url)
               ? Result::makeSuccess()
               : Result::makeFailure(ENOENT, "could not open " + url.toString());
  }
  static QString urlHandler;

  Result Explore(const QFileInfo& info)
  {
    return openUrl(QUrl::fromLocalFile(info.isDir() ? info.absoluteFilePath()
                                                    : info.absolutePath()));
  }
  Result Explore(const QString& path) { return Explore(QFileInfo(path)); }
  Result Explore(const QDir& dir) { return Explore(QFileInfo(dir.absolutePath())); }
  Result Open(const QString& path) { return openUrl(QUrl::fromLocalFile(path)); }
  Result Execute(const QString& program, const QString& params)
  {
    qint64 pid = 0;
    if (!QProcess::startDetached(program, QProcess::splitCommand(params), {}, &pid))
      return Result::makeFailure(ENOENT, "could not start " + program);
    return Result::makeSuccess(reinterpret_cast<HANDLE>(static_cast<quintptr>(pid)));
  }
  Result Open(const QUrl& url)
  {
    if (url.isLocalFile())
      return Open(url.toLocalFile());
    if (!urlHandler.isEmpty()) {
      QString cmd = urlHandler;
      cmd.replace("%1", url.toString(QUrl::FullyEncoded));
      QStringList args = QProcess::splitCommand(cmd);
      if (!args.isEmpty()) {
        const QString program = args.takeFirst();
        if (QProcess::startDetached(program, args))
          return Result::makeSuccess();
      }
    }
    return openUrl(url);
  }
  void SetUrlHandler(const QString& cmd) { urlHandler = cmd; }
  std::wstring toUNC(const QFileInfo& path)
  {
    return path.absoluteFilePath().toStdWString();
  }
  Result Delete(const QFileInfo& path)
  {
    return QFile::remove(path.absoluteFilePath())
               ? Result::makeSuccess()
               : Result::makeFailure(EIO, "could not delete " + path.filePath());
  }
  Result Rename(const QFileInfo& src, const QFileInfo& dest)
  {
    return Rename(src, dest, true);
  }
  Result Rename(const QFileInfo& src, const QFileInfo& dest, bool copyAllowed)
  {
    const QString from = src.absoluteFilePath(), to = dest.absoluteFilePath();
    const bool ok = copyAllowed ? transfer({from}, {to}, true, false)
                                : QFile::rename(from, to);
    return ok ? Result::makeSuccess()
              : Result::makeFailure(EIO, "could not rename " + from);
  }
  Result CreateDirectories(const QDir& dir)
  {
    return dir.mkpath(".") ? Result::makeSuccess()
                           : Result::makeFailure(EIO, "could not create " + dir.path());
  }
  Result DeleteDirectoryRecursive(const QDir& dir)
  {
    return QDir(dir).removeRecursively()
               ? Result::makeSuccess()
               : Result::makeFailure(EIO, "could not remove " + dir.path());
  }
}  // namespace shell

QString ToString(const SYSTEMTIME& t)
{
  return QDateTime(QDate(t.wYear, t.wMonth, t.wDay),
                   QTime(t.wHour, t.wMinute, t.wSecond, t.wMilliseconds))
      .toString(Qt::ISODate);
}
// Windows known folders have no Linux meaning; they live in the game's Proton prefix.
QString getOptionalKnownFolder(KNOWNFOLDERID) { return {}; }
QDir getKnownFolder(KNOWNFOLDERID, const QString& what)
{
  throw std::runtime_error(
      ("Windows known folder unavailable: " + what).toStdString());
}
QString getDesktopDirectory()
{
  return QStandardPaths::writableLocation(QStandardPaths::DesktopLocation);
}
QString getStartMenuDirectory()
{
  return QStandardPaths::writableLocation(QStandardPaths::ApplicationsLocation);
}
QIcon iconForExecutable(const QString& path)
{
  return QFileIconProvider().icon(QFileInfo(path));
}
// TODO(gmmbase): read the PE version resource; game plugins need it.
QString getFileVersion(const QString&) { return {}; }
QString getProductVersion(const QString&) { return {}; }
std::wstring formatSystemMessage(DWORD id)
{
  return shell::formatError(static_cast<int>(id)).toStdWString();
}
std::wstring formatNtMessage(NTSTATUS s)
{
  return formatSystemMessage(static_cast<DWORD>(s));
}
QString windowsErrorString(DWORD code)
{
  return shell::formatError(static_cast<int>(code));
}
}  // namespace MOBase
