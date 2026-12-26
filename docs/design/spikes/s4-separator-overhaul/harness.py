"""Start the unmodified MO2 Separator Overhaul against the smallest host it accepts.

usage: harness.py <mo2-separator-overhaul checkout> <out.png>
Everything here is what GMM would have to provide; the organizer records calls.
"""

import collections
import logging
import os
import sys
import tempfile

from PyQt6.QtCore import QSortFilterProxyModel, Qt, QTimer
from PyQt6.QtGui import QColor, QStandardItem, QStandardItemModel
from PyQt6.QtWidgets import (
    QApplication, QComboBox, QLineEdit, QMainWindow, QPushButton, QTreeView,
    QHBoxLayout, QVBoxLayout, QWidget,
)

logging.basicConfig(level=logging.ERROR)
app = QApplication([])
sys.path.insert(0, os.path.join(sys.argv[1], "plugins"))
import mo2_subgroups  # noqa: E402

CALLS = collections.Counter()
MODS = [
    "Unofficial Patch", "Textures_separator", "Landscape", "Armor", "Weapons",
    "Armor HD_separator", "Steel HD", "Gameplay_separator", "Combat", "Magic",
]
root = tempfile.mkdtemp()
for name in MODS:
    os.makedirs(os.path.join(root, "mods", name))
os.makedirs(os.path.join(root, "profile"))


class Recorder:
    """Records which members the plugin calls; unknown callbacks are accepted."""

    def __getattr__(self, name):
        if not name.startswith("on"):
            raise AttributeError(f"{type(self).__name__}.{name} is not provided")

        def register(*args):
            CALLS[f"{type(self).__name__}.{name}"] += 1
            return True

        return register

    def used(self, name):
        CALLS[f"{type(self).__name__}.{name}"] += 1


class Mod(Recorder):
    def __init__(self, name): self._name = name
    def name(self): return self._name
    def absolutePath(self): self.used("absolutePath"); return os.path.join(root, "mods", self._name)
    def isSeparator(self): self.used("isSeparator"); return self._name.endswith("_separator")
    def isOverwrite(self): self.used("isOverwrite"); return False
    def isBackup(self): self.used("isBackup"); return False
    def isForeign(self): self.used("isForeign"); return False
    def color(self): self.used("color"); return QColor()


class ModList(Recorder):
    def allMods(self): self.used("allMods"); return list(MODS)
    def allModsByProfilePriority(self, profile=None): self.used("allModsByProfilePriority"); return list(MODS)
    def getMod(self, name): self.used("getMod"); return Mod(name)


class Profile(Recorder):
    def absolutePath(self): self.used("absolutePath"); return os.path.join(root, "profile")
    def name(self): return "Default"


class Organizer(Recorder):
    def __init__(self): self.store, self.ui = {}, None
    def modList(self): self.used("modList"); return ModList()
    def profile(self): self.used("profile"); return Profile()
    def modsPath(self): self.used("modsPath"); return os.path.join(root, "mods")
    def basePath(self): self.used("basePath"); return root
    def persistent(self, plugin, key, default=None):
        self.used("persistent"); return self.store.get((plugin, key), default)
    def setPersistent(self, plugin, key, value, sync=True):
        self.used("setPersistent"); self.store[(plugin, key)] = value
    def onUserInterfaceInitialized(self, callback):
        self.used("onUserInterfaceInitialized"); self.ui = callback; return True


# MO2's object names, role numbers and "Priority" column
ROLE = Qt.ItemDataRole.UserRole
model = QStandardItemModel(0, 13)
model.setHorizontalHeaderLabels(["Mod Name"] + [f"c{i}" for i in range(1, 11)] + ["Priority", "c12"])
for row, name in enumerate(MODS):
    items = [QStandardItem("") for _ in range(13)]
    items[0].setText(name.removesuffix("_separator"))
    items[11].setText(str(row))
    for item in items:
        item.setData(row, ROLE + 1)  # mod index
        item.setData(row, ROLE + 4)  # priority
    model.appendRow(items)

window = QMainWindow()
central = QWidget()
layout, bar = QVBoxLayout(central), QHBoxLayout()
combo, search, view = QComboBox(), QLineEdit(), QTreeView()
combo.setObjectName("groupCombo")
combo.addItems(["No groups"])
search.setObjectName("modFilterEdit")
view.setObjectName("modList")
proxy = QSortFilterProxyModel(view)
proxy.setSourceModel(model)
view.setModel(proxy)
view.setSortingEnabled(True)
view.sortByColumn(11, Qt.SortOrder.AscendingOrder)  # it only nests in priority order
for i in [*range(1, 11), 12]:
    view.hideColumn(i)
bar.addWidget(combo)
bar.addWidget(search)
layout.addLayout(bar)
layout.addWidget(view)
window.setCentralWidget(central)
window.resize(560, 360)
window.show()

organizer = Organizer()
plugin = mo2_subgroups.createPlugin()
assert plugin.init(organizer)
organizer.ui(window)
result = {}


def check():
    controller = plugin._controller
    result["started"] = controller is not None
    if controller is not None:
        # nest the second group under the first, as its menu would
        controller.state.depths = {"Armor HD_separator": 1}
        controller.refresh()
        result["active"] = controller.active
        result["button"] = central.findChild(QPushButton, "mo2_subgroups_button") is not None
        view.expandAll()
        QApplication.processEvents()
        window.grab().save(sys.argv[2])
    app.quit()


QTimer.singleShot(800, check)
app.exec()
print(result)
for call, count in sorted(CALLS.items()):
    print(f"  {call} x{count}")
sys.exit(0 if result.get("started") and result.get("active") else 1)
