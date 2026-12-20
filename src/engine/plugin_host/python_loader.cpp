#include "engine/plugin_host/python_loader.h"
#include "engine/events/event_bus.h"
#include "engine/index/conflict_index.h"
#include "engine/instance/instance.h"
#include "engine/mod/model/mod.h"
#include "engine/mod/model/profile.h"
#include "engine/log/logger.h"
#include "engine/vfs/path_resolver.h"
#include "engine/game/registry/game_features/game_feature_registry.h"
#include "engine/game/registry/game_registration_sink.h"
#include "engine/game/saves/save_reader.h"
#include "engine/pipeline/pipeline.h"
#include "engine/plugin_host/deploy_strategy_registry.h"
#include "engine/plugin_host/diagnose_registry.h"
#include "engine/plugin_host/diagnostics_registry.h"
#include "engine/plugin_host/file_mapper_registry.h"
#include "engine/plugin_host/hook_registry.h"
#include "engine/plugin_host/order_encoding_registry.h"
#include "engine/plugin_host/plugin_loader.h"
#include "engine/plugin_host/plugin_settings_registry.h"
#include "engine/plugin_host/requirements_registry.h"
#include "engine/plugin_host/save_parser_registry.h"
#include "engine/plugin_host/tool_registry.h"
#include "engine/sort/sorter/abi.h"
#include "engine/sort/sorter/registry.h"
#include "ui/preview/preview_registry.h"

#include "gmm_abi_v2.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <functional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <pybind11/embed.h>
#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>
#include <vector>

namespace py = pybind11;

// -- Diagnostics bridge: a Python callable (plugin_name) -> list[str] bridged
//    to the ABI GmmDiagnosticsFn the engine registry expects. Providers are
//    owned here (they hold py::object) and cleared on interpreter shutdown.

namespace {

// Fallback destruction order for embedders that omit explicit shutdown:
// restore the startup GIL, destroy all providers, then finalize Python.
std::unique_ptr<py::scoped_interpreter> s_interpreter;
std::thread::id startup_thread;

// Registries without path removal (sort, stages, tools and animation)
// must never retain a provider address. Their opaque handles
// expire on unload and cannot alias a newly allocated provider on reload.
struct Providers {
  engine::PluginLoader *loader = nullptr;
  std::string package;
  bool has_settings = false;
  // Only accepted tools belong to this plugin, including menu-only entries.
  std::vector<std::pair<std::string, std::string>> tools;
  std::unordered_map<void *, std::shared_ptr<void>> handles;

  template <class T> void *retain(std::unique_ptr<T> provider) {
    if (next_handle == UINTPTR_MAX)
      throw py::value_error("Python provider handle space exhausted");
    void *handle = reinterpret_cast<void *>(++next_handle);
    handles.emplace(handle, std::move(provider));
    return handle;
  }

private:
  inline static std::uintptr_t next_handle = 0;
};

// Node addresses remain stable across rehashes. Publish only after insertion
// and remove owned registry entries before extracting the node.
std::unordered_map<std::string, Providers> loaded_providers;

template <class T> std::shared_ptr<T> resolve_provider(void *handle) {
  for (const auto &entry : loaded_providers) {
    const auto &handles = entry.second.handles;
    auto it = handles.find(handle);
    if (it != handles.end())
      return std::static_pointer_cast<T>(it->second);
  }
  return nullptr;
}

void write_diagnostics(const char *plugin_name, const std::vector<std::string> &messages,
                       char *buffer, size_t capacity) {
  size_t used = 0;
  size_t dropped = 0;
  for (const auto &msg : messages) {
    // A final message can consume the last byte with its own NUL.
    if (msg.empty() || msg.find('\0') != std::string::npos ||
        msg.size() >= capacity - used) {
      ++dropped;
      continue;
    }
    std::memcpy(buffer + used, msg.c_str(), msg.size() + 1);
    used += msg.size() + 1;
  }
  if (used < capacity)
    buffer[used] = '\0';
  if (dropped)
    engine::Logger::instance().warn("Python diagnostics for " + std::string(plugin_name) +
                                    ": dropped " + std::to_string(dropped) + " message(s)");
}

// -- Event bridge: a Python callable (event_id: str, payload: dict) -> None
//    bridged to the bus. The host emits a JSON object string; the bridge
//    json.loads()s it so the Python handler receives a plain dict. Handlers
//    are owned here (they hold py::object) and cleared on interpreter
//    shutdown, matching the diagnostics providers above.

// Bus snapshots and guided fixes can outlive registration. Admit calls before
// acquiring the GIL so shutdown can close admission and drain without it.
struct CallbackSession {
  std::mutex mutex;
  std::condition_variable drained;
  size_t active = 0;
  bool closing = false;

  void close() {
    std::unique_lock lock(mutex);
    closing = true;
    drained.wait(lock, [this] { return active == 0; });
  }
};
// Diagnostics jobs can arrive without the GIL, even after cancellation.
std::mutex session_mutex;
std::shared_ptr<CallbackSession> s_session;

std::shared_ptr<CallbackSession> current_session() {
  std::lock_guard lock(session_mutex);
  return s_session;
}

void set_session(std::shared_ptr<CallbackSession> session) {
  std::lock_guard lock(session_mutex);
  s_session = std::move(session);
}

struct CallbackScope {
  std::shared_ptr<CallbackSession> session;
  bool admitted = false;
  explicit CallbackScope(std::shared_ptr<CallbackSession> owner = current_session())
      : session(std::move(owner)) {
    if (!session)
      return;
    std::lock_guard lock(session->mutex);
    admitted = !session->closing;
    if (admitted)
      ++session->active;
  }
  CallbackScope(const CallbackScope &) = delete;
  ~CallbackScope() {
    if (admitted) {
      std::lock_guard lock(session->mutex);
      if (--session->active == 0)
        session->drained.notify_all();
    }
  }
};

struct PyEventHandler {
  py::object fn;
};

// The subscription owns the target token. Queued work holds only a weak
// reference so removing a subscription also invalidates pending deliveries.
struct EventTarget {
  std::shared_ptr<CallbackSession> session;
  void *handle;
};

void py_event_bridge(const std::string &event_id, const std::string &json_payload,
                     const std::weak_ptr<EventTarget> &target) {
  auto subscription = target.lock();
  if (!subscription)
    return;
  CallbackScope call(subscription->session);
  subscription.reset();
  if (!call.admitted)
    return;
  engine::PluginCallbackScope active;
  py::gil_scoped_acquire acquire;
  subscription = target.lock();
  if (!subscription)
    return;
  auto handler = resolve_provider<PyEventHandler>(subscription->handle);
  subscription.reset();
  if (!handler)
    return;
  try {
    py::object parsed =
        py::module_::import("json").attr("loads")(py::str(json_payload));
    handler->fn(py::str(event_id), parsed);
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Python event bridge error: " +
                                    std::string(e.what()));
    PyErr_Clear();  // a broken handler must not crash the emitter
  }
}

struct ObserverQueue {
  struct Delivery {
    std::weak_ptr<EventTarget> target;
    std::string id;
    std::string payload;
  };
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<Delivery> pending;
  bool stopping = false;

  static constexpr size_t max_pending = 256;
  bool overflow_reported = false;

  void post(Delivery delivery) {
    std::unique_lock lock(mutex);
    if (stopping)
      return;
    if (pending.size() >= max_pending) {
      if (!overflow_reported) {
        overflow_reported = true;
        lock.unlock();
        engine::Logger::instance().warn(
            "Python observer queue full, dropping new observations");
      }
      return;
    }
    overflow_reported = false;
    pending.push_back(std::move(delivery));
    lock.unlock();
    ready.notify_one();
  }

  void run() {
    for (;;) {
      std::unique_lock lock(mutex);
      ready.wait(lock, [this] { return stopping || !pending.empty(); });
      if (stopping)
        return;
      auto delivery = std::move(pending.front());
      pending.pop_front();
      lock.unlock();
      try {
        py_event_bridge(delivery.id, delivery.payload, delivery.target);
      } catch (const std::exception &e) {
        engine::Logger::instance().warn(std::string("Python observer error: ") +
                                        e.what());
      }
    }
  }
};

struct ObserverWorker {
  std::shared_ptr<ObserverQueue> queue = std::make_shared<ObserverQueue>();
  std::thread thread{[q = queue] { q->run(); }};

  ~ObserverWorker() {
    {
      std::lock_guard lock(queue->mutex);
      queue->stopping = true;
      queue->pending.clear();
    }
    queue->ready.notify_one();
    thread.join();
  }
};

// ---------------------------------------------------------------------------
// v2 interface bridges. Each provider holds the Python callable plus any
// persistent storage needed for borrowed ABI results. Copy borrowed arrays
// and strings before the next invocation of that provider or its teardown.
// Reserving capacity protects pointers during filling only.
// ---------------------------------------------------------------------------

static std::string basename_of(const std::string &path) {
  return std::filesystem::path(path).filename().string();
}

// -- Requirements (GmmRequirementsFn) --
struct PyRequirementsProvider {
  py::object fn;
};

GmmPluginRequirement *py_requirements_bridge(size_t *out_count, void *user_data) {
  if (!Py_IsInitialized()) {
    *out_count = 0;
    return nullptr;
  }
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyRequirementsProvider>(user_data);
  if (!p) {
    *out_count = 0;
    return nullptr;
  }
  try {
    py::object result = p->fn();
    // The requirements registry copies after the GIL is released and does not
    // take the diagnostic/mapper result lock. Keep concurrent batches separate.
    thread_local std::vector<std::string> owned;
    thread_local std::vector<GmmPluginRequirement> array;
    array.clear();
    owned.clear();
    if (!py::isinstance<py::list>(result))
      throw std::invalid_argument("expected a list");
    {
      py::list items = py::cast<py::list>(result);
      // Keep string addresses stable until the registry copies this batch.
      owned.reserve(static_cast<size_t>(py::len(items)) * 3);
      for (auto item : items) {
        std::string type, name, message;
        if (py::isinstance<py::tuple>(item) && py::len(item) >= 3) {
          py::tuple t = py::cast<py::tuple>(item);
          type        = py::cast<std::string>(t[0]);
          name        = py::cast<std::string>(t[1]);
          message     = py::cast<std::string>(t[2]);
        } else if (py::isinstance<py::dict>(item)) {
          py::dict d = py::cast<py::dict>(item);
          if (d.contains("type"))
            type = py::cast<std::string>(d["type"]);
          if (d.contains("name"))
            name = py::cast<std::string>(d["name"]);
          if (d.contains("message"))
            message = py::cast<std::string>(d["message"]);
        } else {
          engine::Logger::instance().warn("Malformed Python requirement entry");
          continue;
        }
        owned.push_back(std::move(type));
        owned.push_back(std::move(name));
        owned.push_back(std::move(message));
        GmmPluginRequirement r{};
        r.type    = owned[owned.size() - 3].c_str();
        r.name    = owned[owned.size() - 2].c_str();
        r.message = owned[owned.size() - 1].c_str();
        array.push_back(r);
      }
    }
    *out_count = array.size();
    return array.data();
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Python requirements bridge error: " +
                                    std::string(e.what()));
    PyErr_Clear();
    *out_count = 0;
    return nullptr;
  }
}

// -- Diagnostics v2 (GmmDiagnoseFn) --
struct PyDiagnoseProvider {
  py::object fn;
  std::shared_ptr<void> direct_result;
};

struct PyGuidedFixProvider {
  py::object fn;
};

void py_guided_fix_bridge(void *user_data) {
  CallbackScope call;
  if (!call.admitted)
    return;
  engine::PluginCallbackScope active;
  py::gil_scoped_acquire acquire;
  auto fix = resolve_provider<PyGuidedFixProvider>(user_data);
  if (!fix)
    return;
  try {
    fix->fn();
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Python guided fix bridge error: " +
                                    std::string(e.what()));
    PyErr_Clear();
  }
}

struct PyDiagnoseResult {
  std::vector<std::string> owned;
  std::vector<GmmDiagnosticProblem> array;
  std::vector<void *> fixes;
  std::shared_ptr<CallbackSession> session = current_session();
  std::string path;
  void *provider = nullptr;

  // A copied fix may be released off-thread or after plugin reload. Only the
  // original plugin owns Python references. Never recycle its opaque handles.
  ~PyDiagnoseResult() {
    if (fixes.empty())
      return;
    CallbackScope call(session);
    if (!call.admitted)
      return;
    py::gil_scoped_acquire acquire;
    for (void *handle : fixes) {
      auto owner = loaded_providers.find(path);
      if (owner == loaded_providers.end() || !owner->second.handles.contains(provider))
        break;
      // Unlink before decref, which may reenter Python and mutate the map.
      (void)owner->second.handles.extract(handle);
    }
  }
};

// Extract a short description string from a problem item returned by a Python
// diagnostics callable (accepts a bare string, a (short, full) tuple, or a
// dict with short_description / full_description).
static std::string diag_short_desc(py::handle item) {
  try {
    if (py::isinstance<py::str>(item)) {
      return py::cast<std::string>(item);
    } else if (py::isinstance<py::tuple>(item) && py::len(item) >= 1) {
      return py::cast<std::string>(py::reinterpret_borrow<py::tuple>(item)[0]);
    } else if (py::isinstance<py::dict>(item)) {
      auto d = py::cast<py::dict>(item);
      if (d.contains("short_description"))
        return py::cast<std::string>(d["short_description"]);
      if (d.contains("full_description"))
        return py::cast<std::string>(d["full_description"]);
    }
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Python diag_short_desc error: " +
                                    std::string(e.what()));
    PyErr_Clear();
  }
  return "";
}

// v1 DiagnosticsRegistry bridge: fill the buffer with short descriptions so the
// Plugins tab (PluginLoader::collect_diagnostics) can render them.
void py_diag_v1_bridge(const char *plugin_name, char *out_buffer, size_t out_capacity,
                       void *user_data) {
  // A deferred job can already be past its generation check on unload.
  CallbackScope call;
  if (!call.admitted)
    return;
  engine::PluginCallbackScope active;
  if (!Py_IsInitialized())
    return;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyDiagnoseProvider>(user_data);
  if (!p)
    return;
  try {
    py::object result = p->fn(py::str(plugin_name));
    std::vector<std::string> messages;
    if (py::isinstance<py::str>(result)) {
      messages.push_back(py::cast<std::string>(result));
    } else if (py::isinstance<py::list>(result)) {
      for (auto item : py::cast<py::list>(result))
        messages.push_back(diag_short_desc(item));
    } else {
      throw std::invalid_argument("expected a string or list of problems");
    }
    write_diagnostics(plugin_name, messages, out_buffer, out_capacity);
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Python diag v1 bridge error: " +
                                    std::string(e.what()));
    PyErr_Clear();
  }
}

// v2 DiagnoseRegistry bridge: return an array of GmmDiagnosticProblem.
GmmDiagnosticProblem *py_diag_v2_leased(size_t *out_count, void *user_data,
                                       std::shared_ptr<void> &lease) {
  if (!Py_IsInitialized()) {
    *out_count = 0;
    return nullptr;
  }
  py::gil_scoped_acquire acquire;
  auto provider = resolve_provider<PyDiagnoseProvider>(user_data);
  if (!provider) {
    *out_count = 0;
    return nullptr;
  }
  try {
    py::object result = provider->fn();
    auto p = std::make_shared<PyDiagnoseResult>();
    auto owner = std::find_if(loaded_providers.begin(), loaded_providers.end(),
                              [user_data](const auto &entry) {
                                return entry.second.handles.contains(user_data);
                              });
    if (owner == loaded_providers.end()) {
      *out_count = 0;
      return nullptr;
    }
    p->path = owner->first;
    p->provider = user_data;
    if (py::isinstance<py::str>(result)) {
      py::list messages;
      messages.append(result);
      result = std::move(messages);
    }
    if (!py::isinstance<py::list>(result))
      throw std::invalid_argument("expected a list");
    {
      py::list items = py::cast<py::list>(result);
      // Keep string addresses stable until the registry copies this batch.
      p->owned.reserve(static_cast<size_t>(py::len(items)) * 2);
      for (auto item : items) {
        std::string short_desc, full_desc;
        int has_fix = 0;
        py::object fix_fn;
        if (py::isinstance<py::str>(item)) {
          short_desc = py::cast<std::string>(item);
        } else if (py::isinstance<py::tuple>(item)) {
          py::tuple t = py::cast<py::tuple>(item);
          if (py::len(t) >= 1)
            short_desc = py::cast<std::string>(t[0]);
          if (py::len(t) >= 2)
            full_desc = py::cast<std::string>(t[1]);
          if (py::len(t) >= 3)
            has_fix = py::cast<int>(t[2]);
          if (py::len(t) >= 4)
            fix_fn = t[3];
        } else if (py::isinstance<py::dict>(item)) {
          auto d = py::cast<py::dict>(item);
          if (d.contains("short_description"))
            short_desc = py::cast<std::string>(d["short_description"]);
          if (d.contains("full_description"))
            full_desc = py::cast<std::string>(d["full_description"]);
          if (d.contains("has_guided_fix"))
            has_fix = py::cast<int>(d["has_guided_fix"]);
          if (d.contains("start_guided_fix"))
            fix_fn = d["start_guided_fix"];
        } else {
          throw std::invalid_argument("invalid diagnostic entry");
        }
        p->owned.push_back(std::move(short_desc));
        p->owned.push_back(std::move(full_desc));
        GmmDiagnosticProblem prob{};
        prob.short_description = p->owned[p->owned.size() - 2].c_str();
        prob.full_description  = p->owned[p->owned.size() - 1].c_str();
        if (has_fix && fix_fn && PyCallable_Check(fix_fn.ptr())) {
          prob.has_guided_fix = 1;
          auto fix              = std::make_unique<PyGuidedFixProvider>();
          fix->fn               = fix_fn;
          prob.start_guided_fix = py_guided_fix_bridge;
          p->fixes.push_back(nullptr);
          p->fixes.back() = loaded_providers.at(p->path).retain(std::move(fix));
          prob.user_data = p->fixes.back();
        } else {
          prob.start_guided_fix = nullptr;
          prob.user_data        = nullptr;
        }
        p->array.push_back(prob);
      }
    }
    lease = p;
    *out_count = p->array.size();
    return p->array.data();
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Python diag v2 bridge error: " +
                                    std::string(e.what()));
    PyErr_Clear();
    *out_count = 0;
    return nullptr;
  }
}

// PluginInfo retains the original two-argument ABI. Direct callers borrow
// one batch until the next call. The registry uses independent leases.
GmmDiagnosticProblem *py_diag_v2_bridge(size_t *out_count, void *user_data) {
  *out_count = 0;
  CallbackScope call;
  if (!call.admitted)
    return nullptr;
  engine::PluginCallbackScope active;
  py::gil_scoped_acquire acquire;
  auto provider = resolve_provider<PyDiagnoseProvider>(user_data);
  if (!provider)
    return nullptr;
  return py_diag_v2_leased(out_count, user_data, provider->direct_result);
}

// -- File mapper (GmmFileMapperFn) --
struct PyFileMapperProvider {
  py::object fn;
  std::vector<std::string> owned;
  std::vector<GmmFileMapping> array;
};

GmmFileMapping *py_file_mapper_bridge(size_t *out_count, void *user_data) {
  if (!Py_IsInitialized()) {
    *out_count = 0;
    return nullptr;
  }
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyFileMapperProvider>(user_data);
  if (!p) {
    *out_count = 0;
    return nullptr;
  }
  try {
    py::object result = p->fn();
    p->array.clear();
    p->owned.clear();
    if (!py::isinstance<py::list>(result))
      throw std::invalid_argument("expected a list");
    {
      py::list items = py::cast<py::list>(result);
      // Keep string addresses stable until the registry copies this batch.
      p->owned.reserve(static_cast<size_t>(py::len(items)) * 2);
      for (auto item : items) {
        std::string source, target;
        if (py::isinstance<py::tuple>(item) && py::len(item) >= 2) {
          py::tuple t = py::cast<py::tuple>(item);
          source      = py::cast<std::string>(t[0]);
          target      = py::cast<std::string>(t[1]);
        } else if (py::isinstance<py::dict>(item)) {
          py::dict d = py::cast<py::dict>(item);
          source     = py::cast<std::string>(d["source"]);
          target     = py::cast<std::string>(d["target"]);
        } else {
          throw std::invalid_argument("invalid file mapping entry");
        }
        p->owned.push_back(std::move(source));
        p->owned.push_back(std::move(target));
        GmmFileMapping m{};
        m.source = p->owned[p->owned.size() - 2].c_str();
        m.target = p->owned[p->owned.size() - 1].c_str();
        p->array.push_back(m);
      }
    }
    *out_count = p->array.size();
    return p->array.data();
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Python file mapper bridge error: " +
                                    std::string(e.what()));
    PyErr_Clear();
    *out_count = 0;
    return nullptr;
  }
}

static int callback_status(py::handle value) {
  if (!py::isinstance<py::int_>(value))
    throw std::invalid_argument("expected an integer or boolean status");
  return py::cast<int>(value) != 0;
}

static void log_callback_error(const char *name, const std::exception &error) {
  engine::Logger::instance().warn(std::string("Python ") + name +
                                  " bridge error: " + error.what());
  PyErr_Clear();
}

// -- Order encoding (GmmOrderEncodingFnV2) --
struct PyOrderEncodingProvider {
  py::object fn;
};

int py_order_encoding_bridge(const char *const *ordered_mod_ids, size_t count,
                             const char *output_path, void *user_data) {
  if (!Py_IsInitialized())
    return 0;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyOrderEncodingProvider>(user_data);
  if (!p)
    return 0;
  try {
    std::vector<std::string> ids;
    for (size_t i = 0; i < count; ++i)
      ids.emplace_back(ordered_mod_ids[i] ? ordered_mod_ids[i] : "");
    py::object result = p->fn(ids, py::str(output_path ? output_path : ""));
    return callback_status(result);
  } catch (const std::exception &e) {
    log_callback_error("order encoding", e);
    return 0;
  }
}

// -- Deploy strategy (GmmDeployFnV2 / GmmRemoveFnV2) --
struct PyDeployProvider {
  py::object deploy_fn;
  py::object remove_fn;
};

int py_deploy_bridge(const char *source, const char *target, void *user_data) {
  if (!Py_IsInitialized())
    return 0;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyDeployProvider>(user_data);
  if (!p || p->deploy_fn.is_none())
    return 0;
  try {
    py::object result =
        p->deploy_fn(py::str(source ? source : ""), py::str(target ? target : ""));
    return callback_status(result);
  } catch (const std::exception &e) {
    log_callback_error("deploy", e);
    return 0;
  }
}

int py_remove_bridge(const char *target, void *user_data) {
  if (!Py_IsInitialized())
    return 0;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyDeployProvider>(user_data);
  if (!p || p->remove_fn.is_none())
    return 0;
  try {
    py::object result = p->remove_fn(py::str(target ? target : ""));
    return callback_status(result);
  } catch (const std::exception &e) {
    log_callback_error("remove", e);
    return 0;
  }
}

// -- Hook (GmmHookFnV2) --
struct PyHookProvider {
  py::object fn;
  std::string data;  // Registration metadata, independent of dispatch payload.
};

void py_hook_bridge(const char *tag, void *data, void *user_data) {
  if (!Py_IsInitialized())
    return;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyHookProvider>(user_data);
  if (!p)
    return;
  try {
    const char *d = static_cast<const char *>(data);
    p->fn(py::str(tag ? tag : ""), py::str(d ? d : ""));
  } catch (const std::exception &e) {
    log_callback_error("hook", e);
  }
}

// -- Tool (GmmToolInvokeFn) --
struct PyToolProvider {
  py::object fn;
};

void py_tool_bridge(void *user_data) {
  if (!Py_IsInitialized())
    return;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyToolProvider>(user_data);
  if (!p)
    return;
  try {
    p->fn();
  } catch (const std::exception &e) {
    log_callback_error("tool", e);
  }
}

// -- Preview (GmmPreviewFn) --
// The UI adopts the QWidget. Keep each optional wrapper alive independently
// until the UI rejects the address or observes QObject::destroyed.
struct PyPreviewProvider {
  py::object fn;
};
std::unordered_map<void *, py::object> g_preview_owners;

void *py_preview_bridge(const char *file_path, void *preview_data, void *user_data) {
  if (!Py_IsInitialized())
    return nullptr;
  py::gil_scoped_acquire acquire;
  if (std::this_thread::get_id() != startup_thread) {
    engine::Logger::instance().warn("Python preview requested outside the UI thread");
    return nullptr;
  }
  auto p = resolve_provider<PyPreviewProvider>(user_data);
  if (!p)
    return nullptr;
  try {
    py::object result = p->fn(py::str(file_path ? file_path : ""));
    if (result.is_none())
      return nullptr;
    py::object address = result;
    py::object owner;
    if (py::isinstance<py::tuple>(result)) {
      auto pair = py::reinterpret_borrow<py::tuple>(result);
      if (pair.size() != 2 || pair[1].is_none())
        throw std::invalid_argument("expected (QWidget address, owner)");
      address = pair[0];
      owner = pair[1];
    }
    if (!py::isinstance<py::int_>(address))
      throw std::invalid_argument("expected a QWidget address");
    auto *widget = reinterpret_cast<void *>(py::cast<uintptr_t>(address));
    if (!widget)
      return nullptr;
    if (!g_preview_owners.emplace(widget, std::move(owner)).second)
      throw std::invalid_argument("preview widget already in use");
    return widget;
  } catch (const std::exception &e) {
    log_callback_error("preview", e);
    return nullptr;
  }
}

// -- ModPage download (GmmModPageDownloadFn) --
struct PyModPageProvider {
  py::object fn;
};

int py_modpage_bridge(const char *url, const char *output_path, void *user_data) {
  if (!Py_IsInitialized())
    return 0;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyModPageProvider>(user_data);
  if (!p)
    return 0;
  try {
    py::object result =
        p->fn(py::str(url ? url : ""), py::str(output_path ? output_path : ""));
    return callback_status(result);
  } catch (const std::exception &e) {
    log_callback_error("modpage", e);
    return 0;
  }
}

// -- Save parser (GmmSaveParserFnV2) --
struct PySaveParserProvider {
  py::object fn;
};

// Unlike a native GmmSaveDataV2 transfer (where the adapter frees the
// malloc-backed file_path, game_id, pc_name, pc_location and plugin strings),
// the Python adapter copies straight into SaveGame. No borrowed strings escape.
static std::string callback_string(py::handle value) {
  if (!py::isinstance<py::str>(value))
    throw std::invalid_argument("expected a string");
  auto text = py::cast<std::string>(value);
  if (text.find('\0') != std::string::npos)
    throw std::invalid_argument("embedded NUL in string");
  return text;
}

static std::vector<std::string> callback_strings(py::handle value,
                                                 size_t limit = SIZE_MAX) {
  if (!py::isinstance<py::list>(value) && !py::isinstance<py::tuple>(value))
    throw std::invalid_argument("expected a sequence of strings");
  if (limit != SIZE_MAX && py::len(value) > limit)
    throw std::invalid_argument("save plugin list exceeds " + std::to_string(limit) + " entries");
  std::vector<std::string> strings;
  for (auto item : value) {
    if (strings.size() == limit)
      throw std::invalid_argument("save plugin list exceeds " + std::to_string(limit) + " entries");
    strings.push_back(callback_string(item));
  }
  return strings;
}

template <typename T>
static T integer_field(const py::dict &dict, const char *key) {
  py::object value = dict[key];
  if (!py::isinstance<py::int_>(value))
    throw std::invalid_argument(std::string(key) + " must be an integer");
  try {
    return py::cast<T>(value);
  } catch (const py::cast_error &) {
    throw std::invalid_argument(std::string(key) + " out of range");
  }
}

static py::dict callback_dict(py::handle value) {
  if (!py::isinstance<py::dict>(value))
    throw std::invalid_argument("expected a dictionary");
  return py::reinterpret_borrow<py::dict>(value);
}

std::optional<engine::SaveGame> py_save_parser_bridge(
    const std::string &path, const std::string &game_id, void *user_data) {
  if (!Py_IsInitialized())
    return std::nullopt;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PySaveParserProvider>(user_data);
  if (!p)
    return std::nullopt;
  try {
    py::object result = p->fn(path, game_id);
    if (result.is_none())
      return std::nullopt;  // documented decline
    auto d = callback_dict(result);
    engine::SaveGame save;
    save.game_id = game_id;
    if (d.contains("file_path"))
      save.file_path = callback_string(d["file_path"]);
    if (d.contains("game_id"))
      save.game_id = callback_string(d["game_id"]);
    if (d.contains("creation_time"))
      save.creation_time = integer_field<int64_t>(d, "creation_time");
    if (d.contains("pc_name"))
      save.pc_name = callback_string(d["pc_name"]);
    if (d.contains("pc_level"))
      save.pc_level = integer_field<uint16_t>(d, "pc_level");
    if (d.contains("pc_location"))
      save.pc_location = callback_string(d["pc_location"]);
    if (d.contains("save_number"))
      save.save_number = integer_field<uint32_t>(d, "save_number");
    constexpr size_t max_save_items = 1u << 20;  // Match counted native save lists.
    if (d.contains("plugins"))
      save.plugins = callback_strings(d["plugins"], max_save_items);
    if (d.contains("light_plugins"))
      save.light_plugins = callback_strings(d["light_plugins"], max_save_items);
    return save;
  } catch (const std::exception &e) {
    log_callback_error("save parser", e);
    return std::nullopt;
  }
}

// -- Sort provider (GmmSortFn) --
struct PySortProvider {
  py::object fn;
  std::vector<std::string> owned;
  std::vector<const char *> array;
};

const char *const *py_sort_bridge(const char *const *mod_folders, size_t count,
                                  void *user_data) {
  if (!Py_IsInitialized())
    return nullptr;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PySortProvider>(user_data);
  if (!p)
    return nullptr;
  try {
    std::vector<std::string> input;
    for (size_t i = 0; i < count; ++i)
      input.emplace_back(mod_folders[i] ? mod_folders[i] : "");
    py::object result = p->fn(input);
    if (!py::isinstance<py::list>(result))
      throw std::invalid_argument("expected list[str]");
    p->owned = callback_strings(result);
    // Publish pointers only after all strings have reached their final addresses.
    p->array.clear();
    p->array.reserve(p->owned.size() + 1);
    for (const auto &name : p->owned)
      p->array.push_back(name.c_str());
    p->array.push_back(nullptr);
    return p->array.data();
  } catch (const std::exception &e) {
    log_callback_error("sort", e);
    return nullptr;
  }
}

// -- Stage claim (GmmStageFnV2) --
// Keep integer compatibility without exposing engine addresses. Only this
// stack frame owns the snapshot, even if a traceback retains the arguments.
struct PyStageClaimProvider {
  py::object fn;
};

int py_stage_claim_bridge(const engine::Mod &mod, const engine::PipelineContext &ctx,
                          void *user_data) {
  if (!Py_IsInitialized())
    return 0;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyStageClaimProvider>(user_data);
  if (!p)
    return 0;
  try {
    auto data = std::make_shared<py::dict>();
    (*data)["id"] = mod.id;
    (*data)["name"] = mod.name;
    (*data)["version"] = mod.version;
    if (ctx.instance) {
      (*data)["game_id"] = ctx.instance->info().game_id;
      (*data)["display_name"] = ctx.instance->info().display_name;
    }
    if (ctx.conflict_index)
      (*data)["conflict_count"] = ctx.conflict_index->conflict_count();
    if (ctx.profile)
      (*data)["enabled_mods"] = py::tuple(py::cast(ctx.profile->enabled_in_order()));

    py::cpp_function read([weak = std::weak_ptr<py::dict>(data)](const char *key) {
      auto snapshot = weak.lock();
      if (!snapshot)
        throw py::value_error("stage view expired");
      if (!snapshot->contains(key))
        throw py::value_error("stage input unavailable");
      return py::object((*snapshot)[key]);
    });
    auto gmm = py::module_::import("gmm");
    auto result = p->fn(gmm.attr("StageMod")(read),
                        gmm.attr("StageInstance")(read, ctx.instance != nullptr),
                        gmm.attr("StageConflicts")(read, ctx.conflict_index != nullptr),
                        gmm.attr("StageProfile")(read, ctx.profile != nullptr));
    data.reset();
    return callback_status(result);
  } catch (const std::exception &e) {
    log_callback_error("stage claim", e);
    return 0;
  }
}

// -- Animation parser bridge --
struct PyAnimationParserProvider {
  py::object fn;
};

using Animation = engine::AnimationParserFeature;

static int animation_time(const py::dict &dict, const char *key, int maximum) {
  py::object value = dict[key];
  if (!py::isinstance<py::float_>(value) && !py::isinstance<py::int_>(value))
    throw std::invalid_argument(std::string(key) + " must be numeric");
  double number = py::cast<double>(value);
  if (!std::isfinite(number) || number < 0 || number > maximum)
    throw std::invalid_argument(std::string(key) + " out of range");
  return static_cast<int>(number);
}

static size_t rgba_size(int width, int height) {
  // Check dimensions before multiplying, including on 32-bit hosts.
  if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
    throw std::invalid_argument("invalid RGBA dimensions");
  return size_t(width) * size_t(height) * 4;
}

static py::sequence animation_sequence(py::handle value) {
  if (!py::isinstance<py::list>(value) && !py::isinstance<py::tuple>(value))
    throw std::invalid_argument("expected a frame or layer sequence");
  return py::reinterpret_borrow<py::sequence>(value);
}

static std::vector<uint8_t> animation_pixels(py::handle value, size_t expected) {
  if (!PySequence_Check(value.ptr()) || py::len(value) != expected)
    throw std::invalid_argument("rgba_pixels must contain width * height * 4 bytes");
  if (PyBytes_CheckExact(value.ptr())) {
    const auto *bytes =
        reinterpret_cast<const uint8_t *>(PyBytes_AS_STRING(value.ptr()));
    return {bytes, bytes + expected};
  }
  std::vector<uint8_t> pixels;
  pixels.reserve(expected);
  for (auto item : value) {
    if (pixels.size() == expected || !py::isinstance<py::int_>(item))
      throw std::invalid_argument("invalid rgba_pixels sequence");
    pixels.push_back(py::cast<uint8_t>(item));
  }
  if (pixels.size() != expected)
    throw std::invalid_argument("short rgba_pixels sequence");
  return pixels;
}

std::optional<Animation::AnimationData> py_animation_parser_bridge(
    const std::string &file_path, const std::string &base_dir, void *user_data) {
  if (!Py_IsInitialized())
    return std::nullopt;
  py::gil_scoped_acquire acquire;
  auto p = resolve_provider<PyAnimationParserProvider>(user_data);
  if (!p)
    return std::nullopt;
  try {
    py::object result = p->fn(file_path, base_dir);
    if (result.is_none())
      return std::nullopt;  // documented decline
    auto d = callback_dict(result);
    Animation::AnimationData data;
    if (d.contains("fps"))
      data.fps = animation_time(d, "fps", std::numeric_limits<int>::max());
    data.canvas_width = integer_field<int>(d, "canvas_width");
    data.canvas_height = integer_field<int>(d, "canvas_height");
    const auto canvas = rgba_size(data.canvas_width, data.canvas_height);
    auto frames = animation_sequence(d["frames"]);
    // The preview window retains one full composited canvas per frame.
    size_t remaining = 256u * 1024 * 1024;
    size_t layers_left = 65536;
    const auto count = py::len(frames);
    if (!count || count > 10000 || count > remaining / canvas)
      throw std::invalid_argument("invalid frame count or canvas budget exceeded");
    remaining -= count * canvas;
    data.frames.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      auto fd = callback_dict(frames[i]);
      auto &frame = data.frames.emplace_back();
      if (fd.contains("delay_ms")) {
        // Playback at quarter speed multiplies the timer interval by four.
        frame.delay_ms = animation_time(fd, "delay_ms",
                                        std::numeric_limits<int>::max() / 4);
      }
      if (!fd.contains("layers"))
        continue;
      auto layers = animation_sequence(fd["layers"]);
      const auto n = py::len(layers);
      if (n > layers_left)
        throw std::invalid_argument("too many animation layers");
      layers_left -= n;
      frame.layers.reserve(n);
      for (size_t j = 0; j < n; ++j) {
        auto ld = callback_dict(layers[j]);
        auto &layer = frame.layers.emplace_back();
        if (ld.contains("x"))
          layer.x = integer_field<int32_t>(ld, "x");
        if (ld.contains("y"))
          layer.y = integer_field<int32_t>(ld, "y");
        if (double(layer.x) > std::numeric_limits<int>::max() ||
            double(layer.y) > std::numeric_limits<int>::max())
          throw std::invalid_argument("layer coordinate out of range");
        layer.width = integer_field<int>(ld, "width");
        layer.height = integer_field<int>(ld, "height");
        const auto bytes = rgba_size(layer.width, layer.height);
        if (bytes > remaining)
          throw std::invalid_argument("animation pixel budget exceeded");
        remaining -= bytes;
        layer.rgba_pixels = animation_pixels(ld["rgba_pixels"], bytes);
      }
    }
    return data;
  } catch (const std::exception &e) {
    log_callback_error("animation parser", e);
    return std::nullopt;
  }
}

// Declared after all Python owners so fallback teardown also joins the
// observer thread before restoring the GIL and destroying Python objects.
struct PythonWorkers {
  std::optional<py::gil_scoped_release> idle_gil;
  std::unique_ptr<ObserverWorker> observers;

  void stop() {
    if (auto session = current_session())
      session->close();
    observers.reset();
    idle_gil.reset();
  }

  ~PythonWorkers() { stop(); }
};
PythonWorkers s_workers;

// Context copies made by pybind share this load-local transaction. Only
// passive PluginInfo metadata is written while Python is still executing.
struct PendingRegistration {
  Providers providers;
  std::vector<std::function<void()>> publish;
  // Expire Python-held copies before any pending callbacks are destroyed.
  std::shared_ptr<void> lifetime = std::make_shared<int>(0);
};

// Remove only the private package and its relative imports. This also
// prevents a failed load from supplying stale siblings to a retry.
void forget_package(const std::string &name) noexcept {
  try {
    py::dict modules = py::module_::import("sys").attr("modules");
    for (auto key : py::list(modules.attr("keys")())) {
      if (!py::isinstance<py::str>(key))
        continue;
      const auto id = py::cast<std::string>(key);
      if (id == name || id.starts_with(name + "."))
        modules.attr("pop")(key, py::none());
    }
  } catch (const std::exception &e) {
    engine::Logger::instance().warn("Python package cleanup: " + std::string(e.what()));
  }
}

void validate_game_id(const std::string &id) {
  // Both the masterlist directory and icon filename use this component.
  if (id.empty() || id == "." || id == ".." || id.back() == '.' ||
      id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                           "0123456789_.-") != std::string::npos)
    throw py::value_error("Invalid game_id '" + id + "'");
}

}  // namespace

void engine::release_python_preview(void *widget) {
  // Native previews and widgets destroyed after interpreter shutdown have
  // no Python reference. Preview creation and destruction run on the UI thread.
  if (!Py_IsInitialized() || g_preview_owners.empty())
    return;
  py::gil_scoped_acquire acquire;
  (void)g_preview_owners.extract(widget);  // decref only after removal
}

// -- gmm.RegistrationContext - Python-side wrapper --

class PyRegistrationContext {
public:
  PyRegistrationContext(engine::PluginLoader *loader, engine::PluginInfo *plugin,
                        PendingRegistration &pending)
      : loader_(loader), plugin_(plugin), pending_(pending),
        lifetime_(pending.lifetime) {}

  // -- Fluent chaining: every register_* returns *this --

  // Eight positional or named fields, e.g. ctx.register_identity(steam_appid=42,
  //     display_name="Example", exe_windows="Example.exe")
  PyRegistrationContext &
  register_identity(uint32_t steam_appid, const std::string &gog_id,
                    const std::string &epic_namespace, const std::string &nexus_domain,
                    const std::string &display_name, const std::string &exe_windows,
                    const std::string &exe_linux, const std::string &exe_macos) {
    require_active();
    // v3 P1: identity registration appends a game record through the same
    // sink the C ABI paths use. Python clears optional fields to empty, so
    // every optional is set on the descriptor.
    engine::GameDescriptor desc;
    desc.provenance     = engine::DescriptorProvenance::Python;
    desc.plugin_path    = plugin_->path;
    desc.steam_appid    = steam_appid;
    desc.gog_id         = gog_id;
    desc.epic_namespace = epic_namespace;
    desc.nexus_domain   = nexus_domain;
    desc.display_name   = display_name;  // empty = not supplied
    desc.exe_windows    = exe_windows;
    desc.exe_linux      = exe_linux;
    desc.exe_macos      = exe_macos;
    engine::RegistrationSink sink(*loader_, *plugin_);
    validate_game_id(plugin_->game_id);
    sink.add_entity(desc, plugin_->game_id);
    engine::Logger::instance().debug(
        "Python plugin registered identity: appid=" + std::to_string(steam_appid) +
        " name=" + (display_name.empty() ? plugin_->game_id : display_name) +
        " nexus=" + nexus_domain);
    return *this;
  }

  PyRegistrationContext &register_meta(const std::string &author,
                                       const std::string &version,
                                       const std::string &description) {
    require_active();
    plugin_->author      = author;
    plugin_->version     = version;
    plugin_->description = description;
    return *this;
  }

  PyRegistrationContext &register_category(const std::string &category) {
    require_active();
    plugin_->category = category;
    return *this;
  }

  // -- Batched categories (plural form) --
  PyRegistrationContext &register_categories(py::list categories) {
    require_active();
    plugin_->categories.clear();
    for (const auto &item : categories) {
      std::string s = py::cast<std::string>(item);
      if (s.empty())
        continue;
      plugin_->categories.push_back(s);
    }
    // Mirror the first entry into the legacy single-string `category` so
    // existing consumers (Plugins-tab group, primary category lookup) keep
    // working. When the list is empty, leave `category` untouched.
    if (!plugin_->categories.empty())
      plugin_->category = plugin_->categories.front();
    return *this;
  }

  PyRegistrationContext &
  register_settings(const std::vector<std::pair<std::string, std::string>> &settings) {
    require_active();
    pending_.providers.has_settings = true;
    for (const auto &setting : settings)
      if (!engine::PluginSettingsRegistry::valid_component(setting.first))
        throw py::value_error("register_settings: invalid settings key");
    plugin_->settings = settings;

    // Mirror into the process-wide settings registry so the host callbacks
    // can read/write these keys at runtime (v2 IPlugin settings persistence).
    pending_.publish.emplace_back([settings, basename = basename_of(plugin_->path),
                                   owner = plugin_->game_id, name = plugin_->plugin_name] {
      std::vector<const char *> keys, values;
      keys.reserve(settings.size());
      values.reserve(settings.size());
      for (const auto &kv : settings) {
        keys.push_back(kv.first.c_str());
        values.push_back(kv.second.c_str());
      }
      engine::PluginSettingsRegistry::instance().register_settings(
          basename, keys.data(), values.data(), settings.size());
      engine::PluginSettingsRegistry::instance().register_alias(owner, basename);
      engine::PluginSettingsRegistry::instance().register_alias(name, basename);
    });
    return *this;
  }

  // P1.5 typed settings tab - the pybind mirror of the ABI
  // register_settings_tab entry. Each entry is a (key, type, default,
  // options) tuple; options is None except for type "choice" (a list of
  // candidate choices) or "int" (the "min:max" range string).
  PyRegistrationContext &register_settings_tab(const std::string &title,
                                               py::object settings_obj) {
    require_active();
    if (title.empty()) {
      engine::Logger::instance().warn("register_settings_tab: empty title - ignored");
      return *this;
    }
    engine::PluginInfo::SettingTab tab;
    tab.title = title;
    // Own every options string here. The registry only borrows the pointers
    // for the duration of its call, so taking c_str() mid-loop dangles: `opt`
    // dies each iteration and tab.settings reallocations invalidate earlier
    // entry pointers (heap-use-after-free, Workspace-olrt). Pointers are
    // taken after the loop from stable storage instead.
    std::vector<std::string> owned_options;
    py::list settings = settings_obj.cast<py::list>();
    owned_options.reserve(static_cast<size_t>(py::len(settings)));
    for (const auto &item : settings) {
      if (!py::isinstance<py::tuple>(item))
        throw py::value_error("expected a settings tuple");
      py::tuple t = py::reinterpret_borrow<py::tuple>(item);
      if (py::len(t) < 3)
        continue;
      engine::PluginInfo::SettingTabEntry entry;
      entry.key = py::cast<std::string>(t[0]);
      if (!engine::PluginSettingsRegistry::valid_component(entry.key))
        throw py::value_error("register_settings_tab: invalid settings key");
      entry.type          = py::cast<std::string>(t[1]);
      entry.default_value = py::cast<std::string>(t[2]);
      std::string opt;
      if (py::len(t) >= 4 && !t[3].is_none()) {
        if (entry.type == "choice") {
          for (const auto &o : py::cast<std::vector<std::string>>(t[3]))
            entry.choices.push_back(o);
          std::string joined;
          for (size_t i = 0; i < entry.choices.size(); ++i) {
            if (entry.choices[i].find_first_of("\r\n\0", 0, 3) != std::string::npos)
              throw py::value_error(
                  "register_settings_tab: choice labels cannot contain newlines or NUL");
            if (i)
              joined += '\n';
            joined += entry.choices[i];
          }
          opt = joined;
        } else if (entry.type == "int") {
          entry.int_range = py::cast<std::string>(t[3]);
          opt             = entry.int_range;
        }
      }
      tab.settings.push_back(std::move(entry));
      owned_options.push_back(std::move(opt));
    }
    pending_.providers.has_settings = true;
    plugin_->settings_tab = tab;
    pending_.publish.emplace_back(
        [tab = std::move(tab), owned_options = std::move(owned_options),
         basename = basename_of(plugin_->path), owner = plugin_->game_id,
         name = plugin_->plugin_name] {
      std::vector<const char *> keys, types, defaults, options;
      const auto settings_count = tab.settings.size();
      keys.reserve(settings_count);
      types.reserve(settings_count);
      defaults.reserve(settings_count);
      options.reserve(settings_count);
      for (size_t i = 0; i < settings_count; ++i) {
        const auto &e = tab.settings[i];
        keys.push_back(e.key.c_str());
        types.push_back(e.type.c_str());
        defaults.push_back(e.default_value.c_str());
        options.push_back(owned_options[i].empty() && e.choices.empty() ? nullptr : owned_options[i].c_str());
      }

      engine::PluginSettingsRegistry::instance().register_settings_tab(
          basename, tab.title.c_str(), keys.data(), types.data(), defaults.data(),
          options.data(), settings_count);
      engine::PluginSettingsRegistry::instance().register_alias(owner, basename);
      engine::PluginSettingsRegistry::instance().register_alias(name, basename);
    });
    return *this;
  }

  // -- v2 IPlugin requirements --
  PyRegistrationContext &register_requirements(py::object fn) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_requirements: fn is not a callable - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PyRequirementsProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));
    pending_.publish.emplace_back([user_data,
                                   source = plugin_->path] {
      engine::RequirementsRegistry::instance().register_requirements(
          source, py_requirements_bridge, user_data);
    });
    engine::Logger::instance().debug("Python plugin registered requirements");
    return *this;
  }

  // Register exactly one call shape without probing the provider itself.
  PyRegistrationContext &register_diagnostics(py::object fn,
                                              const std::string &game_id = "") {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_diagnostics: fn is not a callable - ignored");
      return *this;
    }
    bool per_plugin = false;
    try {
      auto signature = py::module_::import("inspect").attr("signature")(fn);
      try {
        signature.attr("bind")(py::str("plugin"));
        per_plugin = true;  // Preserve the existing UI path for optional arguments.
      } catch (const py::error_already_set &e) {
        if (!e.matches(PyExc_TypeError))
          throw;
        signature.attr("bind")();
      }
    } catch (const py::error_already_set &e) {
      engine::Logger::instance().warn("Unsupported diagnostics signature: " +
                                      std::string(e.what()));
      return *this;
    }
    auto provider   = std::make_unique<PyDiagnoseProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    std::string gid = game_id.empty() ? plugin_->game_id : game_id;
    pending_.publish.emplace_back([gid, user_data, per_plugin, plugin = plugin_] {
      if (per_plugin) {
        engine::DiagnosticsRegistry::instance().register_provider(
            gid, py_diag_v1_bridge, user_data, plugin->path, true);
        return;
      }
      // Keep the ABI metadata for requirement checks, but register the
      // lease-aware entry point for collections instead of registering twice.
      plugin->diagnostics_v2.push_back(
          {gid, reinterpret_cast<void *>(py_diag_v2_bridge), user_data});
      engine::DiagnoseRegistry::instance().register_leased(
          gid, py_diag_v2_leased, user_data, plugin->path);
    });
    return *this;
  }

  PyRegistrationContext &subscribe_event(const std::string &event_id, py::object fn,
                                         bool background) {
    require_active();
    if (event_id.empty()) {
      engine::Logger::instance().warn("subscribe_event: empty event_id - ignored");
      return *this;
    }
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "subscribe_event: fn is not a callable - ignored");
      return *this;
    }
    auto handler    = std::make_unique<PyEventHandler>();
    handler->fn     = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(handler));
    pending_.publish.emplace_back([event_id, user_data, background,
                                   source = plugin_->path] {
      auto target = std::make_shared<EventTarget>(EventTarget{current_session(), user_data});
      std::shared_ptr<ObserverQueue> queue;
      if (background) {
        if (!s_workers.observers)
          s_workers.observers = std::make_unique<ObserverWorker>();
        queue = s_workers.observers->queue;
      }
      engine::EventBus::instance().subscribe(
          event_id,
          [target, queue](const std::string &eid, const std::string &payload) {
            if (queue)
              queue->post({target, eid, payload});
            else
              py_event_bridge(eid, payload, target);
          },
          source);
    });
    engine::Logger::instance().debug("Python plugin subscribed to event: " + event_id);
    return *this;
  }

  PyRegistrationContext &
  register_game_feature(const std::string &game_id, const std::string &feature_type,
                        int priority, const std::vector<std::string> &folder_names,
                        const std::vector<std::string> &file_extensions) {
    require_active();
    std::string gid = game_id.empty() ? plugin_->game_id : game_id;
    if (gid.empty())
      throw py::value_error("register_game_feature: empty game_id");
    if (feature_type == "mod_data_checker") {
      auto checker = std::make_shared<engine::ModDataCheckerFeature>(folder_names,
                                                                     file_extensions);
      pending_.publish.emplace_back([gid, feature_type, priority, checker,
                                   source = plugin_->path] {
        engine::Game::Features::Registry::instance().register_feature(
            gid, feature_type, priority, checker, source, &loaded_providers.at(source));
      });
    } else if (feature_type == "game_plugins") {
      auto feature = std::make_shared<engine::GamePluginsFeature>(folder_names);
      pending_.publish.emplace_back([gid, feature_type, priority, feature,
                                   source = plugin_->path] {
        engine::Game::Features::Registry::instance().register_feature(
            gid, feature_type, priority, feature, source, &loaded_providers.at(source));
      });
    } else {
      throw py::value_error("register_game_feature: unknown feature type '" +
                            feature_type + "'");
    }
    engine::Logger::instance().debug(
        "Python plugin registered game feature: " + feature_type + " (game=" + gid +
        ", priority=" + std::to_string(priority) + ")");
    return *this;
  }

  PyRegistrationContext &register_game_feature_data(const std::string &game_id,
                                                    const std::string &feature_type,
                                                    int priority, py::dict data) {
    require_active();
    std::string gid = game_id.empty() ? plugin_->game_id : game_id;
    if (gid.empty())
      throw py::value_error("register_game_feature_data: empty game_id");
    if (feature_type != "data_archives" && feature_type != "script_extender" &&
        feature_type != "save_game_info" && feature_type != "local_savegames" &&
        feature_type != "unmanaged_mods" && feature_type != "bsa_invalidation" &&
        feature_type != "mod_data_content")
      throw py::value_error("register_game_feature_data: unknown feature type '" +
                            feature_type + "'");
    std::vector<std::pair<std::string, std::string>> kv;
    for (auto item : data) {
      kv.emplace_back(py::cast<std::string>(item.first),
                      py::cast<std::string>(py::str(item.second)));
    }
    pending_.publish.emplace_back([gid, feature_type, priority, kv = std::move(kv),
                                   source = plugin_->path] {
      (void)engine::register_game_feature_data(
          gid, feature_type, priority, kv, source, &loaded_providers.at(source));
    });
    engine::Logger::instance().debug(
        "Python plugin registered game feature: " + feature_type + " (game=" + gid +
        ", priority=" + std::to_string(priority) + ")");
    return *this;
  }

  // Mapper, order encoding, and preview metadata are passive. Their registries
  // dispatch once. Mod pages have only a metadata record.
  // -- v2 IPluginFileMapper --
  PyRegistrationContext &register_file_mapper(const std::string &game_id,
                                              py::object fn) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_file_mapper: fn is not a callable - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PyFileMapperProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    std::string gid = game_id.empty() ? plugin_->game_id : game_id;
    engine::PluginFileMapper m;
    m.game_id   = gid;
    m.fn        = reinterpret_cast<void *>(py_file_mapper_bridge);
    m.user_data = user_data;
    plugin_->file_mappers.push_back(std::move(m));
    pending_.publish.emplace_back([gid, user_data,
                                   source = plugin_->path] {
      engine::FileMapperRegistry::instance().register_mapper(gid, py_file_mapper_bridge,
                                                             user_data, source);
    });
    engine::Logger::instance().warn("Unsupported runtime file mapping for game=" +
                                     gid);
    return *this;
  }

  // -- v2 IPluginSaveParser --
  PyRegistrationContext &register_save_parser(const std::string &game_id, py::object fn,
                                              int priority = 0) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_save_parser: fn is not a callable - ignored");
      return *this;
    }
    std::string gid = game_id.empty() ? plugin_->game_id : game_id;
    if (gid.empty()) {
      engine::Logger::instance().warn("register_save_parser: empty game_id - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PySaveParserProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    pending_.publish.emplace_back([gid, priority, user_data,
                                   source = plugin_->path] {
      engine::SaveParserRegistry::instance().register_parser(
          gid, priority,
          [user_data](const std::filesystem::path &path,
                      const std::string &g) -> engine::SaveGame {
            auto save = py_save_parser_bridge(path.string(), g, user_data);
            if (!save)
              throw engine::SaveParseError("python v2 parser returned 0");
            return std::move(*save);
          },
          user_data, source);
    });
    engine::Logger::instance().debug("Python plugin registered save parser for game=" +
                                     gid);
    return *this;
  }

  // -- v2 IPluginGame hook --
  PyRegistrationContext &register_hook(const std::string &tag, const std::string &data,
                                       py::object fn, int priority = 0) {
    require_active();
    if (tag.empty() || tag.find('\0') != std::string::npos)
      throw py::value_error("register_hook: invalid tag");
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn("register_hook: fn is not a callable - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PyHookProvider>();
    provider->fn    = std::move(fn);
    provider->data  = data;
    void *user_data = pending_.providers.retain(std::move(provider));

    pending_.publish.emplace_back([tag, priority, user_data, plugin = plugin_] {
      ::HookRegistry::instance().register_hook(tag.c_str(), py_hook_bridge, priority,
                                               user_data, plugin->path.c_str(),
                                               plugin->game_id);
    });
    if (!::HookRegistry::supports_event(tag))
      engine::Logger::instance().warn("Unsupported runtime hook dispatch for " + tag +
                                       " (game=" + plugin_->game_id + ")");
    return *this;
  }

  // -- v2 IPluginGame order encoding --
  PyRegistrationContext &register_order_encoding(py::object fn) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_order_encoding: fn is not a callable - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PyOrderEncodingProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    const std::string &game_id        = plugin_->game_id;
    plugin_->order_encoding_fn        = py_order_encoding_bridge;
    plugin_->order_encoding_user_data = user_data;
    pending_.publish.emplace_back([game_id, user_data,
                                   source = plugin_->path] {
      engine::OrderEncodingRegistry::instance().register_provider(
          game_id, py_order_encoding_bridge, user_data, source);
    });
    engine::Logger::instance().warn(
        "Unsupported runtime order encoding (game=" + game_id + ")");
    return *this;
  }

  // -- v2 IPluginGame deploy strategy --
  PyRegistrationContext &register_deploy_strategy(py::object deploy_fn,
                                                  py::object remove_fn) {
    require_active();
    if (!py::isinstance<py::function>(deploy_fn)) {
      engine::Logger::instance().warn(
          "register_deploy_strategy: deploy_fn is not a callable - ignored");
      return *this;
    }
    auto provider       = std::make_unique<PyDeployProvider>();
    provider->deploy_fn = std::move(deploy_fn);
    provider->remove_fn = remove_fn;
    void *user_data = pending_.providers.retain(std::move(provider));

    const std::string &game_id = plugin_->game_id;
    plugin_->deploy_fn         = py_deploy_bridge;
    plugin_->remove_fn =
        py::isinstance<py::function>(remove_fn) ? py_remove_bridge : nullptr;
    plugin_->deploy_user_data = user_data;
    pending_.publish.emplace_back([game_id, remove = plugin_->remove_fn, user_data,
                                   source = plugin_->path] {
      engine::DeployStrategyRegistry::instance().register_provider(
          game_id, py_deploy_bridge, remove, user_data, source);
    });
    engine::Logger::instance().warn(
        "Unsupported runtime deploy and removal (game=" + game_id + ")");
    return *this;
  }

  // -- v2 IPluginTool --
  PyRegistrationContext &register_tool(const std::string &tool_id,
                                       const std::string &kind,
                                       py::object fn = py::none()) {
    require_active();
    engine::ExternalTool tool;
    tool.tool_id         = tool_id;
    tool.game_id         = plugin_->game_id;
    tool.display_name    = tool_id;
    std::string kind_str = kind.empty() ? "advisory" : kind;
    tool.kind            = (kind_str == "workshop") ? engine::ToolKind::Workshop
                                                    : engine::ToolKind::Advisory;

    if (py::isinstance<py::function>(fn)) {
      auto provider   = std::make_unique<PyToolProvider>();
      provider->fn    = std::move(fn);
      void *user_data = pending_.providers.retain(std::move(provider));

      tool.invoke_fn        = py_tool_bridge;
      tool.invoke_user_data = user_data;
    }
    pending_.publish.emplace_back([loader = loader_, tool, kind_str,
                                   source = plugin_->path] {
      auto &providers = loaded_providers.at(source);
      const bool has_callback = static_cast<bool>(tool.invoke_fn);
      if (!engine::PluginToolRegistry::instance().try_register_tool(
              tool.tool_id, kind_str, has_callback ? py_tool_bridge : nullptr,
              tool.invoke_user_data, source, has_callback)) {
        if (has_callback)
          providers.handles.erase(tool.invoke_user_data);
        return;
      }
      providers.tools.emplace_back(tool.game_id, tool.tool_id);
      loader->tool_registry().register_tool(tool);
    });
    return *this;
  }

  // -- v2 IPluginPreview --
  PyRegistrationContext &register_preview(const std::string &extension, py::object fn) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_preview: fn is not a callable - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PyPreviewProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    engine::PluginPreview p;
    p.file_extension = extension;
    p.fn             = reinterpret_cast<void *>(py_preview_bridge);
    p.user_data      = user_data;
    plugin_->previews.push_back(std::move(p));

    pending_.publish.emplace_back([extension, user_data,
                                   source = plugin_->path] {
      ui::preview::Registry::instance().register_preview(
          extension, py_preview_bridge, nullptr, user_data, source);
    });
    engine::Logger::instance().debug("Python plugin registered preview for extension=" +
                                     extension);
    return *this;
  }

  // -- v2 IPluginModPage --
  PyRegistrationContext &register_modpage(const std::string &url, py::object fn) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_modpage: fn is not a callable - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PyModPageProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    engine::PluginModPage m;
    m.url       = url;
    m.fn        = reinterpret_cast<void *>(py_modpage_bridge);
    m.user_data = user_data;
    plugin_->modpages.push_back(std::move(m));
    engine::Logger::instance().debug("Python plugin registered modpage for url=" + url);
    return *this;
  }

  // -- v2 IPluginGame sort provider --
  PyRegistrationContext &register_sort_provider(py::object fn) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_sort_provider: fn is not a callable - ignored");
      return *this;
    }
    std::string gid = plugin_->game_id;
    if (gid.empty()) {
      engine::Logger::instance().warn(
          "register_sort_provider: empty game_id - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PySortProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    pending_.publish.emplace_back([gid, user_data, source = plugin_->path] {
      engine::Sorter::Registry::instance().register_provider(
          gid,
          std::make_unique<engine::Sorter::Abi>(gid.c_str(), py_sort_bridge, user_data),
          &loaded_providers.at(source));
    });
    engine::Logger::instance().debug(
        "Python plugin registered sort provider for game=" + gid);
    return *this;
  }

  // -- v2 IPluginGame identity (register_game) --
  PyRegistrationContext &
  register_game(const std::string &game_id, const std::string &display_name,
                uint32_t steam_appid = 0, const std::string &nexus_domain = "",
                const std::string &gog_id = "", const std::string &epic_namespace = "",
                const std::string &exe_windows = "", const std::string &exe_linux = "",
                const std::string &exe_macos = "") {
    require_active();
    // v3 P1: same sink path as the C ABI register_game - one record per
    // call, appended in registration order. Python clears optional fields
    // to empty, so every optional is set on the descriptor.
    engine::GameDescriptor desc;
    desc.provenance     = engine::DescriptorProvenance::Python;
    desc.plugin_path    = plugin_->path;
    desc.id             = game_id;  // empty = keep the module-name fallback
    desc.display_name   = display_name;
    desc.steam_appid    = steam_appid;
    desc.nexus_domain   = nexus_domain;
    desc.gog_id         = gog_id;
    desc.epic_namespace = epic_namespace;
    desc.exe_windows    = exe_windows;
    desc.exe_linux      = exe_linux;
    desc.exe_macos      = exe_macos;
    engine::RegistrationSink sink(*loader_, *plugin_);
    const auto &resolved = game_id.empty() ? plugin_->game_id : game_id;
    validate_game_id(resolved);
    sink.add_entity(desc, resolved);
    engine::Logger::instance().debug(
        "Python plugin registered game: id=" + plugin_->game_id +
        " name=" + plugin_->game_display_name + " nexus=" + nexus_domain);
    return *this;
  }

  // -- Stage claim (wired to StageRegistry) --
  // py::arg supports both positional and keyword calls. fn is second for
  // stage claims and third for wildcard claims and animation parsers.
  // ctx.register_stage_claim(stage_name="loot_sort", fn=fn, priority=200)
  // ctx.register_wildcard_stage_claim(game_id="g", stage_name="sort", fn=fn)
  // ctx.register_animation_parser(game_id="g", extension=".anim", fn=fn)
  PyRegistrationContext &register_stage_claim(const std::string &stage_name,
                                              py::object fn, int priority = 100) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_stage_claim: fn is not a callable - ignored");
      return *this;
    }
    if (stage_name.empty()) {
      engine::Logger::instance().warn(
          "register_stage_claim: empty stage_name - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PyStageClaimProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    std::string game_id = plugin_->game_id;
    pending_.publish.emplace_back([loader = loader_, game_id, stage_name, user_data, priority,
                                   source = plugin_->path] {
      loader->stage_registry().register_claim(
          game_id, stage_name,
          [user_data](engine::Mod &mod, engine::PipelineContext &ctx) -> bool {
            return py_stage_claim_bridge(mod, ctx, user_data) != 0;
          },
          priority, source);
    });
    engine::Logger::instance().debug("Python plugin registered stage claim: " +
                                     stage_name + " (game=" + game_id + ")");
    return *this;
  }

  // -- Wildcard stage claim (wired to StageRegistry) --
  PyRegistrationContext &register_wildcard_stage_claim(const std::string &game_id,
                                                       const std::string &stage_name,
                                                       py::object fn,
                                                       int priority = 100) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_wildcard_stage_claim: fn is not a callable - ignored");
      return *this;
    }
    if (stage_name.empty()) {
      engine::Logger::instance().warn(
          "register_wildcard_stage_claim: empty stage_name - ignored");
      return *this;
    }
    auto provider   = std::make_unique<PyStageClaimProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    std::string gid = game_id.empty() ? plugin_->game_id : game_id;
    pending_.publish.emplace_back([loader = loader_, gid, stage_name, user_data, priority,
                                   source = plugin_->path] {
      loader->stage_registry().register_claim(
          gid, stage_name,
          [user_data](engine::Mod &mod, engine::PipelineContext &ctx) -> bool {
            return py_stage_claim_bridge(mod, ctx, user_data) != 0;
          },
          priority, source);
    });
    engine::Logger::instance().debug("Python plugin registered wildcard stage claim: " +
                                     stage_name + " (game=" + gid + ")");
    return *this;
  }

  // -- Animation parser (wired to GameFeatureRegistry) --
  // Note: `extension` is currently used as a logging breadcrumb only. The
  // Game::Features::Registry keys this feature as (game_id, "animation_parser")
  // with no extension discriminator, so registering two parsers for the
  // same game at different extensions collides and priority wins. Document
  // the parameter, but do not lie about per-extension routing - the host's
  // extension dispatch (in the UI preview widget) is what selects which
  // parser is invoked for a given file.
  PyRegistrationContext &register_animation_parser(const std::string &game_id,
                                                   const std::string &extension,
                                                   py::object fn, int priority = 100) {
    require_active();
    if (!py::isinstance<py::function>(fn)) {
      engine::Logger::instance().warn(
          "register_animation_parser: fn is not a callable - ignored");
      return *this;
    }
    if (extension.empty()) {
      engine::Logger::instance().warn(
          "register_animation_parser: empty extension - parser will receive "
          "every animation file the UI routes to this game_id");
    }
    auto provider   = std::make_unique<PyAnimationParserProvider>();
    provider->fn    = std::move(fn);
    void *user_data = pending_.providers.retain(std::move(provider));

    std::string gid = game_id.empty() ? plugin_->game_id : game_id;
    auto feature    = std::make_shared<engine::AnimationParserFeature>(
        [user_data](const std::string &file_path, const std::string &base_dir)
            -> std::optional<engine::AnimationParserFeature::AnimationData> {
          return py_animation_parser_bridge(file_path, base_dir, user_data);
        });
    pending_.publish.emplace_back([gid, priority, feature,
                                   source = plugin_->path] {
      engine::Game::Features::Registry::instance().register_feature(
          gid, engine::AnimationParserFeature::type_key(), priority, feature,
          source, &loaded_providers.at(source));
    });
    engine::Logger::instance().debug(
        "Python plugin registered animation parser (game=" + gid +
        ", ext=" + extension + ")");
    return *this;
  }

  void register_image_diff() { require_active(); }

  // -- Batched tabs (plural form) --
  PyRegistrationContext &register_tabs(py::list tabs) {
    require_active();
    for (const auto &item : tabs) {
      if (py::isinstance<py::dict>(item)) {
        auto d = py::cast<py::dict>(item);
        std::string cap =
            d.contains("capability") ? py::cast<std::string>(d["capability"]) : "";
        std::string dn =
            d.contains("display_name") ? py::cast<std::string>(d["display_name"]) : "";
        std::string dp =
            d.contains("data_path") ? py::cast<std::string>(d["data_path"]) : "";
        std::string desc =
            d.contains("description") ? py::cast<std::string>(d["description"]) : "";
        std::string ph = d.contains("protocol_handler")
                             ? py::cast<std::string>(d["protocol_handler"])
                             : "";
        std::string wd = d.contains("website_domain")
                             ? py::cast<std::string>(d["website_domain"])
                             : "";
        std::string sp = d.contains("supported_platforms")
                             ? py::cast<std::string>(d["supported_platforms"])
                             : "";
        std::string ib = d.contains("insert_before")
                             ? py::cast<std::string>(d["insert_before"])
                             : "";
        std::string ia =
            d.contains("insert_after") ? py::cast<std::string>(d["insert_after"]) : "";
        register_tab(cap, dn, dp, desc, ph, wd, sp, ib, ia);
      } else if (py::isinstance<py::tuple>(item)) {
        auto t = py::cast<py::tuple>(item);
        if (py::len(t) >= 1) {
          std::string cap = py::cast<std::string>(t[0]);
          std::string dn  = py::len(t) >= 2 ? py::cast<std::string>(t[1]) : "";
          std::string dp  = py::len(t) >= 3 ? py::cast<std::string>(t[2]) : "";
          register_tab(cap, dn, dp, "", "", "", "", "", "");
        }
      }
    }
    return *this;
  }

  PyRegistrationContext &register_capability(const std::string &capability,
                                             const std::string &display_name,
                                             const std::string &data_path,
                                             const std::string &description,
                                             const std::string &protocol_handler,
                                             const std::string &website_domain,
                                             const std::string &supported_platforms) {
    require_active();
    engine::CapabilityInfo info;
    info.game_id          = plugin_->game_id;
    info.capability       = capability;
    info.display_name     = display_name.empty() ? capability : display_name;
    info.data_path        = data_path;
    info.description      = description;
    info.protocol_handler = protocol_handler;
    info.website_domain   = website_domain;

    if (!supported_platforms.empty()) {
      std::string s = supported_platforms;
      size_t pos;
      while ((pos = s.find(',')) != std::string::npos) {
        info.supported_platforms.push_back(s.substr(0, pos));
        s.erase(0, pos + 1);
      }
      if (!s.empty())
        info.supported_platforms.push_back(s);
    }

    pending_.publish.emplace_back([loader = loader_, info] {
      loader->capabilities().register_capability(info);
    });
    return *this;
  }

  PyRegistrationContext &
  register_tab(const std::string &capability, const std::string &display_name,
               const std::string &data_path, const std::string &description,
               const std::string &protocol_handler, const std::string &website_domain,
               const std::string &supported_platforms, const std::string &insert_before,
               const std::string &insert_after) {
    require_active();
    engine::CapabilityInfo info;
    info.game_id          = plugin_->game_id;
    info.capability       = capability;
    info.display_name     = display_name.empty() ? capability : display_name;
    info.data_path        = data_path;
    info.description      = description;
    info.protocol_handler = protocol_handler;
    info.website_domain   = website_domain;
    info.insert_before    = insert_before;
    info.insert_after     = insert_after;

    if (!supported_platforms.empty()) {
      std::string s = supported_platforms;
      size_t pos;
      while ((pos = s.find(',')) != std::string::npos) {
        info.supported_platforms.push_back(s.substr(0, pos));
        s.erase(0, pos + 1);
      }
      if (!s.empty())
        info.supported_platforms.push_back(s);
    }

    pending_.publish.emplace_back([loader = loader_, info] {
      loader->capabilities().register_capability(info);
    });
    return *this;
  }

  // -- Resolve file (host service) --
  std::string resolve_file(const std::string &root, const std::string &relative_path) {
    if (root.empty() || relative_path.empty())
      return "";
    try {
      const auto gf =
          engine::vfs::PathResolver(std::filesystem::path(root)).resolve(relative_path);
      if (!gf)
        return "";
      return gf->absolute().string();
    } catch (...) {
      return "";
    }
  }

  [[nodiscard]] std::string game_id() const {
    require_active();
    return plugin_->game_id;
  }

private:
  engine::PluginLoader *loader_;
  engine::PluginInfo *plugin_;
  PendingRegistration &pending_;
  std::weak_ptr<void> lifetime_;
  const std::thread::id owner_ = std::this_thread::get_id();

  void require_active() const {
    if (owner_ != std::this_thread::get_id())
      throw py::value_error("RegistrationContext requires the entry thread");
    if (lifetime_.expired())
      throw py::value_error("RegistrationContext is no longer active");
  }
};

// -- Embedded gmm module --

// Forward declaration for the Plugin base class trampoline
struct PyPluginBase;

PYBIND11_EMBEDDED_MODULE(gmm, m) {
  m.doc() = "GameModManager Python plugin API - version-agnostic";

  py::class_<PyRegistrationContext>(m, "RegistrationContext", py::dynamic_attr())
      // Fluent chaining: every method returns self
      .def("register_identity", &PyRegistrationContext::register_identity,
           py::arg("steam_appid") = 0, py::arg("gog_id") = "",
           py::arg("epic_namespace") = "", py::arg("nexus_domain") = "",
           py::arg("display_name") = "", py::arg("exe_windows") = "",
           py::arg("exe_linux") = "", py::arg("exe_macos") = "",
           py::return_value_policy::reference)
      .def("register_game", &PyRegistrationContext::register_game, py::arg("game_id"),
           py::arg("display_name") = "", py::arg("steam_appid") = 0,
           py::arg("nexus_domain") = "", py::arg("gog_id") = "",
           py::arg("epic_namespace") = "", py::arg("exe_windows") = "",
           py::arg("exe_linux") = "", py::arg("exe_macos") = "",
           py::return_value_policy::reference)
      .def("register_meta", &PyRegistrationContext::register_meta,
           py::arg("author") = "", py::arg("version") = "", py::arg("description") = "",
           py::return_value_policy::reference)
      .def("register_category", &PyRegistrationContext::register_category,
           py::arg("category") = "", py::return_value_policy::reference)
      .def("register_categories", &PyRegistrationContext::register_categories,
           py::arg("categories"), py::return_value_policy::reference)
      .def("register_settings", &PyRegistrationContext::register_settings,
           py::arg("settings"), py::return_value_policy::reference)
      .def("register_settings_tab", &PyRegistrationContext::register_settings_tab,
           py::return_value_policy::reference)
      .def("register_requirements", &PyRegistrationContext::register_requirements,
           py::arg("fn"), py::return_value_policy::reference)
      .def("register_diagnostics", &PyRegistrationContext::register_diagnostics,
           py::arg("fn"), py::arg("game_id") = "", py::return_value_policy::reference)
      .def("register_file_mapper", &PyRegistrationContext::register_file_mapper,
           py::arg("game_id") = "", py::arg("fn"), py::return_value_policy::reference)
      .def("register_save_parser", &PyRegistrationContext::register_save_parser,
           py::arg("game_id") = "", py::arg("fn"), py::arg("priority") = 0,
           py::return_value_policy::reference)
      .def("register_hook", &PyRegistrationContext::register_hook, py::arg("tag"),
           py::arg("data") = "", py::arg("fn"), py::arg("priority") = 0,
           py::return_value_policy::reference)
      .def("register_order_encoding", &PyRegistrationContext::register_order_encoding,
           py::arg("fn"), py::return_value_policy::reference)
      .def("register_deploy_strategy", &PyRegistrationContext::register_deploy_strategy,
           py::arg("deploy_fn"), py::arg("remove_fn") = py::none(),
           py::return_value_policy::reference)
      .def("register_tool", &PyRegistrationContext::register_tool, py::arg("tool_id"),
           py::arg("kind"), py::arg("fn") = py::none(),
           py::return_value_policy::reference)
      .def("register_preview", &PyRegistrationContext::register_preview,
           py::arg("extension"), py::arg("fn"), py::return_value_policy::reference)
      .def("register_modpage", &PyRegistrationContext::register_modpage, py::arg("url"),
           py::arg("fn"), py::return_value_policy::reference)
      .def("register_sort_provider", &PyRegistrationContext::register_sort_provider,
           py::arg("fn"), py::return_value_policy::reference)
      .def("subscribe_event", &PyRegistrationContext::subscribe_event,
           py::arg("event_id"), py::arg("fn"), py::kw_only(),
           py::arg("background") = false, py::return_value_policy::reference)
      .def("register_game_feature", &PyRegistrationContext::register_game_feature,
           py::arg("game_id") = "", py::arg("feature_type"), py::arg("priority") = 0,
           py::arg("folder_names")    = std::vector<std::string>{},
           py::arg("file_extensions") = std::vector<std::string>{},
           py::return_value_policy::reference)
      .def("register_game_feature_data",
           &PyRegistrationContext::register_game_feature_data, py::arg("game_id") = "",
           py::arg("feature_type"), py::arg("priority")                           = 0,
           py::arg("data") = py::dict(), py::return_value_policy::reference)
      .def("register_image_diff", &PyRegistrationContext::register_image_diff,
           py::return_value_policy::reference)
      .def("register_capability", &PyRegistrationContext::register_capability,
           py::arg("capability"), py::arg("display_name") = "",
           py::arg("data_path") = "", py::arg("description") = "",
           py::arg("protocol_handler") = "", py::arg("website_domain") = "",
           py::arg("supported_platforms") = "", py::return_value_policy::reference)
      .def("register_tab", &PyRegistrationContext::register_tab, py::arg("capability"),
           py::arg("display_name") = "", py::arg("data_path") = "",
           py::arg("description") = "", py::arg("protocol_handler") = "",
           py::arg("website_domain") = "", py::arg("supported_platforms") = "",
           py::arg("insert_before") = "", py::arg("insert_after") = "",
           py::return_value_policy::reference)
      .def("register_tabs", &PyRegistrationContext::register_tabs, py::arg("tabs"),
           py::return_value_policy::reference)
      .def("register_stage_claim", &PyRegistrationContext::register_stage_claim,
           py::arg("stage_name"), py::arg("fn"), py::arg("priority") = 100,
           py::return_value_policy::reference)
      .def("register_wildcard_stage_claim",
           &PyRegistrationContext::register_wildcard_stage_claim, py::arg("game_id"),
           py::arg("stage_name"), py::arg("fn"), py::arg("priority") = 100,
           py::return_value_policy::reference)
      .def("register_animation_parser",
           &PyRegistrationContext::register_animation_parser, py::arg("game_id"),
           py::arg("extension"), py::arg("fn"), py::arg("priority") = 100,
           py::return_value_policy::reference)
      .def("resolve_file", &PyRegistrationContext::resolve_file, py::arg("root"),
           py::arg("relative_path"))
      .def_property_readonly("game_id", &PyRegistrationContext::game_id);

  // -- Plugin base class: define in Python for clean subclassing --
  //
  // Example:
  //   class MyPlugin(gmm.Plugin):
  //       def game_info(self):
  //           return {"game_id": "skyrim", "display_name": "Skyrim SE",
  //                   "steam_appid": 489830}
  //       def tabs(self):
  //           return [{"capability": "plugins", "display_name": "Plugins",
  //                    "data_path": "Data/"}]
  //       def features(self, ctx):
  //           ctx.register_tool("loot", "advisory")
  //
  //   gmm.register(MyPlugin)
  //
  py::exec(R"(
from itertools import count as _count

class _StageView(int):
    _tokens = _count(1)

    def __new__(cls, read, present=True):
        view = int.__new__(cls, next(cls._tokens) if present else 0)
        view._read = read
        return view

class StageMod(_StageView):
    id = property(lambda self: self._read("id"))
    name = property(lambda self: self._read("name"))
    version = property(lambda self: self._read("version"))

class StageInstance(_StageView):
    game_id = property(lambda self: self._read("game_id"))
    display_name = property(lambda self: self._read("display_name"))

class StageConflicts(_StageView):
    conflict_count = property(lambda self: self._read("conflict_count"))

class StageProfile(_StageView):
    enabled_mods = property(lambda self: self._read("enabled_mods"))

class _PluginBase:
    """Base class for declarative GMM plugins.

    Subclass and override the methods you need.  The loader calls:
      - game_info() -> dict with game_id, display_name, steam_appid, etc.
      - tabs() -> list of tab dicts
      - categories() -> list of category strings
      - features(ctx) -> register tools, parsers, etc. on ctx
      - hooks(ctx) -> register game-dependent hooks on ctx
      - events(ctx) -> subscribe to events on ctx
    """
    def game_info(self):
        raise NotImplementedError("game_info() must be returned by subclass")

    def tabs(self):
        return []

    def categories(self):
        return []

    def features(self, ctx):
        pass

    def hooks(self, ctx):
        pass

    def events(self, ctx):
        pass

Plugin = _PluginBase
del _PluginBase
)",
           m.attr("__dict__"), m.attr("__dict__"));

  // Storage for Plugin classes registered via gmm.register()
  // The loader reads this after importing the module.
  m.attr("_registered_plugins") = py::list();

  m.def(
      "register",
      [m](py::object plugin_cls_or_instance) {
        // Validate that a class subclass gmm.Plugin before registering
        if (PyType_Check(plugin_cls_or_instance.ptr())) {
          py::object plugin_base = m.attr("Plugin");
          if (!PyObject_IsSubclass(plugin_cls_or_instance.ptr(), plugin_base.ptr())) {
            engine::Logger::instance().warn(
                "gmm.register(): class does not subclass gmm.Plugin - "
                "registering anyway");
          }
        }
        py::list registry = m.attr("_registered_plugins");
        registry.append(plugin_cls_or_instance);
      },
      py::arg("plugin"),
      "Register a Plugin class or instance.  If a class is passed, the "
      "loader instantiates it and calls game_info/tabs/features/etc.");
}

// -- Interpreter lifecycle --

bool engine::python_init() {
  if (s_interpreter)
    return true;

  try {
    s_interpreter = std::make_unique<py::scoped_interpreter>();
    set_session(std::make_shared<CallbackSession>());
    Logger::instance().debug("Python interpreter initialized");
    startup_thread = std::this_thread::get_id();
    s_workers.idle_gil.emplace();
    return true;
  } catch (const std::exception &e) {
    set_session(nullptr);
    s_interpreter.reset();
    Logger::instance().error("Failed to initialize Python: " + std::string(e.what()));
    return false;
  }
}

bool engine::python_load_plugin(PluginLoader *loader, const std::string &path) {
  if (!s_interpreter) {
    // Lazy initialization for the production path (Workspace-9pbc):
    // PluginLoader::load_directory() dispatches .py files straight here and
    // production startup (core.cpp) never calls python_init() explicitly, so
    // initialize on first use. python_init() is idempotent (early-returns
    // when already initialized); plugin loading runs on the main thread at
    // startup, so no additional locking is needed.
    if (!engine::python_init()) {
      Logger::instance().error("Python initialization failed, cannot load: " + path);
      return false;
    }
  }

  if (loader->is_loaded(path)) {
    Logger::instance().warn("Python plugin already loaded: " + path);
    return true;
  }

  // Keep exception formatting and destruction inside the GIL scope too.
  py::gil_scoped_acquire acquire;
  try {
    const auto resolved = std::filesystem::canonical(path);
    if (loader->is_disabled(resolved.filename().string()))
      return false;
    const auto module_name = resolved.stem().string();

    // Discovery convention: a top-level def register(ctx) or a direct
    // gmm.register(...) statement. Parse without executing sibling helpers.
    // Execute the inspected source as a package so delayed relative imports
    // still resolve after startup, even for identically named entry files.
    py::dict scope;
    scope["filename"] = py::cast(resolved);
    py::exec(R"PY(
import ast
import importlib.util
import os
import sys

with open(filename, "rb") as source:
    tree = ast.parse(source.read(), filename=str(filename))

def is_entry(node):
    if isinstance(node, ast.FunctionDef):
        return node.name == "register"
    if isinstance(node, ast.Expr) and isinstance(node.value, ast.Call):
        fn = node.value.func
        return (isinstance(fn, ast.Attribute) and fn.attr == "register"
                and isinstance(fn.value, ast.Name) and fn.value.id == "gmm")
    return False

name = "_gmm_plugin_" + os.fsencode(filename).hex()
entry = any(map(is_entry, tree.body))
del is_entry
)PY", scope);
    if (!scope["entry"].cast<bool>())
      return false;

    struct PackageGuard {
      std::string name;
      bool committed = false;
      ~PackageGuard() {
        if (!committed)
          forget_package(name);
      }
    };
    const auto package = scope["name"].cast<std::string>();
    for (const auto &entry : loaded_providers)
      if (entry.second.package == package)
        return false;
    PackageGuard guard{package};

    // Legacy bare imports also occur inside register(ctx). Remove only our
    // own path entry, even if a plugin edits sys.path during registration.
    struct PluginPath {
      py::list paths = py::module_::import("sys").attr("path");
      py::str directory;
      explicit PluginPath(py::str dir) : directory(std::move(dir)) {
        paths.insert(0, directory);
      }
      ~PluginPath() {
        for (Py_ssize_t i = 0; i < PyList_GET_SIZE(paths.ptr()); ++i) {
          if (PyList_GET_ITEM(paths.ptr(), i) == directory.ptr()) {
            if (PySequence_DelItem(paths.ptr(), i) < 0)
              PyErr_Clear();
            break;
          }
        }
      }
    };
    const py::object directory = scope["filename"].attr("parent");
    PluginPath path_guard{py::str(directory)};

    py::exec(R"PY(
import gmm
gmm._registered_plugins.clear()
spec = importlib.util.spec_from_file_location(
    name, filename, submodule_search_locations=[str(filename.parent)])
plugin = importlib.util.module_from_spec(spec)
sys.modules[name] = plugin
try:
    exec(compile(tree, str(filename), "exec", dont_inherit=True), plugin.__dict__)
except BaseException:
    gmm._registered_plugins.clear()
    sys.modules.pop(name, None)
    raise
)PY", scope);
    py::object plugin_module = scope["plugin"];

    // Build PluginInfo
    engine::PluginInfo info;
    info.path              = path;
    info.game_id           = module_name;
    info.game_display_name = info.game_id;  // fallback, overridden by register_identity
    info.abi_version       = 0;
    info.loaded            = true;

    PendingRegistration pending;
    pending.providers.loader = loader;
    pending.providers.package = package;
    PyRegistrationContext ctx(loader, &info, pending);
    auto python_context = py::cast(ctx, py::return_value_policy::copy);

    // -- Pattern 1: Legacy def register(ctx): function --
    if (py::hasattr(plugin_module, "register")) {
      validate_game_id(info.game_id);
      py::object register_fn = plugin_module.attr("register");
      register_fn(python_context);
    }
    // -- Pattern 2: Plugin base class via gmm.register(MyPlugin) --
    else {
      py::module_ gmm     = py::module_::import("gmm");
      py::list registered = gmm.attr("_registered_plugins");
      if (py::len(registered) > 0) {
        // Take the last registered plugin (most recent gmm.register() call)
        // and pop it BEFORE invoking any user method. If we crashed inside
        // game_info()/tabs()/features() and left the entry in the list, the
        // next broken plugin (no register() and no gmm.register()) would
        // silently inherit this plugin's identity.
        py::object plugin_cls_or_instance =
            registered.attr("pop")(py::len(registered) - 1);
        // Drop any stray leftover entries (defensive: only the last one is
        // semantically the active plugin for THIS load).
        registered.attr("clear")();

        // Validate the registered entry is a gmm.Plugin subclass when given
        // a class. Instances are not type-checked (they may pre-instantiate
        // a Plugin and pass the instance). A non-Plugin class would silently
        // crash on game_info() etc.; warn loudly instead.
        if (PyType_Check(plugin_cls_or_instance.ptr())) {
          py::object plugin_base = gmm.attr("Plugin");
          if (!PyObject_IsSubclass(plugin_cls_or_instance.ptr(), plugin_base.ptr())) {
            engine::Logger::instance().warn(
                "python_load_plugin: class registered via gmm.register() "
                "does not subclass gmm.Plugin - ignored");
            return false;
          }
        }

        py::object plugin_instance;
        // Check if it's a class or an instance
        if (PyType_Check(plugin_cls_or_instance.ptr())) {
          // It's a class (type object) - instantiate it
          plugin_instance = plugin_cls_or_instance();
        } else {
          // It's already an instance
          plugin_instance = plugin_cls_or_instance;
        }

        // Call game_info() to get game identity
        if (py::hasattr(plugin_instance, "game_info")) {
          py::object gi = plugin_instance.attr("game_info")();
          if (py::isinstance<py::dict>(gi)) {
            auto d = py::cast<py::dict>(gi);
            if (d.contains("game_id"))
              info.game_id = py::cast<std::string>(d["game_id"]);
            if (d.contains("display_name"))
              info.game_display_name = py::cast<std::string>(d["display_name"]);
            if (d.contains("steam_appid"))
              info.steam_appid = py::cast<uint32_t>(d["steam_appid"]);
            if (d.contains("nexus_domain"))
              info.nexus_domain = py::cast<std::string>(d["nexus_domain"]);
            if (d.contains("gog_id"))
              info.gog_id = py::cast<std::string>(d["gog_id"]);
            if (d.contains("epic_namespace"))
              info.epic_namespace = py::cast<std::string>(d["epic_namespace"]);
            if (d.contains("exe_windows"))
              info.exe_windows = py::cast<std::string>(d["exe_windows"]);
            if (d.contains("exe_linux"))
              info.exe_linux = py::cast<std::string>(d["exe_linux"]);
            if (d.contains("exe_macos"))
              info.exe_macos = py::cast<std::string>(d["exe_macos"]);
            if (info.steam_appid > 0 || !info.nexus_domain.empty()) {
              validate_game_id(info.game_id);
              ctx.register_game(info.game_id, info.game_display_name, info.steam_appid,
                                info.nexus_domain, info.gog_id, info.epic_namespace,
                                info.exe_windows, info.exe_linux, info.exe_macos);
            }
          }
        }

        validate_game_id(info.game_id);

        // Call tabs() and register them
        if (py::hasattr(plugin_instance, "tabs")) {
          py::object tabs_result = plugin_instance.attr("tabs")();
          if (py::isinstance<py::list>(tabs_result)) {
            ctx.register_tabs(tabs_result.cast<py::list>());
          }
        }

        // Call categories() and register them
        if (py::hasattr(plugin_instance, "categories")) {
          py::object cats_result = plugin_instance.attr("categories")();
          if (py::isinstance<py::list>(cats_result)) {
            ctx.register_categories(cats_result.cast<py::list>());
          }
        }

        // Call features(ctx) to register tools, parsers, etc.
        if (py::hasattr(plugin_instance, "features")) {
          plugin_instance.attr("features")(python_context);
        }

        // Call hooks(ctx) to register game-dependent hooks
        if (py::hasattr(plugin_instance, "hooks")) {
          plugin_instance.attr("hooks")(python_context);
        }

        // Call events(ctx) to subscribe to events
        if (py::hasattr(plugin_instance, "events")) {
          plugin_instance.attr("events")(python_context);
        }

        Logger::instance().debug("Python plugin loaded via Plugin base class: " +
                                 info.game_id);
      } else {
        Logger::instance().error(
            "Python plugin missing register() or gmm.register(): " + path);
        return false;
      }
    }

    pending.lifetime.reset();
    info.registered = true;
    // Capture fields needed by the post-move debug log before moving info.
    const std::string display_name = info.game_display_name;
    const std::string game_id      = info.game_id;
    const uint32_t steam_appid     = info.steam_appid;
    // All Python callbacks and conversions have succeeded. Publish in call order.
    auto inserted = loaded_providers.try_emplace(path, std::move(pending.providers));
    if (!inserted.second)
      throw py::value_error("Python plugin already active: " + path);
    try {
      for (auto &publish : pending.publish)
        publish();
      loader->add_loaded_plugin(std::move(info));
      guard.committed = true;
    } catch (...) {
      // A host registry failed during publication. Invalidate even callbacks
      // already copied out of registries before propagating the error.
      python_release_plugin(*loader, path);
      throw;
    }

    Logger::instance().debug("Python plugin registered: " + display_name + " (" + path +
                             ", game=" + game_id +
                             ", appid=" + std::to_string(steam_appid) + ")");
    return true;

  } catch (const py::error_already_set &e) {
    Logger::instance().error("Python plugin error: " + path + " - " + e.what());
    return false;
  } catch (const std::exception &e) {
    Logger::instance().error("Failed to load Python plugin: " + path + " - " +
                             e.what());
    return false;
  }
}

std::unique_lock<std::recursive_mutex> engine::PluginCallbackScope::lock_results() {
  // A provider can reenter another registry or temporarily release the GIL.
  // Never wait with the GIL held while the current provider may need it.
  static std::recursive_mutex results;
  std::unique_lock lock(results, std::try_to_lock);
  if (lock.owns_lock())
    return lock;
  if (s_interpreter && PyGILState_Check()) {
    py::gil_scoped_release release;
    lock.lock();
  } else {
    lock.lock();
  }
  return lock;
}

void engine::PluginCallbackScope::wait_until_idle() {
  // Both loader teardown and interpreter shutdown may enter with the GIL.
  // A selected Python provider can still be waiting to acquire it.
  const auto wait = [] {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [] { return active_ == 0; });
  };
  if (s_interpreter && PyGILState_Check()) {
    py::gil_scoped_release release;
    wait();
  } else {
    wait();
  }
}

namespace engine {

static void clear_python_callbacks(const std::string &p) {
  EventBus::instance().clear_source(p);
  ui::preview::Registry::instance().clear_plugin(p);
  DiagnosticsRegistry::instance().clear_plugin(p);
  DiagnoseRegistry::instance().clear_plugin(p);
  FileMapperRegistry::instance().clear_plugin(p);
  RequirementsRegistry::instance().clear_plugin(p);
  OrderEncodingRegistry::instance().clear_plugin(p);
  DeployStrategyRegistry::instance().clear_plugin(p);
  ::HookRegistry::instance().clear_plugin(p.c_str());
  PluginToolRegistry::instance().clear_plugin(p);
  SaveParserRegistry::instance().clear_plugin(p);
}

bool python_release_plugin(PluginLoader &loader, const std::string &path) {
  if (!s_interpreter)
    return false;
  py::gil_scoped_acquire acquire;
  auto it = loaded_providers.find(path);
  if (it == loaded_providers.end() || it->second.loader != &loader)
    return false;
  if (it->second.has_settings)
    PluginSettingsRegistry::instance().clear_plugin(basename_of(path));
  loader.hook_registry().clear_plugin_hooks(path);
  clear_python_callbacks(path);
  // A registry snapshot may still need the GIL or be copying borrowed results.
  // Wait before destroying providers, and refresh the iterator after dropping the GIL.
  PluginCallbackScope::wait_until_idle();
  it = loaded_providers.find(path);
  if (it == loaded_providers.end() || it->second.loader != &loader)
    return false;
  Game::Features::Registry::instance().clear_owner(&it->second);
  Sorter::Registry::instance().clear_owner(&it->second);
  // Equal-priority claims keep the first handler. Preserve unrelated claims
  // in order so an expired handler cannot shadow a reloaded plugin.
  auto &stages = loader.stage_registry();
  const auto &claims = stages.claims();
  if (std::any_of(claims.begin(), claims.end(),
                  [&](const auto &claim) { return claim.plugin_id == path; })) {
    StageRegistry remaining;
    for (const auto &claim : claims) {
      if (claim.plugin_id != path)
        remaining.register_claim(claim.game_id, claim.stage_name, claim.handler,
                                 claim.priority, claim.plugin_id);
    }
    stages = std::move(remaining);
  }
  ToolRegistry remaining_tools;
  for (const auto &game : loader.tool_registry().registered_games()) {
    for (const auto &tool : loader.tool_registry().tools_for_game(game)) {
      const auto &owned = it->second.tools;
      if (tool.game_id == game &&
          std::none_of(owned.begin(), owned.end(), [&](const auto &key) {
            return key.first == game && key.second == tool.tool_id;
          }))
        remaining_tools.register_tool(tool);
    }
  }
  loader.tool_registry() = std::move(remaining_tools);
  // Unlink first so Python destructors cannot resolve a half-destroyed provider.
  auto released = loaded_providers.extract(it);
  forget_package(released.mapped().package);
  return true;
}

}  // namespace engine

void engine::python_shutdown() {
  if (!s_interpreter || !s_workers.idle_gil)
    return;
  if (std::this_thread::get_id() != startup_thread) {
    Logger::instance().error("Python shutdown requires the initializing thread");
    return;
  }
  // Close admission and drain deferred diagnostics and event callbacks
  // before restoring the startup GIL. Pending jobs then see a closed session.
  s_workers.stop();
  {
    while (!loaded_providers.empty()) {
      auto *loader = loaded_providers.begin()->second.loader;
      const auto path = loaded_providers.begin()->first;
      python_release_plugin(*loader, path);
      std::erase_if(loader->plugins_mutable(), [&](const PluginInfo &info) {
        return info.path == path;
      });
    }
    // Detach before decref: wrapper destruction can reenter the UI release hook.
    decltype(g_preview_owners) owners;
    owners.swap(g_preview_owners);
    owners.clear();
  }
  set_session(nullptr);
  s_interpreter.reset();
}
