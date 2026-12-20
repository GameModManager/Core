#include "app/core.h"
#include "engine/deploy/launch/launcher.h"

int main(int argc, char *argv[]) {
  engine::dispatch_game_launch(argc > 0 ? argv[0] : nullptr);
  Core::Application app(argc, argv);
  // No QWebEngineProfile setup here (Workspace-2vmp): touching the default
  // profile initializes Chromium, so the NoPersistentCookies policy is
  // applied lazily on first WebViewDescriptionRenderer construction
  // instead. Startups that never open a description view never pay for it.
  return app.run();
}