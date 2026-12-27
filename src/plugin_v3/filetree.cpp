#include "plugin_v3/filetree.h"

#include <QDir>
#include <QMap>

namespace plugin_v3 {
namespace {

using MOBase::FileTreeEntry;
using MOBase::IFileTree;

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
    };
    QMap<QString, Found> found;  // by lower-case name
    for (const auto &root : roots_) {
      const QDir dir(root);
      for (const auto &info :
           dir.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot)) {
        auto &slot = found[info.fileName().toLower()];
        slot.name  = info.fileName();
        if (info.isDir() && !info.isSymLink())
          slot.dirs << info.absoluteFilePath();
        else
          slot.dirs.clear();
      }
    }
    for (const auto &item : found) {
      if (item.dirs.isEmpty())
        entries.push_back(makeFile(parent, item.name));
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

std::shared_ptr<IFileTree> makeDiskTree(const QStringList &roots) {
  return std::make_shared<DiskTree>(nullptr, QString(), roots);
}

}  // namespace plugin_v3
