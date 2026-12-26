"""Windows lookups from Python plugins must land in the game's prefix."""

import os
import tempfile
import unittest

import gmm_winpaths
import mobase

gmm_winpaths.install()

import winreg  # noqa: E402  the stand-in, after install()

from PyQt6.QtCore import QStandardPaths  # noqa: E402  as a plugin would

_SYSTEM_REG = r"""WINE REGISTRY Version 2

[Software\\Wow6432Node\\Vendor\\Game] 1700000000
#time=1d
"Installed Path"="C:\\Games\\The \"Game\"\\"
"Version"=dword:0000002a
@="default"

[Software\\Wow6432Node\\Vendor\\Other] 1700000000

[Software\\GMMTest] 1798327548
#time=1dd95907089ae2a
"Installed Path"="C:\\Games\\T\xebst \"q\" \x03a9ab\\"
"Multi"=str(7):"a\0b\0"
"Expand"=str(2):"%ProgramFiles%\\x"
"Emoji"="\xd83d\xde00!"
"\xdcn\xef"="\x00e91"
"""


class PrefixRouting(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.prefix = os.path.join(self.tmp.name, "pfx")
        self.user = os.path.join(self.prefix, "drive_c", "users", "steamuser")
        os.makedirs(self.user)
        with open(os.path.join(self.prefix, "system.reg"), "w") as f:
            f.write(_SYSTEM_REG)
        mobase.gmm.setWinePrefix(self.tmp.name)

    def tearDown(self):
        mobase.gmm.setWinePrefix("")
        self.tmp.cleanup()

    def location(self, name):
        return QStandardPaths.writableLocation(
            getattr(QStandardPaths.StandardLocation, name)
        )

    def test_standard_paths(self):
        self.assertEqual(self.location("DocumentsLocation"), self.user + "/Documents")
        self.assertEqual(self.location("HomeLocation"), self.user)

    def test_environment_and_expandvars(self):
        local = self.user + "/AppData/Local"
        self.assertEqual(os.getenv("LOCALAPPDATA"), local)
        self.assertEqual(os.environ["ProgramData"], self.prefix + "/drive_c/ProgramData")
        self.assertEqual(os.path.expandvars(r"%LocalAppData%\A\b"), local + "/A/b")

    def test_process_environment_untouched(self):
        self.assertNotIn("LOCALAPPDATA", dict(os.environ))

    def test_known_folder(self):
        folders = mobase.utils.KnownFolder
        self.assertEqual(
            str(mobase.utils.getKnownFolder(folders.Documents).absolutePath()),
            self.user + "/Documents",
        )
        self.assertEqual(
            mobase.utils.getOptionalKnownFolder(folders.SavedGames),
            self.user + "/Saved Games",
        )

    def test_registry(self):
        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE, r"software\wow6432node\vendor\game"
        ) as key:
            path, kind = winreg.QueryValueEx(key, "installed path")
            self.assertEqual(path, self.prefix + '/drive_c/Games/The "Game"/')
            self.assertEqual(kind, winreg.REG_SZ)
            self.assertEqual(winreg.QueryValueEx(key, "Version")[0], 42)
            self.assertEqual(winreg.QueryValueEx(key, "")[0], "default")
        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE, r"Software\Wow6432Node\Vendor"
        ) as key:
            self.assertEqual(winreg.QueryInfoKey(key)[0], 2)
            self.assertEqual(winreg.EnumKey(key, 1), "Other")
        with self.assertRaises(FileNotFoundError):
            winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"Software\Nope")

    def test_registry_as_wine_writes_it(self):
        hklm = winreg.HKEY_LOCAL_MACHINE
        with winreg.OpenKey(hklm, r"Software\GMMTest") as key:
            q = lambda name: winreg.QueryValueEx(key, name)[0]
            self.assertEqual(
                q("Installed Path"), self.prefix + '/drive_c/Games/T\u00ebst "q" \u03a9ab/'
            )
            self.assertEqual(q("Multi"), ["a", "b"])
            self.assertEqual(q("Emoji"), "\U0001f600!")
            self.assertEqual(q("\u00dcn\u00ef"), "\u00e91")

    def test_32bit_view(self):
        access = winreg.KEY_READ | winreg.KEY_WOW64_32KEY
        with winreg.OpenKey(
            winreg.HKEY_LOCAL_MACHINE, r"Software\Vendor\Game", 0, access
        ) as key:
            self.assertEqual(winreg.QueryValueEx(key, "Version")[0], 42)

    def test_no_prefix_is_native(self):
        mobase.gmm.setWinePrefix("")
        self.assertIsNone(os.getenv("LOCALAPPDATA"))
        self.assertNotIn("drive_c", self.location("DocumentsLocation"))
        with self.assertRaises(FileNotFoundError):
            winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, "Software")


class BasicGames(unittest.TestCase):
    """No unmodified MO2 game plugin may look for user files in the Linux home."""

    def test_no_game_escapes_the_prefix(self):
        import basic_games

        games = [
            p
            for p in basic_games.createPlugins()
            if isinstance(p, mobase.IPluginGame)
        ]
        with tempfile.TemporaryDirectory() as tmp:
            home = os.path.join(tmp, "linux-home")
            prefix = os.path.join(tmp, "pfx")
            os.makedirs(home)
            os.makedirs(os.path.join(prefix, "drive_c", "users", "steamuser"))
            old_home, os.environ["HOME"] = os.environ.get("HOME", ""), home
            mobase.gmm.setWinePrefix(prefix)
            inside, leaked = 0, []
            try:
                for game in games:
                    for call in (game.documentsDirectory, game.savesDirectory):
                        path = call().absolutePath()
                        if path.startswith(prefix):
                            inside += 1
                        elif path.startswith(home):
                            leaked.append((game.gameShortName(), path))
            finally:
                mobase.gmm.setWinePrefix("")
                os.environ["HOME"] = old_home
        self.assertEqual(leaked, [])
        self.assertGreater(inside, 20)
        print(f"\n{len(games)} games, {inside} paths routed into the prefix")


if __name__ == "__main__":
    unittest.main()
