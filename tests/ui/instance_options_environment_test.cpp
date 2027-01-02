#include "ui/instance_options/instance_options_widget.h"

#include "platform/platform.h"

#include <QApplication>
#include <QLineEdit>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTabWidget>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace {

int test_argc     = 1;
char test_argv0[] = "instance_options_environment_test";
char *test_argv[] = {test_argv0};

class ScopedEnvironmentVariable {
public:
  explicit ScopedEnvironmentVariable(const char *name) : name_(name) {
    if (const char *value = std::getenv(name_.c_str())) {
      was_set_        = true;
      previous_value_ = value;
    }
  }

  ~ScopedEnvironmentVariable() {
    if (was_set_)
      (void)engine::set_process_env_var(name_, previous_value_);
    else
      (void)engine::unset_process_env_var(name_);
  }

  bool set(const std::string &value) {
    return engine::set_process_env_var(name_, value);
  }

private:
  std::string name_;
  std::string previous_value_;
  bool was_set_ = false;
};

int find_environment_row(const QTableWidget *table, const QString &name) {
  for (int row = 0; row < table->rowCount(); ++row) {
    if (table->item(row, 0) && table->item(row, 0)->text() == name)
      return row;
  }
  return -1;
}

}  // namespace

TEST_CASE("instance options shows the effective environment without hiding values",
          "[ui][instance-options][environment]") {
  QApplication app(test_argc, test_argv);
  QTemporaryDir temp;
  REQUIRE(temp.isValid());

  ScopedEnvironmentVariable appdir("APPDIR");
  ScopedEnvironmentVariable pythonhome("PYTHONHOME");
  ScopedEnvironmentVariable pythonpath("PYTHONPATH");
  REQUIRE(appdir.set("/tmp/gmm-test.AppDir"));
  REQUIRE(pythonhome.set("/tmp/gmm-test/python"));
  REQUIRE(pythonpath.set("/tmp/gmm-test/pythonpath"));

  const auto root          = std::filesystem::path(temp.path().toStdString());
  const auto instance_root = root / "instance";
  const auto game_dir      = root / "game";
  std::filesystem::create_directories(instance_root / "overwrite");
  std::filesystem::create_directories(game_dir);

  qputenv("GMM_OPTIONS_TEST_INHERITED", "inherited value");
  ui::Instances::OptionsWidget widget(
      nullptr, nullptr, "test-game", "Test Game", game_dir, 0, instance_root, {},
      "direct", engine::DeployConfig{}, false,
      {"GMM_OPTIONS_TEST_OVERRIDE=visible=value"}, nullptr);

  auto *tabs = widget.findChild<QTabWidget *>();
  REQUIRE(tabs != nullptr);
  REQUIRE(tabs->count() == 2);
  REQUIRE(tabs->tabText(1) == QStringLiteral("Environment"));

  auto *table =
      widget.findChild<QTableWidget *>(QStringLiteral("instanceEnvironmentTable"));
  REQUIRE(table != nullptr);

  const int inherited_row =
      find_environment_row(table, QStringLiteral("GMM_OPTIONS_TEST_INHERITED"));
  REQUIRE(inherited_row >= 0);
  CHECK(table->item(inherited_row, 1)->text() == QStringLiteral("inherited value"));
  CHECK(table->item(inherited_row, 2)->text() == QStringLiteral("Inherited"));

  const int override_row =
      find_environment_row(table, QStringLiteral("GMM_OPTIONS_TEST_OVERRIDE"));
  REQUIRE(override_row >= 0);
  CHECK(table->item(override_row, 1)->text() == QStringLiteral("visible=value"));
  CHECK(table->item(override_row, 2)->text() == QStringLiteral("Executable override"));

  for (const auto &[name, value] : std::vector<std::pair<QString, QString>>{
           {QStringLiteral("PYTHONHOME"), QStringLiteral("/tmp/gmm-test/python")},
           {QStringLiteral("PYTHONPATH"),
            QStringLiteral("/tmp/gmm-test/pythonpath")}}) {
    const int row = find_environment_row(table, name);
    REQUIRE(row >= 0);
    CHECK(table->item(row, 1)->text() == value);
    CHECK(table->item(row, 2)->text() ==
          QStringLiteral("Removed by GMM (AppImage runtime)"));
  }

  for (const char *name : {"VK_DRIVER_FILES", "QTWEBENGINE_CHROMIUM_FLAGS"}) {
    const auto saved = engine::process_environment_overrides().find(name);
    if (saved == engine::process_environment_overrides().end())
      continue;
    const int row = find_environment_row(table, QString::fromLatin1(name));
    if (saved->second) {
      REQUIRE(row >= 0);
      CHECK(table->item(row, 1)->text() == QString::fromStdString(*saved->second));
    } else {
      CHECK(row == -1);
    }
  }

  (void)engine::unset_process_env_var("GMM_OPTIONS_TEST_INHERITED");
}
