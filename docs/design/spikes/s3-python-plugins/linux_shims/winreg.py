"""`winreg` for non-Windows hosts: there is no registry, so every key is missing.

Plugins that probe the registry for installed games then find none there,
instead of failing to import.
"""

HKEY_CLASSES_ROOT = 0x80000000
HKEY_CURRENT_USER = 0x80000001
HKEY_LOCAL_MACHINE = 0x80000002
HKEY_USERS = 0x80000003
KEY_READ = 0x20019
KEY_WOW64_32KEY = 0x0200
KEY_WOW64_64KEY = 0x0100
REG_SZ = 1


def _missing(*args, **kwargs):
    raise FileNotFoundError("no Windows registry on this platform")


OpenKey = OpenKeyEx = QueryValueEx = QueryValue = _missing
QueryInfoKey = EnumKey = EnumValue = ConnectRegistry = _missing


def CloseKey(key):
    pass
