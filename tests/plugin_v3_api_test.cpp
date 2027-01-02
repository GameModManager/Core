// The MO2 interfaces a v3 plugin sees, over a fake backend.
#include <catch2/catch_test_macros.hpp>

#include <uibase/gmm/animation.h>
#include <uibase/gmm/categories.h>
#include <uibase/gmm/sorting.h>

#include "engine/game/registry/game_features/game_feature.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "plugin_v3/extensions.h"
#include "plugin_v3/organizer.h"
#include "plugin_v3/repository.h"
#include <uibase/imodrepositorybridge.h>
#include <uibase/modrepositoryfileinfo.h>
#include "plugin_v3/filetree.h"
#include "plugin_v3/host.h"
#include "plugin_v3_fake_backend.h"

#include <QFile>
#include <QTemporaryDir>

#include <filesystem>
#include <memory>

#include <uibase/game_features/gameplugins.h>
#include <uibase/guessedvalue.h>
#include <uibase/ifiletree.h>
#include <uibase/iplugindiagnose.h>
#include <uibase/ipluginfilemapper.h>
#include <uibase/iplugininstallersimple.h>
#include <uibase/iplugintool.h>
#include <uibase/pluginrequirements.h>

using namespace MOBase;

namespace {

class Tool : public IPluginTool, public IPluginFileMapper {
  Q_OBJECT
  Q_INTERFACES(MOBase::IPlugin MOBase::IPluginTool MOBase::IPluginFileMapper)
public:
  bool init(IOrganizer *o) override {
    organizer = o;
    return true;
  }
  QString name() const override { return "Tool"; }
  QString author() const override { return "t"; }
  QString description() const override { return "d"; }
  VersionInfo version() const override { return VersionInfo(1, 0, 0); }
  QList<PluginSetting> settings() const override {
    return {PluginSetting("speed", "how fast", 3)};
  }
  QString displayName() const override { return "Tool"; }
  QString tooltip() const override { return ""; }
  QIcon icon() const override { return {}; }
  void display() const override {}
  MappingType mappings() const override { return {{"/a", "/b", false, false}}; }
  IOrganizer *organizer = nullptr;
};

class Installer : public IPluginInstallerSimple {
  Q_OBJECT
  Q_INTERFACES(MOBase::IPlugin MOBase::IPluginInstaller MOBase::IPluginInstallerSimple)
public:
  Installer(QString name, unsigned priority) : name_(name), priority_(priority) {}
  bool init(IOrganizer *) override { return true; }
  QString name() const override { return name_; }
  QString author() const override { return "t"; }
  QString description() const override { return "d"; }
  VersionInfo version() const override { return VersionInfo(1, 0, 0); }
  QList<PluginSetting> settings() const override { return {}; }
  unsigned int priority() const override { return priority_; }
  bool isManualInstaller() const override { return false; }
  bool isArchiveSupported(std::shared_ptr<const IFileTree>) const override {
    return true;
  }
  EInstallResult install(GuessedValue<QString> &mod, std::shared_ptr<IFileTree> &,
                         QString &, int &) override {
    mod.update(name_);
    return RESULT_SUCCESS;
  }

private:
  QString name_;
  unsigned priority_;
};

class Extender : public QObject,
                 public MOBase::IPlugin,
                 public MOBase::gmm::IAnimationParser,
                 public MOBase::gmm::IModSorter,
                 public MOBase::gmm::ICategorySource {
  Q_OBJECT
  Q_INTERFACES(MOBase::IPlugin MOBase::gmm::IAnimationParser
                   MOBase::gmm::IModSorter MOBase::gmm::ICategorySource)
public:
  bool init(IOrganizer *) override { return true; }
  QString name() const override { return "Extender"; }
  QString author() const override { return "t"; }
  QString description() const override { return "d"; }
  VersionInfo version() const override { return VersionInfo(1, 0, 0); }
  QList<PluginSetting> settings() const override { return {}; }
  QStringList animationExtensions() const override { return {"Flip"}; }
  MOBase::gmm::Animation parseAnimation(const QString &,
                                        const QString &) const override {
    QImage image(2, 1, QImage::Format_ARGB32);
    image.fill(Qt::red);
    MOBase::gmm::AnimationFrame frame{{{QPointF(1, 2), image}}, 40};
    return {25, {{"idle", {frame}, 8, 9}}};
  }
  QString sorterName() const override { return "Reverse"; }
  bool sortsGame(const QString &) const override { return true; }
  MOBase::gmm::SortResult
  sortMods(const QList<MOBase::gmm::SortableMod> &) const override {
    return {};
  }
  QList<MOBase::gmm::Category> categories(const QString &) const override {
    return {};
  }
};

struct Fixture {
  FakeBackend backend;
  plugin_v3::Host host{backend};
  engine::PluginLoader loader;
  Tool tool;
  Fixture() { REQUIRE(host.add(loader, &tool, "tool.so").loaded); }
  IOrganizer &o() { return host.organizer; }
  void write(const QString &rel, const QByteArray &data = "x") {
    QDir().mkpath(QFileInfo(backend.at(rel)).path());
    QFile f(backend.at(rel));
    REQUIRE(f.open(QIODevice::WriteOnly));
    f.write(data);
  }
};

}  // namespace

TEST_CASE("Settings, persistent values and enabling", "[plugin_v3]") {
  Fixture f;
  int changes = 0, disabled = 0;
  f.o().onPluginSettingChanged(
      [&](const QString &, const QString &, const QVariant &, const QVariant &) {
        ++changes;
      });
  f.o().onPluginDisabled("Tool", [&] { ++disabled; });

  CHECK(f.o().pluginSetting("Tool", "speed").toInt() == 3);  // declared default
  f.o().setPluginSetting("Tool", "speed", 9);
  f.o().setPluginSetting("Tool", "speed", 9);
  CHECK(f.o().pluginSetting("Tool", "speed").toInt() == 9);
  CHECK(changes == 1);

  f.o().setPersistent("Tool", "k", "v", true);
  CHECK(f.o().persistent("Tool", "k").toString() == "v");

  CHECK(f.o().isPluginEnabled("Tool"));
  CHECK(f.host.tools().size() == 1);
  CHECK(f.host.fileMappings().size() == 1);
  f.host.organizer.setEnabled(f.tool, false);
  CHECK_FALSE(f.o().isPluginEnabled("Tool"));
  CHECK(f.host.tools().isEmpty());
  CHECK(f.host.fileMappings().empty());
  CHECK(disabled == 1);

  Tool duplicate;
  CHECK_FALSE(f.host.add(f.loader, &duplicate, "again.so").loaded);
}

TEST_CASE("Mod list", "[plugin_v3]") {
  Fixture f;
  f.backend.addMod("A", true).version = "1.0";
  f.backend.addMod("B", false);
  f.write("mods/A/meshes/x.nif");
  auto *mods = f.o().modList();

  CHECK(mods->allMods() == QStringList{"A", "B"});
  // the mod list's row order, not priority order
  f.backend.list[0].row = 1;
  f.backend.list[1].row = 0;
  CHECK(mods->allMods() == QStringList{"B", "A"});
  f.backend.list[0].row = f.backend.list[1].row = -1;
  CHECK(mods->priority("B") == 1);
  CHECK(mods->priority("nope") == -1);
  CHECK(mods->state("A").testFlag(IModList::STATE_ACTIVE));
  CHECK_FALSE(mods->state("A").testFlag(IModList::STATE_EMPTY));
  CHECK(mods->state("B").testFlag(IModList::STATE_EMPTY));
  CHECK(mods->state("nope") == IModList::ModStates{});
  CHECK(mods->setActive(QStringList{"A", "B", "nope"}, true) == 2);
  REQUIRE(mods->setPriority("B", 0));
  CHECK(mods->allModsByProfilePriority() == QStringList{"B", "A"});

  IModInterface *a = mods->getMod("A");
  REQUIRE(a);
  CHECK(mods->getMod("a") == a);  // one object per mod, names case-insensitive
  CHECK(a->version() == VersionInfo("1.0"));
  a->addCategory("Armor");
  CHECK(a->categories() == QStringList{"Armor"});
  CHECK(a->removeCategory("Armor"));
  CHECK_FALSE(a->removeCategory("Armor"));
  a->setPluginSetting("Tool", "seen", true);
  CHECK(a->pluginSetting("Tool", "seen").toBool());
  CHECK(a->clearPluginSettings("Tool").size() == 1);
  CHECK(a->pluginSettings("Tool").empty());
  CHECK(a->fileTree()->find("MESHES/X.NIF", FileTreeEntry::FILE));

  CHECK(mods->renameMod(a, "A2") == a);  // the held object follows
  CHECK(a->name() == "A2");
  GuessedValue<QString> name("New");
  REQUIRE(f.o().createMod(name));
  CHECK(mods->removeMod(mods->getMod("New")));
  CHECK(mods->getMod("New") == nullptr);

  QStringList events;
  mods->onModRemoved([](const QString &) { throw std::runtime_error("plugin bug"); });
  mods->onModRemoved([&](const QString &n) { events << n; });
  f.host.organizer.mods.removed("B");
  CHECK(events == QStringList{"B"});
}

TEST_CASE("Virtual Data folder", "[plugin_v3]") {
  Fixture f;
  f.backend.addMod("Low", true);
  f.backend.addMod("High", true);
  f.backend.addMod("Off", false);
  f.write("game/Data/Textures/a.dds", "game");
  f.write("game/Data/base.esm");
  f.write("mods/Low/textures/A.dds", "low");
  f.write("mods/High/TEXTURES/a.DDS", "high");
  f.write("mods/Off/textures/off.dds");
  f.write("overwrite/logs/run.log");
  auto &o = f.o();

  CHECK(o.resolvePath("textures/a.dds") == f.backend.at("mods/High/TEXTURES/a.DDS"));
  CHECK(o.resolvePath("textures/off.dds").isEmpty());
  CHECK(o.resolvePath("../settings.ini").isEmpty());
  CHECK(o.getFileOrigins("Textures/a.dds") == QStringList{"High", "Low", "data"});
  CHECK(o.findFiles("textures", QStringList{"*.dds"}).size() == 1);
  CHECK(o.findFiles("", QStringList{"*.ESM"}).size() == 1);
  CHECK(o.listDirectories("").size() == 2);  // textures, logs
  const auto infos = o.findFileInfos("textures", [](const auto &) { return true; });
  REQUIRE(infos.size() == 1);
  CHECK(infos[0].origins.size() == 3);
  const auto tree = o.virtualFileTree();
  CHECK(tree->find("textures/a.dds"));
  CHECK(tree->find("logs/run.log"));
  CHECK_FALSE(tree->find("textures/off.dds"));
}

TEST_CASE("Plugin list, profiles, executables, instances", "[plugin_v3]") {
  Fixture f;
  plugin_v3::PluginData esm;
  esm.name            = "A.esm";
  esm.masterExtension = true;
  esm.active          = true;
  esm.priority        = 0;
  f.backend.pluginList << esm;
  auto *plugins = f.o().pluginList();
  CHECK(plugins->pluginNames() == QStringList{"A.esm"});
  CHECK(plugins->state("a.ESM") == IPluginList::STATE_ACTIVE);
  CHECK(plugins->state("nope") == IPluginList::STATE_MISSING);
  CHECK(plugins->isMaster("A.esm"));
  CHECK(plugins->priority("nope") == -1);
  plugins->setState("A.esm", IPluginList::STATE_INACTIVE);
  CHECK(plugins->state("A.esm") == IPluginList::STATE_INACTIVE);

  CHECK(f.o().profileName() == "Default");
  CHECK(f.o().profileNames().size() == 2);
  bool supported = false;
  CHECK(f.o().profile()->invalidationActive(&supported));
  CHECK(supported);
  CHECK(f.o().profile()->absoluteIniFilePath("x/Fallout4.ini") ==
        f.backend.at("profiles/Default/Fallout4.ini"));
  CHECK(f.o().getProfile("nope") == nullptr);

  auto *exes = f.o().executablesList();
  int count = 0;
  for (const auto &exe : exes->executables()) {
    CHECK(exe.title() == "Game");
    ++count;
  }
  CHECK(count == 1);
  CHECK(exes->getByTitle("game") == exes->getByTitle("Game"));
  CHECK(exes->getByBinary(QFileInfo(f.backend.at("game/Game.exe"))));

  CHECK(f.o().instanceManager()->currentInstance()->gameName() == "Fallout 4");
  CHECK(f.o().instanceManager()->getGlobalInstance("test"));
}

TEST_CASE("Running, refreshing, downloads and Nexus", "[plugin_v3]") {
  Fixture f;
  auto &o = f.o();
  o.onAboutToRun([](const QString &binary) { return !binary.contains("bad"); });
  CHECK(f.host.organizer.aboutToRun("good.exe", {}, ""));
  CHECK_FALSE(f.host.organizer.aboutToRun("bad.exe", {}, ""));

  HANDLE h = o.startApplication("Game");
  REQUIRE(h != INVALID_HANDLE_VALUE);
  DWORD code = 0;
  CHECK(o.waitForApplication(h, false, &code));
  CHECK(code == 3);
  CHECK(f.backend.launched == "Game");

  int refreshed = 0;
  o.onNextRefresh([&] { ++refreshed; }, false);
  f.host.organizer.refreshed();
  f.host.organizer.refreshed();
  CHECK(refreshed == 1);

  CHECK(o.downloadManager()->startDownloadNexusFile(1, 2) == 8);
  std::unique_ptr<IModRepositoryBridge> bridge(o.createNexusBridge());
  QString got;
  QObject::connect(bridge.get(), &IModRepositoryBridge::descriptionAvailable,
                   [&](QString, int, QVariant, QVariant r) { got = r.toString(); });
  bridge->requestDescription("fallout4", 1, {});
  CHECK(got == "text");
  CHECK(o.appVersion() == VersionInfo("1.2.3"));
  CHECK(o.version().major() == 1);
}

TEST_CASE("Installers go by priority", "[plugin_v3]") {
  Fixture f;
  Installer low("Low", 1), high("High", 100);
  REQUIRE(f.host.add(f.loader, &low, "low.so").loaded);
  REQUIRE(f.host.add(f.loader, &high, "high.so").loaded);
  GuessedValue<QString> name("x");
  std::shared_ptr<IFileTree> tree = plugin_v3::makeDiskTree({f.backend.dir.path()});
  QString version;
  int id = 0;
  CHECK(f.host.install(name, tree, "a.zip", "Fallout 4", version, id, false) ==
        IPluginInstaller::RESULT_SUCCESS);
  CHECK(static_cast<QString>(name) == "High");
}

TEST_CASE("A rearranged archive tree is written as the plugin left it", "[plugin_v3]") {
  QTemporaryDir dir;
  const QString in = dir.filePath("in"), out = dir.filePath("out");
  const auto put = [](const QString &path, const QByteArray &data) {
    QDir().mkpath(QFileInfo(path).path());
    QFile file(path);
    REQUIRE(file.open(QIODevice::WriteOnly));
    file.write(data);
  };
  put(in + "/wrap/textures/a.dds", "a");
  put(in + "/readme.txt", "r");

  auto tree         = plugin_v3::makeDiskTree({in});
  auto textures     = tree->find("wrap/textures");
  auto readme       = tree->find("readme.txt");
  REQUIRE(textures);
  REQUIRE(readme);
  REQUIRE(tree->copy(readme, "docs/copy.txt"));
  REQUIRE(tree->move(textures, "textures", MOBase::IFileTree::InsertPolicy::REPLACE));
  REQUIRE(readme->detach());
  auto made = tree->addFile("made.ini");

  // A file the installer added has no content until createFile() gives it one.
  REQUIRE_FALSE(plugin_v3::writeTree(*tree, out, {}));
  QDir(out).removeRecursively();
  put(dir.filePath("made"), "m");
  REQUIRE(plugin_v3::writeTree(*tree, out, {{made.get(), dir.filePath("made")}}));
  REQUIRE(QFile::exists(out + "/textures/a.dds"));
  REQUIRE(QFile::exists(out + "/docs/copy.txt"));
  REQUIRE(QFile::exists(out + "/made.ini"));
  REQUIRE_FALSE(QFile::exists(out + "/readme.txt"));
}

TEST_CASE("A data checker finds the mod inside wrapper folders", "[plugin_v3]") {
  struct Checker : MOBase::ModDataChecker {
    CheckReturn
    dataLooksValid(std::shared_ptr<const MOBase::IFileTree> tree) const override {
      return tree->exists("textures") ? CheckReturn::VALID : CheckReturn::INVALID;
    }
  } checker;
  QTemporaryDir dir;
  QDir(dir.path()).mkpath("wrapped/a/b/textures");
  QDir(dir.path()).mkpath("plain/textures");
  QDir(dir.path()).mkpath("fomod/a/fomod");
  QDir(dir.path()).mkpath("fomod/a/textures");
  QFile config(dir.filePath("fomod/a/fomod/ModuleConfig.xml"));
  REQUIRE(config.open(QIODevice::WriteOnly));
  const auto find = [&](const char *name) {
    return plugin_v3::findDataRoot(plugin_v3::makeDiskTree({dir.filePath(name)}),
                                   checker);
  };
  const auto found = find("wrapped");
  REQUIRE(found);
  REQUIRE(found->name() == "b");
  REQUIRE_FALSE(find("plain"));
  REQUIRE_FALSE(find("fomod"));
}

TEST_CASE("Animation parsers reach the engine", "[plugin_v3]") {
  Fixture f;
  Extender extender;
  REQUIRE(f.host.add(f.loader, &extender, "extender.so").loaded);

  CHECK(plugin_v3::registerExtensions(f.host) == QStringList{"flip"});
  auto feature = engine::Game::Features::Registry::instance()
                     .resolve_feature<engine::AnimationParserFeature>("");
  REQUIRE(feature);
  const auto data = feature->parse("/x/a.flip", "/x");
  REQUIRE(data);
  CHECK(data->fps == 25);
  CHECK(data->canvas_height == 9);
  REQUIRE(data->frames.size() == 1);
  const auto &layer = data->frames[0].layers.at(0);
  CHECK(layer.width == 2);
  CHECK(layer.rgba_pixels ==
        std::vector<uint8_t>{255, 0, 0, 255, 255, 0, 0, 255});
  CHECK_FALSE(feature->parse("/x/a.other", "/x"));
}

TEST_CASE("Nexus replies become bridge signals", "[plugin_v3]") {
  Fixture f;
  plugin_v3::Bridge bridge(f.backend);
  plugin_v3::RepositoryCall call{"files", "Fallout4", 7, 0, 5, {}};
  CHECK(plugin_v3::repositoryUrl(call, "fallout4") ==
        "https://api.nexusmods.com/v1/games/fallout4/mods/7/files.json");
  CHECK(plugin_v3::repositoryBody(call).isEmpty());

  QStringList names;
  int failed = 0;
  QObject::connect(&bridge, &IModRepositoryBridge::filesAvailable,
                   [&](const QString &, int, const QVariant &,
                       const QList<ModRepositoryFileInfo *> &files) {
                     for (auto *file : files)
                       names << file->fileName;
                   });
  QObject::connect(&bridge, &IModRepositoryBridge::requestFailed,
                   [&](const QString &, int, int, const QVariant &, int code,
                       const QString &) { failed = code; });
  plugin_v3::deliverRepositoryReply(
      bridge, call, 200, R"({"files":[{"file_id":3,"file_name":"a.7z"}]})");
  CHECK(names == QStringList{"a.7z"});
  plugin_v3::deliverRepositoryReply(bridge, call, 403, R"({"message":"no"})");
  CHECK(failed == 403);
}

TEST_CASE("Created file content follows an entry that is moved", "[plugin_v3]") {
  Fixture f;
  QTemporaryDir source, out;
  auto tree  = plugin_v3::makeDiskTree({source.path()});
  auto entry = tree->addFile("a.ini");
  QFile made(f.host.installation.createFile(entry));
  REQUIRE(made.open(QIODevice::WriteOnly));
  made.write("x=1");
  made.close();
  REQUIRE(tree->addDirectory("sub")->insert(entry) != tree->end());
  const QString to = out.filePath("mod");
  REQUIRE(plugin_v3::writeTree(*tree, to, f.host.installation.createdFiles()));
  CHECK(QFileInfo(to + "/sub/a.ini").size() == 3);
}

TEST_CASE("GamePlugins writes the profile list and deploys it", "[plugin_v3]") {
  class CustomList : public MOBase::GamePlugins {
  public:
    int reads  = 0;
    int writes = 0;
    void readPluginLists(MOBase::IPluginList *) override { ++reads; }
    void writePluginLists(const MOBase::IPluginList *) override {
      ++writes;
      QFile f(QDir(organizer->profilePath()).filePath("plugins.txt"));
      REQUIRE(f.open(QIODevice::WriteOnly));
      f.write("*Custom.esp\n");
    }
    QStringList getLoadOrder() override { return {"Custom.esp"}; }
    bool lightPluginsAreSupported() override { return true; }
    IOrganizer *organizer = nullptr;
  };

  Fixture f;
  auto gp = std::make_shared<CustomList>();
  gp->organizer = &f.o();
  REQUIRE(f.o().gameFeatures()->registerFeature(gp, 0, false));

  QTemporaryDir target;
  engine::PluginDb::LaunchOrder order;
  order.profiles_dir = std::filesystem::path(f.backend.at("profiles").toStdString());
  order.profile      = "Default";
  order.bind_source =
      std::filesystem::path(target.filePath("virtual-plugins.txt").toStdString());
  order.target =
      std::filesystem::path(target.filePath("game-plugins.txt").toStdString());

  std::string error;
  REQUIRE(plugin_v3::commit_game_plugins(f.host, order, error));
  CHECK(error.empty());
  CHECK(gp->reads == 1);
  CHECK(gp->writes == 1);
  QFile deployed(target.filePath("virtual-plugins.txt"));
  REQUIRE(deployed.open(QIODevice::ReadOnly));
  CHECK(deployed.readAll() == "*Custom.esp\n");

  // No GamePlugins registered: the built-in writer handles the list.
  REQUIRE(f.o().gameFeatures()->unregisterFeature(gp));
  REQUIRE(plugin_v3::commit_game_plugins(f.host, order, error));
  CHECK(gp->writes == 1);
  QFile builtin(target.filePath("virtual-plugins.txt"));
  REQUIRE(builtin.open(QIODevice::ReadOnly));
  const auto built_in = builtin.readAll();
  CHECK(built_in.startsWith("# This file was automatically generated"));
  CHECK_FALSE(built_in.contains("*Custom.esp"));
}

#include "plugin_v3_api_test.moc"
