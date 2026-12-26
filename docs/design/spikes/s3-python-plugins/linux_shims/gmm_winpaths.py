"""Route Python plugins' Windows lookups into the current game's prefix.

Import and call install() before any plugin is imported. With no prefix (a
native game) everything behaves as the host normally does.
"""

import ntpath
import os
import re

import mobase
from PyQt6 import QtCore

# environment variable (upper case) -> Windows folder name
_VARS = {
    "USERPROFILE": "Profile",
    "APPDATA": "RoamingAppData",
    "LOCALAPPDATA": "LocalAppData",
    "PROGRAMDATA": "ProgramData",
    "ALLUSERSPROFILE": "ProgramData",
    "PROGRAMFILES": "ProgramFiles",
    "PROGRAMW6432": "ProgramFiles",
    "PROGRAMFILES(X86)": "ProgramFilesX86",
    "PUBLIC": "Public",
    "SYSTEMROOT": "Windows",
    "WINDIR": "Windows",
}


def _lookup(name):
    """Prefix path for a Windows variable name, or None."""
    folder = _VARS.get(name.upper()) if isinstance(name, str) else None
    return (mobase.gmm.windowsFolder(folder) or None) if folder else None


def _expandvars(path, _original=os.path.expandvars):
    if isinstance(path, str) and mobase.gmm.winePrefix():
        path = re.sub(r"%([^%]+)%", lambda m: _lookup(m[1]) or m[0], path)
        if path.startswith("/"):
            path = path.replace("\\", "/")
    return _original(path)


class _Environ(type(os.environ)):
    # lookups only: the process environment (and so launched games) is untouched
    def __getitem__(self, key):
        return _lookup(key) or super().__getitem__(key)


_Base = QtCore.QStandardPaths
_Location = _Base.StandardLocation
_LOCATIONS = {
    _Location.HomeLocation: "Profile",
    _Location.DocumentsLocation: "Documents",
    _Location.DesktopLocation: "Desktop",
    _Location.DownloadLocation: "Downloads",
    _Location.MusicLocation: "Music",
    _Location.PicturesLocation: "Pictures",
    _Location.MoviesLocation: "Videos",
    _Location.GenericDataLocation: "LocalAppData",
    _Location.GenericConfigLocation: "LocalAppData",
}


class _StandardPaths(_Base):
    @staticmethod
    def writableLocation(location):
        folder = _LOCATIONS.get(location)
        routed = mobase.gmm.windowsFolder(folder) if folder else ""
        return routed or _Base.writableLocation(location)

    @staticmethod
    def standardLocations(location):
        folder = _LOCATIONS.get(location)
        routed = mobase.gmm.windowsFolder(folder) if folder else ""
        return [routed] if routed else _Base.standardLocations(location)


def install():
    QtCore.QStandardPaths = _StandardPaths
    os.path.expandvars = _expandvars
    os.environ.__class__ = _Environ


def host_path(windows_path):
    """C:\\... as written in the prefix registry -> host path; else unchanged."""
    prefix = mobase.gmm.winePrefix()
    drive, rest = ntpath.splitdrive(windows_path)
    if not prefix or len(drive) != 2:
        return windows_path
    root = os.path.join(prefix, "dosdevices", drive.lower())
    if not os.path.isdir(root) and drive.lower() == "c:":
        root = os.path.join(prefix, "drive_c")
    if not os.path.isdir(root):
        return windows_path
    return root + rest.replace("\\", "/")
