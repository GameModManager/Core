// C++ side of the check: call Python game plugins through IPluginGame, as GMM would.
// usage: host <game folder>  (PYTHONPATH as for load.py)
#include <pybind11/embed.h>
#include <uibase/iplugingame.h>
#include <QApplication>
#include <QDir>
#include <cstdio>

namespace py = pybind11;

int main(int argc, char** argv)
{
  QApplication app(argc, argv);
  const QDir folder(argv[1]);
  py::scoped_interpreter interpreter;
  try {
    py::exec("import mobase, basic_games");
    int games = 0, failed = 0;
    MOBase::IPluginGame* sample = nullptr;
    py::object plugins = py::module_::import("basic_games").attr("createPlugins")();
    py::object isGame  = py::module_::import("mobase").attr("IPluginGame");
    for (py::handle p : plugins) {
      if (!py::isinstance(p, isGame))
        continue;
      auto* game = p.cast<MOBase::IPluginGame*>();
      ++games;
      try {
        if (game->gameName().isEmpty() || game->gameShortName().isEmpty() ||
            game->binaryName().isEmpty())
          ++failed;
        else if (game->gameShortName() == "thug")
          sample = game;
      } catch (const std::exception& e) {
        std::printf("failed: %s\n", e.what());
        ++failed;
      }
    }
    std::printf("games=%d failed=%d\n", games, failed);
    if (!sample || failed)
      return 1;
    // a game plugin recognises a folder holding its executable
    std::printf("%s: binary=%s empty folder valid=%d\n",
                qPrintable(sample->gameName()), qPrintable(sample->binaryName()),
                sample->looksValid(folder));
    QFile exe(folder.filePath(sample->binaryName()));
    QDir().mkpath(QFileInfo(exe).path());
    if (!exe.open(QIODevice::WriteOnly))
      return 1;
    exe.close();
    const bool valid = sample->looksValid(folder);
    std::printf("with the executable present valid=%d\n", valid);
    return valid ? 0 : 1;
  } catch (const std::exception& e) {
    std::printf("error: %s\n", e.what());
    return 1;
  }
}
