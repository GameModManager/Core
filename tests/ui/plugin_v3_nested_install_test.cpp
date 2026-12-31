// A plugin installer that installs a bundled archive from inside install(),
// run through the real window and pipeline worker.
#include <catch2/catch_test_macros.hpp>

#include <archive.h>
#include <archive_entry.h>

#include <QApplication>
#include <QDialog>
#include <QElapsedTimer>
#include <QTimer>

#include <filesystem>
#include <fstream>

#include <uibase/iplugininstallersimple.h>

#include "engine/game/registry/game_knowledge.h"
#include "engine/instance/instance.h"
#include "engine/plugin_host/plugin_loader.h"
#include "plugin_v3/host.h"
#include "ui/controllers/plugin_v3_backend.h"
#include "ui/main_window/main_window.h"
#include "ui/settings/settings.h"

namespace fs = std::filesystem;
using Entries = std::vector<std::pair<std::string, std::string>>;

static void make_zip(const fs::path &zip, const Entries &entries) {
  archive *a = archive_write_new();
  archive_write_set_format_zip(a);
  REQUIRE(archive_write_open_filename(a, zip.c_str()) == ARCHIVE_OK);
  for (const auto &[name, content] : entries) {
    archive_entry *e = archive_entry_new();
    archive_entry_set_pathname(e, name.c_str());
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, static_cast<la_int64_t>(content.size()));
    REQUIRE(archive_write_header(a, e) == ARCHIVE_OK);
    archive_write_data(a, content.data(), content.size());
    archive_entry_free(e);
  }
  archive_write_close(a);
  archive_write_free(a);
}

class BundleInstaller : public MOBase::IPluginInstallerSimple {
  Q_OBJECT
  Q_INTERFACES(MOBase::IPlugin MOBase::IPluginInstaller MOBase::IPluginInstallerSimple)
public:
  bool init(MOBase::IOrganizer *) override { return true; }
  QString name() const override { return "BundleInstaller"; }
  QString author() const override { return "test"; }
  QString description() const override { return "test"; }
  MOBase::VersionInfo version() const override { return MOBase::VersionInfo(1, 0, 0); }
  QList<MOBase::PluginSetting> settings() const override { return {}; }
  unsigned int priority() const override { return 100; }
  bool isManualInstaller() const override { return false; }
  bool isArchiveSupported(std::shared_ptr<const MOBase::IFileTree> tree) const override {
    return tree->find("inner.zip") != nullptr;
  }
  EInstallResult install(MOBase::GuessedValue<QString> &,
                         std::shared_ptr<MOBase::IFileTree> &tree, QString &,
                         int &) override {
    const auto bundled = tree->find("inner.zip");
    const QString path = manager()->extractFile(bundled, true);
    MOBase::GuessedValue<QString> inner(QStringLiteral("Inner"));
    nestedResult = manager()->installArchive(inner, path, 0);
    nestedName   = inner;
    // The outer installer's own extracted files must still be usable.
    stillExtracts = !manager()->extractFile(bundled, true).isEmpty();
    return RESULT_SUCCESS;
  }

  EInstallResult nestedResult = RESULT_FAILED;
  QString nestedName;
  bool stillExtracts = false;
};

TEST_CASE("v3 installers can install a bundled archive from inside install()",
          "[ui][v3]") {
  const fs::path root = fs::temp_directory_path() / "gmm_nested_install";
  fs::remove_all(root);
  fs::create_directories(root / "config");
  fs::create_directories(root / "data");
  fs::create_directories(root / "instances");
  qputenv("XDG_CONFIG_HOME", (root / "config").string().c_str());
  qputenv("XDG_DATA_HOME", (root / "data").string().c_str());
  qputenv("HOME", root.string().c_str());

  int argc     = 1;
  char name[]  = "plugin_v3_nested_install_test";
  char *argv[] = {name, nullptr};
  QApplication app(argc, argv);
  QCoreApplication::setOrganizationName("GameModManager");
  QCoreApplication::setApplicationName("GameModManager");
  Settings::instance().set_nxm_handler_check("dont_ask");
  Settings::instance().set_check_update_after_mod_install(false);

  auto inst           = engine::Instance::installed("TestGame", root / "instances");
  inst.info().game_id = "testgame";
  REQUIRE(inst.create_directories());
  REQUIRE(inst.write_toml());
  const fs::path inst_root = inst.info().root;
  const fs::path mods =
      engine::Instance::from_root(inst_root).path_for(engine::InstanceKind::Mods);

  make_zip(root / "inner.zip", {{"Data/Inner.esp", "inner"}});
  std::ifstream in(root / "inner.zip", std::ios::binary);
  const std::string inner_bytes(std::istreambuf_iterator<char>(in), {});
  make_zip(root / "Outer.zip",
           {{"Data/Outer.esp", "outer"}, {"inner.zip", inner_bytes}});

  engine::GameKnowledge knowledge;
  knowledge.set("testgame", "mods_subpath", "Mods");
  ui::MainWindow window;
  window.set_game_knowledge(&knowledge);
  window.show();
  window.set_game_info("testgame", "Test Game", "Default", {}, inst_root);

  ui::PluginV3Backend backend;
  plugin_v3::Host host(backend);
  engine::PluginLoader loader;
  BundleInstaller installer;
  host.add(loader, &installer, (root / "bundle.so").string());
  backend.attach(&window, &host);

  QElapsedTimer waited;
  waited.start();
  while (window.is_loading() && waited.elapsed() < 30000)
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
  REQUIRE_FALSE(window.is_loading());

  // Accept whatever the pipeline asks (the mod name).
  QTimer answer;
  QObject::connect(&answer, &QTimer::timeout, [] {
    if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
      dialog->accept();
  });
  answer.start(50);

  const QString outer =
      backend.installMod(QString::fromStdString((root / "Outer.zip").string()), "Outer");
  answer.stop();

  CHECK(installer.nestedResult == MOBase::IPluginInstaller::RESULT_SUCCESS);
  CHECK(installer.stillExtracts);
  CHECK_FALSE(outer.isEmpty());
  CHECK(fs::exists(mods / installer.nestedName.toStdString() / "Inner.esp"));
  CHECK(fs::exists(mods / outer.toStdString() / "Data" / "Outer.esp"));
}

#include "plugin_v3_nested_install_test.moc"
