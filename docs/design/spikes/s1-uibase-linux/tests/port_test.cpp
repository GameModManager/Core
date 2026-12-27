// Tests for the Linux replacements of Win32 calls that touch the user's files.
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <uibase/gmm/wineprefix.h>
#include <uibase/registry.h>
#include <uibase/utility.h>

using namespace MOBase;

class PortTest : public QObject
{
  Q_OBJECT
  QTemporaryDir m_dir;
  QString path(const QString& n) const { return m_dir.filePath(n); }
  void write(const QString& n, const QByteArray& data)
  {
    QDir().mkpath(QFileInfo(path(n)).path());
    QFile f(path(n));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
  }
  QByteArray read(const QString& n) const
  {
    QFile f(path(n));
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<missing>");
  }
  bool ini(const QString& n, const wchar_t* section, const wchar_t* key,
           const wchar_t* value)
  {
    return WriteRegistryValue(section, key, value, path(n).toStdWString().c_str());
  }

private slots:
  void init()
  {
    QVERIFY(m_dir.isValid());
    QDir(m_dir.path()).removeRecursively();
    QDir().mkpath(m_dir.path());
  }

  // ----- file operations: must never lose data -----
  void moveOntoItselfKeepsFile()
  {
    write("a", "data");
    shellMove(path("a"), path("a"), true);
    QCOMPARE(read("a"), "data");
  }
  void copyOntoItselfKeepsFile()
  {
    write("a", "data");
    shellCopy(path("a"), path("a"), true);
    QCOMPARE(read("a"), "data");
  }
  void moveThroughSymlinkToSameFileKeepsData()
  {
    write("a", "data");
    QVERIFY(QFile::link(path("a"), path("alias")));
    shellMove(path("a"), path("alias"), true);
    QVERIFY(read("a") == "data" || read("alias") == "data");
  }
  void moveFolderIntoItselfIsRefused()
  {
    write("d/f", "data");
    QVERIFY(!shellMove(path("d"), path("d/sub"), true));
    QCOMPARE(read("d/f"), "data");
  }
  void copyWithoutOverwriteRefuses()
  {
    write("a", "new");
    write("b", "old");
    QVERIFY(!shellCopy(path("a"), path("b"), false));
    QCOMPARE(read("b"), "old");
  }
  void moveMergesFoldersAndKeepsSymlinks()
  {
    write("src/f", "1");
    write("dst/g", "2");
    write("outside/keep", "3");
    QVERIFY(QFile::link(path("outside"), path("src/link")));
    QVERIFY(shellMove(path("src"), path("dst"), true));
    QCOMPARE(read("dst/f"), "1");
    QCOMPARE(read("dst/g"), "2");
    QVERIFY(QFileInfo(path("dst/link")).isSymLink());
    QCOMPARE(read("outside/keep"), "3");
    QVERIFY(!QFileInfo::exists(path("src")));
  }
  void deleteRemovesLinkNotTarget()
  {
    write("outside/keep", "3");
    QDir().mkpath(path("d"));
    QVERIFY(QFile::link(path("outside"), path("d/link")));
    QVERIFY(shellDelete({path("d")}));
    QCOMPARE(read("outside/keep"), "3");
  }

  void removeDirDoesNotFollowLinks()
  {
    write("outside/keep", "3");
    write("d/f", "1");
    QVERIFY(QFile::link(path("outside"), path("d/link")));
    QVERIFY(removeDir(path("d")));
    QCOMPARE(read("outside/keep"), "3");
    QVERIFY(!QFileInfo::exists(path("d")));
  }

  // ----- Windows locations route into the game's prefix -----
  void nativeGameGetsLinuxFolders()
  {
    gmm::setWinePrefix({});
    QCOMPARE(getKnownFolder(FOLDERID_Documents).path(),
             QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation));
    QCOMPARE(getKnownFolder(FOLDERID_LocalAppData).path(),
             QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation));
    // no such thing on Linux
    QVERIFY(getOptionalKnownFolder(FOLDERID_ProgramFiles).isEmpty());
    QVERIFY_THROWS_EXCEPTION(std::runtime_error,
                             getKnownFolder(FOLDERID_ProgramFiles));
  }
  void knownFoldersResolveInsidePrefix()
  {
    QDir().mkpath(path("compat/pfx/drive_c/users/steamuser/documents"));
    gmm::setWinePrefix(path("compat"));  // Steam's compatdata/<id>
    const QString user = path("compat/pfx/drive_c/users/steamuser");
    QCOMPARE(getKnownFolder(FOLDERID_Documents).path(), user + "/documents");
    QCOMPARE(getKnownFolder(FOLDERID_LocalAppData).path(), user + "/AppData/Local");
    QCOMPARE(getKnownFolder(FOLDERID_ProgramData).path(),
             path("compat/pfx/drive_c/ProgramData"));
    gmm::setWinePrefix({});
  }
  void otherUserNameIsUsedWithoutSteamuser()
  {
    QDir().mkpath(path("w/drive_c/users/Public"));
    QDir().mkpath(path("w/drive_c/users/john"));
    gmm::setWinePrefix(path("w"));
    QCOMPARE(gmm::windowsFolder("Profile"), path("w/drive_c/users/john"));
    gmm::setWinePrefix({});
  }

  // ----- INI writing: must only change the one key -----
  void iniChangesOnlyTheKey()
  {
    write("s.ini", "; c\r\n[General]\r\na=1\r\nb=2\r\n[Other]\r\na=9\r\n");
    QVERIFY(ini("s.ini", L"general", L"A", L"5"));
    QCOMPARE(read("s.ini"), "; c\r\n[General]\r\nA=5\r\nb=2\r\n[Other]\r\na=9\r\n");
  }
  void iniKeepsNonUtf8Bytes()
  {
    write("s.ini", "[G]\r\nname=Jos\xe9\r\n");  // Windows-1252
    QVERIFY(ini("s.ini", L"G", L"x", L"1"));
    QVERIFY(read("s.ini").contains("name=Jos\xe9\r\n"));
  }
  void iniWithBomDoesNotDuplicateSection()
  {
    write("s.ini", "\xEF\xBB\xBF[G]\r\na=1\r\n");
    QVERIFY(ini("s.ini", L"G", L"a", L"2"));
    QCOMPARE(read("s.ini"), "\xEF\xBB\xBF[G]\r\na=2\r\n");
  }
  void iniNullValueRemovesKey()
  {
    write("s.ini", "[G]\r\na=1\r\nb=2\r\n");
    QVERIFY(ini("s.ini", L"G", L"a", nullptr));
    QCOMPARE(read("s.ini"), "[G]\r\nb=2\r\n");
  }
  void iniNullKeyRemovesSection()
  {
    write("s.ini", "[G]\r\na=1\r\n[H]\r\nb=2\r\n");
    QVERIFY(ini("s.ini", L"G", nullptr, nullptr));
    QCOMPARE(read("s.ini"), "[H]\r\nb=2\r\n");
  }
  void iniWritesThroughSymlink()
  {
    write("real.ini", "[G]\r\na=1\r\n");
    QVERIFY(QFile::link(path("real.ini"), path("s.ini")));
    QVERIFY(ini("s.ini", L"G", L"a", L"2"));
    QVERIFY(QFileInfo(path("s.ini")).isSymLink());
    QCOMPARE(read("real.ini"), "[G]\r\na=2\r\n");
  }
  void iniCreatesFileAndAppendsAtSectionEnd()
  {
    QVERIFY(ini("s.ini", L"G", L"a", L"1"));
    QVERIFY(ini("s.ini", L"H", L"c", L"3"));
    QVERIFY(ini("s.ini", L"G", L"b", L"2"));
    QCOMPARE(read("s.ini"), "[G]\r\na=1\r\nb=2\r\n[H]\r\nc=3\r\n");
  }
  void iniRefusesUtf16()
  {
    const QByteArray utf16("\xFF\xFE[\0G\0]\0", 8);
    write("s.ini", utf16);
    QVERIFY(!ini("s.ini", L"G", L"a", L"1"));
    QCOMPARE(read("s.ini"), utf16);
  }
};

QTEST_MAIN(PortTest)
#include "port_test.moc"
