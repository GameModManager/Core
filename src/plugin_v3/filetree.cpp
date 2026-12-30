#include "plugin_v3/filetree.h"

#include <QDir>
#include <QFile>
#include <QMap>

namespace plugin_v3 {
namespace {

using MOBase::FileTreeEntry;
using MOBase::IFileTree;

// A file that remembers where it is on disk, however a plugin moves it.
class DiskFile : public FileTreeEntry {
public:
  DiskFile(std::shared_ptr<const IFileTree> parent, const QString &name, QString source)
      : FileTreeEntry(std::move(parent), name), source_(std::move(source)) {}
  const QString &source() const { return source_; }
  std::shared_ptr<FileTreeEntry> clone() const override {
    return std::make_shared<DiskFile>(nullptr, name(), source_);
  }

private:
  QString source_;
};

class DiskTree : public IFileTree {
public:
  DiskTree(std::shared_ptr<const IFileTree> parent, const QString &name,
           QStringList roots)
      : FileTreeEntry(std::move(parent), name), IFileTree(), roots_(std::move(roots)) {}

protected:
  std::shared_ptr<IFileTree> makeDirectory(std::shared_ptr<const IFileTree> parent,
                                           QString name) const override {
    // a directory the plugin adds to the in-memory tree; nothing on disk
    return std::make_shared<DiskTree>(std::move(parent), name, QStringList());
  }

  bool doPopulate(std::shared_ptr<const IFileTree> parent,
                  std::vector<std::shared_ptr<FileTreeEntry>> &entries) const override {
    struct Found {
      QString name;
      QStringList dirs;  // empty = a file
      QString file;
    };
    QMap<QString, Found> found;  // by lower-case name
    for (const auto &root : roots_) {
      const QDir dir(root);
      for (const auto &info :
           dir.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot)) {
        auto &slot = found[info.fileName().toLower()];
        slot.name  = info.fileName();
        slot.file  = info.absoluteFilePath();
        if (info.isDir() && !info.isSymLink())
          slot.dirs << info.absoluteFilePath();
        else
          slot.dirs.clear();
      }
    }
    for (const auto &item : found) {
      if (item.dirs.isEmpty())
        entries.push_back(std::make_shared<DiskFile>(parent, item.name, item.file));
      else
        entries.push_back(std::make_shared<DiskTree>(parent, item.name, item.dirs));
    }
    return false;  // not yet sorted the way IFileTree wants
  }

  std::shared_ptr<IFileTree> doClone() const override {
    return std::make_shared<DiskTree>(nullptr, name(), roots_);
  }

private:
  QStringList roots_;
};

}  // namespace

std::shared_ptr<IFileTree> findDataRoot(std::shared_ptr<IFileTree> tree,
                                        const MOBase::ModDataChecker &checker) {
  using Check = MOBase::ModDataChecker::CheckReturn;
  bool moved  = false;
  while (tree) {
    if (tree->exists("fomod/ModuleConfig.xml"))
      return nullptr;
    switch (checker.dataLooksValid(tree)) {
    case Check::VALID:
      return moved ? tree : nullptr;
    case Check::FIXABLE:
      return checker.fix(tree);
    case Check::INVALID:
      break;
    }
    // Look inside a lone wrapper folder.
    if (tree->size() != 1 || !tree->at(0)->isDir())
      return nullptr;
    tree  = tree->at(0)->astree();
    moved = true;
  }
  return nullptr;
}

bool writeTree(const IFileTree &tree, const QString &destination,
               const QHash<const FileTreeEntry *, QString> &created) {
  if (!QDir().mkpath(destination))
    return false;
  for (const auto &entry : tree) {
    const QString name = entry->name();
    // Names come from plugins: none may leave the destination.
    if (name.isEmpty() || name == u"." || name == u".." || name.contains(u'/') ||
        name.contains(u'\\'))
      return false;
    const QString target = destination + u'/' + name;
    if (const auto directory = entry->astree()) {
      if (!writeTree(*directory, target, created))
        return false;
      continue;
    }
    QString source = created.value(entry.get());
    if (source.isEmpty())
      if (const auto *file = dynamic_cast<const DiskFile *>(entry.get()))
        source = file->source();
    if (source.isEmpty() || !QFile::copy(source, target))
      return false;
  }
  return true;
}

std::shared_ptr<IFileTree> makeDiskTree(const QStringList &roots) {
  return std::make_shared<DiskTree>(nullptr, QString(), roots);
}

}  // namespace plugin_v3
