#pragma once

#include <memory>
#include <string>

#include <QApplication>
#include <QPointer>
#include <QString>
#include <QStringList>

#include <filesystem>

#include "cli/command_line.h"

namespace engine {
class Platform;
class PluginLoader;
class ThemeManager;
class StyleManager;
class ManagedGames;
class MultiProcess;
}  // namespace engine

namespace ui {
class MainWindow;
class PluginV3Backend;
}
namespace plugin_v3 {
class Host;
}

namespace Core {

class Application {
public:
  Application(int &argc, char **argv);
  ~Application();

  int run();

private:
  class DesktopApplication final : public QApplication {
  public:
    using QApplication::QApplication;
    bool event(QEvent *event) override;
    void attach(ui::MainWindow &window);
    QStringList links;

  private:
    void drain_links();
    QPointer<ui::MainWindow> target_;
  } app_;
  cli::CommandLine command_line_;

  std::unique_ptr<engine::Platform> platform_;
#ifdef GMM_PLUGIN_API_V3
  // Declared before the loader: its plugins call into both until it is gone.
  std::unique_ptr<ui::PluginV3Backend> v3_backend_;
  std::unique_ptr<plugin_v3::Host> v3_host_;
  void attach_plugins(ui::MainWindow &window);
  void plugins_ui_ready(ui::MainWindow &window);
#else
  void attach_plugins(ui::MainWindow &) {}
  void plugins_ui_ready(ui::MainWindow &) {}
#endif
  std::unique_ptr<engine::PluginLoader> plugin_loader_;
  std::unique_ptr<engine::ThemeManager> theme_manager_;
  std::unique_ptr<engine::StyleManager> style_manager_;

  QString native_style_name_;
  std::string pending_url_;
  // Instance root whose per-instance settings were applied at startup
  // (Workspace-jagw). Empty when no instance was resolvable yet (first run);
  // run() reconciles it against the actually loaded instance and restarts
  // when the effective disabled-plugins differ.
  std::filesystem::path startup_instance_root_;
  // Applies the effective (per-instance with global fallback) Qt style /
  // QSS theme for instance_root to the live QApplication.
  void apply_effective_appearance(const std::filesystem::path &instance_root);
  // True when the constructor detected a CLI error (e.g. conflicting
  // --handle-* flags) and run() should exit immediately with
  // early_exit_code_. The QApplication ctor is not allowed to return values.
  bool early_exit_     = false;
  int early_exit_code_ = 0;
};

}  // namespace Core
