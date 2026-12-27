# uibase

MO2's plugin library ([ModOrganizer2/modorganizer-uibase](https://github.com/ModOrganizer2/modorganizer-uibase),
LGPL-3.0-or-later), forked at `edc09d3` and ported to Linux. GMM distributes it
as GPL-3.0-or-later.

Rules (see [the design](../../docs/design/plugin-api-v3.md)):

* No upstream declaration is renamed, removed or re-signed.
* GMM additions live in `include/uibase/gmm/`.
* Linux replacements for Win32 code are `*_unix.cpp`; `tests/port_test.cpp`
  covers the ones that touch the user's files.

Known gaps:

* A process `HANDLE` carries a pid.
* `getFileVersion` / `getProductVersion` return empty (needs a PE reader).
* `memoizedlock.h`, `moassert.h` and `widgetutility.h` do not compile alone.
