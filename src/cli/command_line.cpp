#include "cli/command_line.h"

#include <QCoreApplication>
#include <cstdio>

namespace cli {

CommandLine::CommandLine(int /*argc*/, char ** /*argv*/) {
  parser_.setApplicationDescription("GameModManager - Cross-platform game mod manager");
  parser_.addVersionOption();

  QCommandLineOption helpOpt("help", "Show this help message");
  QCommandLineOption helpShort("h", "Show this help message");
  parser_.addOption(helpOpt);
  parser_.addOption(helpShort);

  QCommandLineOption cliOpt({"c", "cli"},
                            "CLI interaction mode (no main window); with --exe "
                            "it launches directly");
  parser_.addOption(cliOpt);
  QCommandLineOption launcherOpt(
      "launcher",
      "In CLI mode, show a small popup with the game PID and a Kill button");
  parser_.addOption(launcherOpt);

  // MO2 CommandLine global options (commandline.cpp:317-329). -i and -p are
  // the short halves of --instance and --profile, so each pair is ONE option.
  QCommandLineOption multipleOpt("multiple",
                                 "Allow multiple GameModManager processes to run");
  QCommandLineOption pickOpt("pick", "Show the select instance dialog on startup");
  QCommandLineOption logsOpt("logs", "Duplicate the log stream to stdout");
  parser_.addOption(multipleOpt);
  parser_.addOption(pickOpt);
  parser_.addOption(logsOpt);

  QCommandLineOption instanceOpt({"i", "instance"}, "Load specific instance by name",
                                 "name");
  parser_.addOption(instanceOpt);

  QCommandLineOption profileOpt({"p", "profile"}, "Load specific profile by name",
                                "name");
  parser_.addOption(profileOpt);

  QCommandLineOption launchOpt("launch", "Launch game directly (headless mode)");
  parser_.addOption(launchOpt);

  QCommandLineOption listGamesOpt(
      "list-games", "Print the supported games per source as JSON to stdout and exit");
  parser_.addOption(listGamesOpt);

  QCommandLineOption exeOpt("exe", "Executable path relative to game dir", "path");
  parser_.addOption(exeOpt);

  QCommandLineOption argsOpt(
      "args", "Extra game arguments (shell-quoted, e.g. --args '-a \"b c\"')", "args");
  parser_.addOption(argsOpt);

  QCommandLineOption envOpt("env", "Environment override KEY=VALUE (repeatable)",
                            "KEY=VALUE");
  parser_.addOption(envOpt);

  QCommandLineOption cwdOpt("cwd", "Working directory (game-relative or absolute)",
                            "path");
  parser_.addOption(cwdOpt);

  QCommandLineOption nxmOpt("handle-nxm", "Handle an nxm:// download link", "url");
  parser_.addOption(nxmOpt);

  QCommandLineOption gmmOpt("handle-gmm", "Handle a gmm:// download link", "url");
  parser_.addOption(gmmOpt);

  QCommandLineOption modlOpt("handle-modl", "Handle a modl:// download link", "url");
  parser_.addOption(modlOpt);
}

bool CommandLine::parse() {
  parser_.process(*QCoreApplication::instance());

  args_.show_help = parser_.isSet("help") || parser_.isSet("h");
  // --launch is kept as a legacy alias for plain CLI mode; --launcher adds
  // the small monitoring popup on top of it.
  args_.launcher = parser_.isSet("launcher");
  args_.cli = parser_.isSet("cli") || parser_.isSet("c") || parser_.isSet("launch") ||
              args_.launcher;
  args_.headless    = args_.cli;
  args_.list_games  = parser_.isSet("list-games");
  args_.multiple    = parser_.isSet("multiple");
  args_.pick        = parser_.isSet("pick");
  args_.logs        = parser_.isSet("logs");
  args_.handle_nxm  = parser_.isSet("handle-nxm");
  args_.handle_gmm  = parser_.isSet("handle-gmm");
  args_.handle_modl = parser_.isSet("handle-modl");

  if (parser_.isSet("instance"))
    args_.instance_name = parser_.value("instance");

  if (parser_.isSet("profile"))
    args_.profile_name = parser_.value("profile");

  if (parser_.isSet("exe"))
    args_.exe_path = parser_.value("exe");

  args_.has_launch_args = parser_.isSet("args");
  args_.has_launch_env  = parser_.isSet("env");
  args_.has_launch_cwd  = parser_.isSet("cwd");
  if (args_.has_launch_args)
    args_.launch_args = parser_.value("args");
  if (args_.has_launch_env)
    args_.launch_env = parser_.values("env");
  if (args_.has_launch_cwd)
    args_.launch_cwd = parser_.value("cwd");

  if (parser_.isSet("handle-nxm"))
    args_.nxm_url = parser_.value("handle-nxm");

  if (parser_.isSet("handle-gmm"))
    args_.gmm_url = parser_.value("handle-gmm");

  if (parser_.isSet("handle-modl"))
    args_.modl_url = parser_.value("handle-modl");

  if (args_.show_help) {
    // ANSI color codes
    constexpr const char *R = "\033[31m";        // red - headers
    constexpr const char *G = "\033[32m";        // green - short flags
    constexpr const char *O = "\033[38;5;208m";  // orange - long flags
    constexpr const char *B = "\033[34m";        // blue - variables
    constexpr const char *D = "\033[0m";         // default reset

    // Header
    fprintf(stdout, "%sUsage:%s\n", R, D);
    fprintf(stdout, "  gamemodmanager [options]\n\n");

    // Examples
    fprintf(stdout, "%sExamples:%s\n", R, D);
    fprintf(stdout, "  gamemodmanager                         # Start GUI with "
                    "last-used instance\n");
    fprintf(stdout,
            "  gamemodmanager %s--instance%s %s<path>%s   Start GUI with a "
            "specific instance\n",
            O, D, B, D);
    fprintf(stdout,
            "  gamemodmanager %s--list-games%s         # Supported games per "
            "source, as JSON on stdout\n",
            O, D);
    fprintf(stdout,
            "  gamemodmanager %s--handle-nxm%s %s<url>%s      # Handle an "
            "nxm:// download link\n",
            O, D, B, D);
    fprintf(stdout,
            "  gamemodmanager %s--handle-gmm%s %s<url>%s      # Handle a "
            "gmm:// download link\n",
            O, D, B, D);
    fprintf(stdout,
            "  gamemodmanager %s--handle-modl%s %s<url>%s     # Handle a "
            "modl:// download link\n",
            O, D, B, D);
    fprintf(stdout,
            "  gamemodmanager %s--launch%s %s--instance%s %s<path>%s "
            "%s--exe%s %s<path>%s\n",
            O, D, O, D, B, D, O, D, B, D);
    fprintf(stdout, "                                # Launch game headless\n");
    fprintf(stdout,
            "  gamemodmanager %s--launch%s %s--instance%s %s<path>%s "
            "%s--exe%s %s<path>%s\n",
            O, D, O, D, B, D, O, D, B, D);
    fprintf(
        stdout,
        "    %s--args%s %s<args>%s %s--env%s %s<KEY=VALUE>%s %s--cwd%s %s<path>%s\n", O,
        D, B, D, O, D, B, D, O, D, B, D);
    fprintf(stdout, "        # Headless launch with args/env/cwd overrides\n");
    fprintf(stdout,
            "  (Explicit %s--args%s/%s--env%s/%s--cwd%s win over the matching "
            "instance.toml executables entry for that field;\n",
            O, D, O, D, O, D);
    fprintf(stdout, "   without flags the entry is used.)\n\n");

    // Options
    fprintf(stdout, "%sOptions:%s\n", R, D);
    fprintf(stdout, "  %s-h%s, %s--help%s          Show this help message\n", G, D, O,
            D);
    fprintf(stdout, "  %s-v%s, %s--version%s       Show version information\n", G, D, O,
            D);
    fprintf(stdout, "  %s-i%s, %s--instance%s %s<path>%s Instance path or name\n", G, D,
            O, D, B, D);
    fprintf(stdout, "  %s-p%s, %s--profile%s %s<name>%s   Profile to load at startup\n",
            G, D, O, D, B, D);
    fprintf(stdout, "  %s--multiple%s         Allow multiple GMM processes to run\n", O,
            D);
    fprintf(stdout,
            "  %s--pick%s             Show the select instance dialog on startup\n", O,
            D);
    fprintf(stdout, "  %s--logs%s             Duplicate the log stream to stdout\n", O,
            D);
    fprintf(stdout,
            "  %s-c%s, %s--cli%s         CLI interaction mode (no main window)\n", G, D,
            O, D);
    fprintf(stdout,
            "  %s--launcher%s          In CLI mode, show a small popup with the game "
            "PID and Kill\n",
            O, D);
    fprintf(stdout, "  %s--launch%s            Legacy alias for --cli\n", O, D);
    fprintf(stdout,
            "  %s--list-games%s        Supported games per source, as JSON on "
            "stdout\n",
            O, D);
    fprintf(stdout,
            "  %s--exe%s %s<path>%s      Executable path relative to game "
            "dir\n",
            O, D, B, D);
    fprintf(stdout, "  %s--args%s %s<args>%s     Extra game arguments (shell-quoted)\n",
            O, D, B, D);
    fprintf(stdout, "  %s--env%s %s<KEY=VALUE>%s  Environment override (repeatable)\n",
            O, D, B, D);
    fprintf(stdout,
            "  %s--cwd%s %s<path>%s      Working directory (game-rel. or "
            "absolute)\n",
            O, D, B, D);
    fprintf(stdout,
            "  %s--handle-nxm%s %s<url>%s  Handle an nxm:// download "
            "link\n",
            O, D, B, D);
    fprintf(stdout,
            "  %s--handle-gmm%s %s<url>%s  Handle a gmm:// download "
            "link\n",
            O, D, B, D);
    fprintf(stdout,
            "  %s--handle-modl%s %s<url>%s  Handle a modl:// download "
            "link\n",
            O, D, B, D);

    should_exit_ = true;
    exit_code_   = 0;
    return false;
  }

  return true;
}

const ParsedArgs &CommandLine::args() const {
  return args_;
}

bool CommandLine::should_exit() const {
  return should_exit_;
}

int CommandLine::exit_code() const {
  return exit_code_;
}

}  // namespace cli
