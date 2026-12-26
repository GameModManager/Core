// Loads an MO2 tool or preview plugin, makes it open its UI, saves a picture.
// usage: host <plugin.so> <data dir> <out.png> [file to preview]
#include "stubs.h"
#include <QApplication>
#include <QDir>
#include <QPluginLoader>
#include <QTimer>
#include <uibase/ipluginpreview.h>
#include <uibase/iplugintool.h>
#include <cstdio>

static QDir dir;

struct Game : StubIPluginGame {
  QStringList iniFiles() const override { return {"Skyrim.ini", "SkyrimPrefs.ini"}; }
};
struct Profile : StubIProfile {
  bool localSettingsEnabled() const override { return true; }
  QString absoluteIniFilePath(QString f) const override { return dir.absoluteFilePath(f); }
};
struct Host : StubIOrganizer {
  mutable Game game;
  mutable Profile prof;
  MOBase::IPluginGame const* managedGame() const override { return &game; }
  std::shared_ptr<MOBase::IProfile> profile() const override {
    return std::shared_ptr<MOBase::IProfile>(&prof, [](auto*) {});
  }
  QVariant pluginSetting(const QString&, const QString&) const override { return false; }
};

int main(int argc, char** argv) {
  QApplication app(argc, argv);
  dir.setPath(argv[2]);
  QPluginLoader loader(argv[1]);
  QObject* object = loader.instance();
  auto* tool = qobject_cast<MOBase::IPluginTool*>(object);
  auto* preview = qobject_cast<MOBase::IPluginPreview*>(object);
  auto* plugin = qobject_cast<MOBase::IPlugin*>(object);
  if (!plugin || (!tool && !preview)) {
    std::fprintf(stderr, "load failed: %s\n", qPrintable(loader.errorString()));
    return 1;
  }
  Host host;
  if (!plugin->init(&host)) return 1;
  std::printf("loaded '%s' %s\n", qPrintable(plugin->name()),
              qPrintable(plugin->version().displayString()));
  QTimer::singleShot(800, [&] {
    int shown = 0;
    for (QWidget* w : QApplication::topLevelWidgets())
      if (w->isVisible()) {
        std::printf("window: %s\n", qPrintable(w->windowTitle()));
        w->grab().save(argv[3]);
        ++shown;
        w->close();
      }
    app.exit(shown ? 0 : 2);
  });
  if (tool) {
    tool->display();
  } else {
    QWidget* w = preview->genFilePreview(argv[4], QSize(600, 400));
    if (!w) return 2;
    w->setWindowTitle(QFileInfo(argv[4]).fileName());
    w->resize(600, 400);
    w->show();
  }
  return app.exec();
}
