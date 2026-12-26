# usage: PYTHONPATH=<dir with mobase*.so>:<parent of basic_games> python load.py
from PyQt6.QtWidgets import QApplication

app = QApplication([])
import mobase
import basic_games

plugins = basic_games.createPlugins()
games = [p for p in plugins if isinstance(p, mobase.IPluginGame)]
print(f"plugins={len(plugins)} games={len(games)}")
for p in games[:3]:
    print(" ", p.name(), "|", p.gameName(), "|", p.gameShortName())
