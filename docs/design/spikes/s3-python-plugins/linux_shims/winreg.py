"""Read-only `winreg` over the current prefix's registry files.

HKEY_LOCAL_MACHINE comes from system.reg, HKEY_CURRENT_USER from user.reg.
Without a prefix every key is missing. Drive paths are returned as host paths.
"""

import functools
import os
import re

import gmm_winpaths
import mobase

HKEY_CLASSES_ROOT = 0x80000000
HKEY_CURRENT_USER = 0x80000001
HKEY_LOCAL_MACHINE = 0x80000002
HKEY_USERS = 0x80000003
KEY_READ = 0x20019
KEY_WOW64_32KEY = 0x0200
KEY_WOW64_64KEY = 0x0100
REG_SZ, REG_EXPAND_SZ, REG_BINARY, REG_DWORD, REG_MULTI_SZ = 1, 2, 3, 4, 7

_FILES = {HKEY_LOCAL_MACHINE: "system.reg", HKEY_CURRENT_USER: "user.reg"}
_ESCAPES = {"\\": "\\", '"': '"', "n": "\n", "r": "\r", "t": "\t", "0": "\0"}
_STRING = r'"((?:[^"\\]|\\.)*)"'
_VALUE = re.compile(r"^(?:@|" + _STRING + r")=(.*)$")


def _unescape(text):
    def one(m):
        if m[1].startswith("x"):
            return chr(int(m[1][1:], 16))
        return _ESCAPES.get(m[1], m[1])

    text = re.sub(r"\\(x[0-9a-fA-F]{1,4}|.)", one, text)
    # Wine escapes UTF-16 units: join surrogate pairs
    return text.encode("utf-16", "surrogatepass").decode("utf-16", "replace")


def _decode(data):
    if m := re.match(r"^(?:str\((\d)\):)?" + _STRING + "$", data):
        value, kind = _unescape(m[2]), int(m[1] or REG_SZ)
        if kind == REG_MULTI_SZ:
            value = [v for v in value.split("\0") if v]
        return value, kind
    if data.startswith("dword:"):
        return int(data[6:], 16), REG_DWORD
    if m := re.match(r"^hex(?:\(([0-9a-f]+)\))?:(.*)$", data):
        raw = bytes(int(b, 16) for b in m[2].split(",") if b.strip())
        return raw, int(m[1], 16) if m[1] else REG_BINARY
    raise ValueError(data)


def _load(path):
    """{lower-case key path: (key path, {lower name: (name, value, type)})}"""
    stat = os.stat(path)
    return _parse(path, stat.st_mtime_ns, stat.st_size)


@functools.lru_cache(maxsize=4)  # system.reg is megabytes; reparse only on change
def _parse(path, mtime_ns, size):
    keys, values, pending = {}, None, ""
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = pending + line.strip()
            if line.endswith("\\") and "=hex" in line:
                pending = line[:-1]
                continue
            pending = ""
            if line.startswith("["):
                name = _unescape(line[1 : line.rindex("]")])
                values = keys.setdefault(name.lower(), (name, {}))[1]
            elif values is not None and (m := _VALUE.match(line)):
                try:
                    value, kind = _decode(m[2])
                except ValueError:
                    continue
                name = _unescape(m[1] or "")
                values[name.lower()] = (name, value, kind)
    return keys


class _Key:
    def __init__(self, hive, path):
        self.hive, self.path = hive, path

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def Close(self):
        pass


def _keys(hive):
    prefix = mobase.gmm.winePrefix()
    if prefix and hive in _FILES:
        path = os.path.join(prefix, _FILES[hive])
        if os.path.isfile(path):
            return _load(path)
    raise FileNotFoundError("no registry for this key")


def OpenKey(key, sub_key, reserved=0, access=KEY_READ):
    hive = key.hive if isinstance(key, _Key) else key
    parts = [key.path] if isinstance(key, _Key) else []
    path = "\\".join(p for p in parts + [(sub_key or "").strip("\\")] if p)
    keys = _keys(hive)
    # the 32-bit view of HKLM\Software is stored under Wow6432Node
    head, _, rest = path.partition("\\")
    if (
        access & KEY_WOW64_32KEY
        and hive == HKEY_LOCAL_MACHINE
        and head.lower() == "software"
        and not rest.lower().startswith("wow6432node")
    ):
        path = "\\".join(p for p in (head, "Wow6432Node", rest) if p)
    low = path.lower()
    if low and low not in keys and not any(k.startswith(low + "\\") for k in keys):
        raise FileNotFoundError(path)
    return _Key(hive, path)


OpenKeyEx = OpenKey


def ConnectRegistry(computer, key):
    return key


def CloseKey(key):
    pass


def _values(key):
    keys = _keys(key.hive)
    return keys.get(key.path.lower(), ("", {}))[1]


def _subkeys(key):
    base = key.path.lower() + "\\" if key.path else ""
    found = {}
    for low, (name, _) in _keys(key.hive).items():
        if low.startswith(base) and len(low) > len(base):
            child = name[len(base) :].split("\\")[0]
            found.setdefault(child.lower(), child)
    return list(found.values())


def _out(value, kind):
    if kind in (REG_SZ, REG_EXPAND_SZ):
        value = gmm_winpaths.host_path(value)
    return value, kind


def QueryValueEx(key, name):
    try:
        _, value, kind = _values(key)[(name or "").lower()]
    except KeyError:
        raise FileNotFoundError(name) from None
    return _out(value, kind)


def EnumKey(key, index):
    try:
        return _subkeys(key)[index]
    except IndexError:
        raise OSError("no more data") from None


def EnumValue(key, index):
    try:
        name, value, kind = list(_values(key).values())[index]
    except IndexError:
        raise OSError("no more data") from None
    return (name, *_out(value, kind))


def QueryInfoKey(key):
    return len(_subkeys(key)), len(_values(key)), 0
