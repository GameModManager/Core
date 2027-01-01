// MO2 Python plugins, loaded by the Python proxy through the real host.
#include <catch2/catch_test_macros.hpp>

#include <QApplication>
#include <QDir>
#include <QFile>

#include <filesystem>
#include <fstream>

#include <uibase/gmm/wineprefix.h>
#include <uibase/iplugindiagnose.h>
#include <uibase/iplugintool.h>

#include "engine/plugin_host/plugin_loader.h"
#include "plugin_v3/host.h"
#include "plugin_v3_fake_backend.h"

namespace fs = std::filesystem;

static void write(const fs::path &path, const std::string &text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path) << text;
}

// Enough of IPlugin for a Python plugin; the class adds the rest.
static const char *kBase = R"py(
    def init(self, organizer):
        self._organizer = organizer
        return True
    def author(self): return "test"
    def description(self): return "test"
    def version(self): return mobase.VersionInfo(1, 0, 0)
    def settings(self): return []
)py";

TEST_CASE("MO2 Python plugins run through the proxy", "[plugin_v3][python]") {
  int argc     = 1;
  char name[]  = "plugin_v3_python_test";
  char *argv[] = {name, nullptr};
  QApplication app(argc, argv);

  const fs::path dir = fs::temp_directory_path() / "gmm_v3_python";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const fs::path built = fs::path(GMM_PLUGIN_PYTHON).parent_path();
  fs::copy(GMM_PLUGIN_PYTHON, dir / "plugin_python.so");
  fs::copy(built / "python", dir / "python");

  write(dir / "tool.py", std::string(R"py(
import os
import mobase
from PyQt6.QtCore import QStandardPaths
from PyQt6.QtGui import QIcon

class Tool(mobase.IPluginTool):
    def __init__(self):
        super().__init__()
)py") + kBase + R"py(
    def name(self): return "PyTool"
    def displayName(self): return "Py Tool"
    def tooltip(self): return "tip"
    def icon(self): return QIcon()
    def display(self):
        documents = QStandardPaths.writableLocation(
            QStandardPaths.StandardLocation.DocumentsLocation)
        with open(os.path.join(self._organizer.profilePath(), "out.txt"), "w") as out:
            out.write(",".join(self._organizer.modList().allMods()) + "\n")
            out.write(documents + "\n")

def createPlugin():
    return Tool()
)py");

  write(dir / "package" / "helper.py", "TEXT = 'from the helper'\n");
  write(dir / "package" / "__init__.py", std::string(R"py(
import mobase
from .helper import TEXT

class Check(mobase.IPluginDiagnose):
    def __init__(self):
        super().__init__()
)py") + kBase + R"py(
    def name(self): return "PyCheck"
    def activeProblems(self): return [1]
    def shortDescription(self, key): return TEXT
    def fullDescription(self, key): return TEXT
    def hasGuidedFix(self, key): return False
    def startGuidedFix(self, key): pass

def createPlugins():
    return [Check()]
)py");

  write(dir / "broken.py", "def createPlugin():\n    raise RuntimeError('boom')\n");
  write(dir / "gmm_own.py", "def register(ctx):\n    pass\n");

  engine::PluginLoader loader;
  FakeBackend backend;
  backend.addMod("ModA", true);
  plugin_v3::Host host(backend);
  const auto result = host.load(loader, (dir / "plugin_python.so").string());
  REQUIRE(result);
  INFO(result->detail);
  REQUIRE(result->loaded);

  MOBase::IPluginTool *tool       = nullptr;
  MOBase::IPluginDiagnose *check  = nullptr;
  QStringList names;
  for (auto *plugin : host.plugins()) {
    names << plugin->name();
    auto *object = dynamic_cast<QObject *>(plugin);
    if (plugin->name() == "PyTool")
      tool = qobject_cast<MOBase::IPluginTool *>(object);
    if (plugin->name() == "PyCheck")
      check = qobject_cast<MOBase::IPluginDiagnose *>(object);
  }
  INFO(names.join(", ").toStdString());
  REQUIRE(tool);
  REQUIRE(check);
  CHECK(check->shortDescription(1) == "from the helper");

  // Windows lookups from Python go into the game's Proton prefix.
  fs::create_directories(dir / "pfx/drive_c/users/steamuser/Documents");
  MOBase::gmm::setWinePrefix(QString::fromStdString((dir / "pfx").string()));
  tool->display();
  QFile out(backend.at("profiles/Default/out.txt"));
  REQUIRE(out.open(QIODevice::ReadOnly));
  CHECK(QString::fromUtf8(out.readLine()).trimmed() == "ModA");
  CHECK(QString::fromUtf8(out.readLine()).trimmed().endsWith(
      "pfx/drive_c/users/steamuser/Documents"));
  MOBase::gmm::setWinePrefix(QString());
  fs::remove_all(dir);
}
