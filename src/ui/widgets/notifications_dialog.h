#pragma once

#include "engine/plugin_host/diagnose_registry.h"

#include <QDialog>

#include <functional>
#include <vector>

class QTextBrowser;
class QTreeWidget;

namespace ui {

// MO2 ProblemsDialog parity (problemsdialog.{h,cpp,ui}): displays active
// notifications from DiagnoseRegistry and built-in checks, with a per-row
// guided Fix button (or "No guided fix") and a rich-text description pane.
class NotificationsDialog : public QDialog {
  Q_OBJECT
public:
  using RefreshFn = std::function<std::vector<engine::DiagnoseRegistry::Problem>()>;

  explicit NotificationsDialog(std::vector<engine::DiagnoseRegistry::Problem> problems,
                               RefreshFn refresh_fn, QWidget *parent = nullptr);
  ~NotificationsDialog() override;

  [[nodiscard]] bool has_problems() const { return has_problems_; }
  [[nodiscard]] QTreeWidget *problems_widget() const { return problems_widget_; }
  [[nodiscard]] QTextBrowser *description_browser() const { return description_text_; }

  void set_problems(std::vector<engine::DiagnoseRegistry::Problem> problems);

private:
  void populate();
  void on_selection_changed();
  void run_fix(size_t index);

  std::vector<engine::DiagnoseRegistry::Problem> problems_;
  RefreshFn refresh_fn_;
  bool has_problems_ = false;

  QTreeWidget *problems_widget_   = nullptr;
  QTextBrowser *description_text_ = nullptr;
};

}  // namespace ui
