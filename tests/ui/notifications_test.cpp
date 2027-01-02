#include "ui/controllers/notifications_controller.h"
#include "ui/widgets/main_toolbar.h"
#include "ui/widgets/notifications_dialog.h"
#include "ui/widgets/status_bar.h"

#include <QApplication>
#include <QCoreApplication>
#include <QLayout>
#include <QPushButton>
#include <QSignalSpy>
#include <QTextBrowser>
#include <QTreeWidget>

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <thread>
#include <vector>

namespace {

void ensure_app() {
  if (QCoreApplication::instance())
    return;
  qputenv("QT_QPA_PLATFORM", "offscreen");
  static int argc     = 1;
  static char argv0[] = "notifications_test";
  static char *argv[] = {argv0, nullptr};
  // Heap-allocate without deleting at static-destruction time so QtGui post
  // routines never fire after process teardown begins (matches other Qt tests).
  (void)new QApplication(argc, argv);
  QCoreApplication::setOrganizationName("GameModManager");
  QCoreApplication::setApplicationName("GameModManager");
}

}  // namespace

TEST_CASE("NotificationsDialog renders empty state, details, and guided fix",
          "[ui][notifications]") {
  ensure_app();

  ui::NotificationsDialog empty_dlg({}, {});
  CHECK_FALSE(empty_dlg.has_problems());
  REQUIRE(empty_dlg.problems_widget()->topLevelItemCount() == 1);
  CHECK(empty_dlg.problems_widget()->topLevelItem(0)->text(0).contains(
      "no notifications"));

  bool fixed      = false;
  int refresh_cnt = 0;
  auto make_list  = [&] {
    std::vector<engine::DiagnoseRegistry::Problem> out;
    if (!fixed) {
      engine::DiagnoseRegistry::Problem p;
      p.short_description = "Overwrite has files";
      p.full_description  = "<p>Move files out of <b>Overwrite</b>.</p>";
      p.has_guided_fix    = 1;
      p.start_guided_fix  = [&] { fixed = true; };
      out.push_back(std::move(p));
    }
    engine::DiagnoseRegistry::Problem p2;
    p2.short_description = "Form 43 plugin";
    p2.full_description  = "<p>Re-save in CK.</p>";
    out.push_back(std::move(p2));
    return out;
  };

  ui::NotificationsDialog dlg(make_list(), [&] {
    ++refresh_cnt;
    return make_list();
  });
  CHECK(dlg.has_problems());
  REQUIRE(dlg.problems_widget()->topLevelItemCount() == 2);
  CHECK(dlg.description_browser()->toPlainText().contains("Overwrite"));
  CHECK(dlg.problems_widget()->topLevelItem(1)->text(1) == "No guided fix");

  auto *fix_btn =
      qobject_cast<QPushButton *>(dlg.problems_widget()->itemWidget(
          dlg.problems_widget()->topLevelItem(0), 1));
  REQUIRE(fix_btn != nullptr);
  fix_btn->click();

  CHECK(fixed);
  CHECK(refresh_cnt == 1);
  REQUIRE(dlg.problems_widget()->topLevelItemCount() == 1);
  CHECK(dlg.problems_widget()->topLevelItem(0)->text(0) == "Form 43 plugin");
}

TEST_CASE("MainToolbar badge and StatusBar sync notification state",
          "[ui][notifications]") {
  ensure_app();

  ui::MainToolbar toolbar;
  auto *btn = toolbar.notifications_button();
  REQUIRE(btn != nullptr);
  CHECK_FALSE(btn->isEnabled());
  CHECK(toolbar.notification_count() == 0);
  CHECK(btn->toolTip().contains("no notifications"));

  toolbar.set_notification_count(3);
  CHECK(btn->isEnabled());
  CHECK(toolbar.notification_count() == 3);
  CHECK(btn->toolTip().contains("3"));
  CHECK_FALSE(btn->icon().pixmap(32, 32).isNull());

  toolbar.set_notification_count(12);
  CHECK(btn->isEnabled());
  CHECK(toolbar.notification_count() == 12);
  CHECK(btn->toolTip().contains("12"));

  auto *help_btn = toolbar.help_button();
  REQUIRE(help_btn != nullptr);
  auto *exec_btn = toolbar.add_exec_button(QStringLiteral("SKSE"), QIcon());
  REQUIRE(exec_btn != nullptr);
  auto *layout = toolbar.layout();
  REQUIRE(layout != nullptr);
  const int exec_idx  = layout->indexOf(exec_btn);
  const int notif_idx = layout->indexOf(btn);
  const int help_idx  = layout->indexOf(help_btn);
  CHECK(exec_idx >= 0);
  CHECK(exec_idx < notif_idx);
  CHECK(notif_idx < help_idx);

  ui::StatusBar bar;
  CHECK_FALSE(bar.has_notifications());
  bar.set_notifications(true);
  CHECK(bar.has_notifications());
  bar.set_notifications(false);
  CHECK_FALSE(bar.has_notifications());
}

TEST_CASE("NotificationsController debounces and coalesces async checks",
          "[ui][notifications]") {
  ensure_app();

  std::atomic<int> calls{0};
  ui::NotificationsController ctrl(
      [&](const engine::DiagnosticSnapshot &, const engine::DiagnosticActions &) {
        const int n = ++calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        std::vector<engine::DiagnoseRegistry::Problem> out;
        engine::DiagnoseRegistry::Problem p;
        p.short_description = "Problem " + std::to_string(n);
        out.push_back(std::move(p));
        return out;
      },
      30);

  QSignalSpy spy(&ctrl, &ui::NotificationsController::problems_updated);
  ctrl.schedule_check();
  ctrl.schedule_check();
  ctrl.schedule_check();

  REQUIRE(spy.wait(1000));
  CHECK(calls.load() == 1);
  CHECK(ctrl.problem_count() == 1);
}
