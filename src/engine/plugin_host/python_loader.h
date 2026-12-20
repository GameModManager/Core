#pragma once

#include <string>

namespace engine {

class PluginLoader;

// Initialize the embedded Python interpreter and the gmm module.
// Safe to call multiple times - only initializes once.
bool python_init();

// Load trusted plugins only. Import executes arbitrary code with host
// permissions before registration, without sandboxing or signature checks.
// See docs/ABI.md for callback lifetimes and the discovery trust boundary.
// Lazily initializes the interpreter on first use (production startup never
// calls python_init() explicitly), so all callers benefit. Idempotent init.
// Returns true on success.
bool python_load_plugin(PluginLoader *loader, const std::string &path);

// Remove path-scoped callbacks before releasing Python references.
bool python_release_plugin(PluginLoader &loader, const std::string &path);

// UI thread only. Release the wrapper after rejection or widget destruction.
void release_python_preview(void *widget);

// Call on the initializing thread after stopping callback producers and joining workers.
void python_shutdown();

}  // namespace engine
