#pragma once

#include <QDialog>

#include "plugin_v3/host.h"

namespace ui {

// The v3 plugins: switch them on and off, edit their settings, and see why one
// cannot run.
class PluginV3Dialog : public QDialog {
  Q_OBJECT

public:
  PluginV3Dialog(plugin_v3::Host &host, QWidget *parent);
};

}  // namespace ui
