# Core plugin callback contracts

The [ABI headers](../external/abi/include/) define the binary layouts. These
notes describe Core's V1, V2 and V3 adapters and optional host symbols.

## Installing plugins

Only install plugins and dependencies you trust. Native code and embedded
Python run inside Core with its process permissions, including access to
files, environment variables, network resources and in-process data available
to Core. Discovery skips disabled basenames. For eligible Python files the
loader temporarily adds the plugin directory to the import path and loads
the module as a package rooted there.
Top-level code and dependency imports can run **before registration**, even
when registration subsequently fails. This path requires no signature or
allow-list and provides no sandbox. Disabling a filename does not prevent
another module from importing it.

## Registration and execution

Finish loading all directories on the startup thread before starting workers.
Keep registrations fixed while consumers run. Drain workers, callbacks and
plugin widgets before unloading. Registry lookup locks do not protect plugin
state or keep a library loaded.

Pass the original registration context only during its synchronous entry call,
on the entry thread. Its bridge, sink and host-owned user data expire on return.
Do not retain or copy the context for later registration. Core checks the
active context on that thread, but a stale address can be reused. Python
registration methods expire at the end of loading, including on failure.
Keep deferred code and plugin-supplied user data alive independently through
the last invocation. A plugin may copy the wizard or resolver function and
its service-specific arguments during registration.

| Callback | Execution and borrowing rules |
| --- | --- |
| Stage claims and FOMOD wizard | Pipeline caller thread. V2 mod, instance, conflicts and profile slots correspond to V1 `GmmModHandle`, `GmmInstanceHandle`, `GmmConflictIndexHandle` and `GmmProfileHandle`. Use the V1 accessors on the corresponding tokens only. Optional slots may be null. Pass the current mod back to the wizard synchronously on that thread. The caller supplies the JSON buffer and capacity including the terminating NUL. |
| Save parsers and overlays | Save scans can run on workers. Overlay input is borrowed during parsing. Expect overlapping scans and UI activity. Avoid UI access. |
| Tool invocation and widget previews | Settings invokes registered tools on the UI thread. PreviewWindow embeds a returned QWidget on the UI thread. Return a widget suitable for Qt parent ownership or null. Keep preview state alive while in use. |
| Animation parser and renderer | The preview consumer can render repeatedly after parsing. Keep the opaque animation and render function alive for all frames. |
| Hooks, inline events, order encoding, deploy/remove, validation, downloads and sorting | Run on the invoking thread. Events can re-enter plugin code. No general UI affinity or process-wide serialization. |
| Requirements, diagnostics, mappings and guided fixes | Run on the collector or fix caller's thread, with Python row collection on a worker. Serialize collection through copying a provider's results when it reuses scratch storage. V2 diagnosis is separate from V1 plugin messages. Registration alone does not guarantee a UI consumer. |

Treat all input pointers and opaque tokens as borrowed for the call unless
specified otherwise. Never dereference engine tokens or transfer them between
threads. Synchronize shared plugin state across callbacks. Do not propagate
exceptions across the C boundary.

## Results and release

Use NUL-terminated strings. Counted arrays must cover the declared count and
respect header limits. Use null and zero for absent optional buffers. On
failure, clean up partial plugin allocations before returning failure.

* **Save and animation parsers** fill host-provided output structs. On success
  Core copies and frees transferred allocations with host C `free`. Allocate
  each separately with a compatible `malloc`. This includes save strings and
  plugin names, negotiated screenshot bytes, medium names, the all-files
  array and strings, animation frames, layer arrays, RGBA bytes, states and
  state names. Inline arrays remain part of the output struct. Render returns
  a fresh width × height × 4 byte buffer with positive dimensions or null.
  Raw animation handles remain plugin-owned.
* **Save overlay** returns null or a separately allocated struct, title,
  subtitle, parallel key/value arrays and individual strings under the same
  allocator rule. Core releases them during parsing.
* **V2 resolve_file** returns null or a host allocation. Release it once with
  `void gmm_release_resolved_file(char *)` when available. Otherwise use
  `free` only with a compatible heap. If compatibility is unknown and the
  release symbol is missing, skip the call. V1/V2 have no plugin deallocator
  slot for parser results. Mixed CRT heaps require an agreed allocator or
  a future ABI extension.
* **Sort** borrows the input names and returns a plugin-owned pointer array
  of at most the input count. Terminate shorter results with a null pointer.
  Always append the sentinel for older hosts. Keep names and array valid
  until Core copies them. Core frees neither.
* **V1 diagnostics** writes NUL-separated messages into the supplied buffer.
  Terminate each message within capacity and leave an empty final message
  if space remains. **V2 diagnosis, mappings and
  requirements** return provider-owned arrays with an explicit count. Keep
  arrays valid through synchronous copying. Core copies requirement strings
  by value. The diagnosis and mapping registries also copy strings into
  owned snapshots. Keep native guided-fix functions and their data valid
  until unload. Python retains each fix through its result batch.

## ABI v1 host accessors

Use handles only on the pipeline thread during the stage callback that supplied
them. Pass each handle only to accessors for its kind. All mutations, including
profile and conflict changes, must run on that thread before the callback
returns. Handles are opaque tokens. Unknown, expired, wrong-kind and
off-thread handles behave like null handles, including for the FOMOD wizard.
Nested callbacks temporarily suspend the enclosing callback’s handles.

The engine owns returned strings. `gmm_instance_root`,
`gmm_instance_path_for` and `gmm_conflict_winner` share a thread-local
buffer with the optional game directory and extra path lookups. Copy the
result before the next call to **any** of these functions
on that thread or before returning from the callback, whichever comes first.
A longer result can reallocate the buffer and leave an earlier pointer dangling.

```cpp
std::string root = gmm_instance_root(instance);
std::string mods = gmm_instance_path_for(instance, GMM_INSTANCE_MODS);
std::string owner = gmm_conflict_winner(conflicts, "textures/example.dds");
```

`gmm_mod_set_state` accepts one forward step at a time through Downloaded →
Extracted → Installed → Staged → Deployed. Other requests leave the state unchanged.

`gmm_conflict_add_file` ignores null and empty mod IDs. A missing path returns
an empty winner. A populated path returns the first owner's nonempty ID.

## Optional V2 save extensions

With `gmm_abi_extensions.h`, Core queries each V2 library before registration
using `gmm_query_extensions_v1(GMM_EXTENSIONS_V1, sizeof(GmmRegistrationCtxV2),
sizeof(GmmSaveDataV2))`. An absent export or null reply selects legacy V2.
Core rejects a non-null table with a short layout, wrong version or missing
`parse_save` or `release_save`. The table stays immutable until unload.
The optional `gmm_abi_features()` mask still controls screenshot and file
copies and legacy medium-plugin support.

Core passes the registered parser and its user data to the same module's
`parse_save`. The output starts zeroed with `struct_size` set. Core copies
all three counted lists in order, including entries beyond the 256 slots
in the legacy overlay view. Each nonempty array must contain the declared
number of non-null, NUL-terminated strings. Core rejects truncation, changed
output size, invalid arrays, oversized fixed counts and inconsistent RGBA
dimensions or byte lengths. Dynamic arrays over 1,048,576 entries fail
explicitly. A parse error never retries the fixed-size parser.

The module owns all counted output, including the legacy view. Core calls
its `release_save` once after every invocation, even on failure. The highest
priority overlay for the registered game ID runs while that view is live.
Core copies the rows and releases each non-null overlay through the overlay
provider's `release_overlay` when available, even if a different module
parsed the save. Without that slot, overlays use legacy allocation rules.

Legacy V2 save and overlay allocations must be separately freeable with
Core's `free`, which requires a compatible C runtime. Core cleans up partial
legacy output too. Leave unused pointers null and counts accurate on failure.
Legacy fixed arrays cannot signal a list silently shortened to 256 entries.

## V3 directory validation

With the extended SDK, Core first passes `GMM_VALIDATE_DIR_UTF8` a
`GmmValidateDirArgs` containing a borrowed UTF-8 path valid for the call.
Return `GMM_OK` and write a `uint8_t` of 1 to accept or 0 to reject.
Only `GMM_UNSUPPORTED` requests the historical `GMM_VALIDATE_DIR` call,
which takes a live `std::filesystem::path` and a `char` output and requires
a compatible C++ runtime. Core built with the original SDK uses that method
directly. Unsupported legacy validation abstains. Errors reject the directory.

## Python callback lifetime and ordering

Both stage registration methods call `fn(mod, instance, conflicts, profile)`
synchronously. The four integer-compatible views carry opaque tokens. Zero
means the input is absent. Never dereference tokens or use them as stable IDs.
Read `mod.id`, `mod.name`, `mod.version`, `instance.game_id`,
`instance.display_name`, `conflicts.conflict_count` and `profile.enabled_mods`
during the call. Check optional inputs for truthiness first. A missing input
or a retained view after return or exception raises `ValueError` on field
access. Copied strings, counts and the tuple of enabled mod IDs remain valid.

Native and default Python event handlers run inline in subscription order.
The publisher waits for them. A slow observer that needs only the event data
can opt in with `ctx.subscribe_event("mod_installed", record, background=True)`.
The bridge copies the ID and JSON at its turn and returns without taking the
GIL. One worker decodes and delivers queued observations in FIFO order.
The queue holds up to 256 pending deliveries. When full, it rejects new
observations and logs a warning once per overflow burst. Synchronous handlers
are unaffected. Concurrent publishers can interleave. Inline handlers may finish before an
earlier queued observer. Unload can cancel pending observations. Shutdown
discards pending work and waits for the current callback.

Background observers must be thread-safe and must not touch widgets or wait
for the UI thread. Python callbacks still contend for the GIL. Keep priority
hooks, stage decisions, parsers, sorters and other result providers synchronous.
Tools and previews run on their calling thread to preserve widget affinity.

The Plugins tab calls Python row diagnostics with a plugin name on a worker.
Zero-argument game diagnostics run on the refresh caller’s thread.
These providers must also avoid widget access and waits on the UI thread.
Native diagnostics run inline. Only the newest pending refresh is retained.
Each v2 problem owns its descriptions. A copied guided fix retains its Python
result batch until released. Invoking a retained fix after unload does nothing.

## Optional Core lookups

Probe for these C symbols at runtime before use. They do not change the V1
enum or registration tables. Each returns a borrowed `const char *` or null
when unavailable. Copy string results before the next accessor on that thread
and before returning from the callback. Legacy `gmm_instance_path_for` returns
an empty string for unsupported kinds.

| Signature | Result |
| --- | --- |
| `gmm_instance_extra_path(GmmInstanceHandle, const char *key)` | Instance path for `overwrite`, `plugins`, `cache_archives` or `cache_thumbnails`. |
| `gmm_instance_active_profile(GmmInstanceHandle)` | Configured active profile name. |
| `gmm_instance_game_dir(GmmInstanceHandle)` | Configured game installation directory. |
| `gmm_stage_mod_dir(GmmModHandle)` | Current stage's installed folder after InstallStage records the final name, including Rename. Before that point the lookup fails even when the mod ID is known. |
| `gmm_stage_deploy_target(GmmModHandle)` | Current pipeline destination using staging or game root, on-disk prefix casing and the optional mod ID suffix. The directory need not exist. |

## Native V1, V2 and Python

Core does not apply registered file mappings to deployment plans, select
plugin deploy or removal strategies, or encode order edits through plugins.
V1 discards order and deployment callbacks. V2 and Python retain providers
for explicit registry calls. Registration logs a warning in each case.

Runtime hooks match the plugin's primary game ID exactly. Each registration
runs synchronously, highest priority first and in registration order for ties.
Native callbacks receive a private, NUL-terminated UTF-8 JSON string through
`void *data`. Copy it before returning. Python receives the same JSON text
as the second argument to `fn(tag, payload)`.

For example, `{"event":"after_scan","game_id":"skyrim","count":23}` reports
23 accepted rows. For `before_deploy`, `count` is the number of deployment
candidates. For `conflict_resolution`, it is the number of resolved files.
Changing the buffer has no effect on the operation or later callbacks.

Registration data remains separate. Native registrations still set game
knowledge even with a null callback. Other tags have no automatic dispatch.
Explicit registry calls and event bus subscriptions remain independent.
Registration changes affect subsequent dispatches. Unload waits for active
snapshots, so never initiate unload from inside a callback.

V1 diagnostics run per plugin row. V2 diagnostics run once per materialized
Plugins panel refresh for the selected game, even with no plugin rows.
The panel tooltip shows game-wide summaries. Guided fixes are not invoked.
Python providers accepting a plugin name use the row path, including those
with an optional name. Zero-argument providers use the game path.

## V3

Core dispatches method-set version 1 of two capabilities. Other capabilities
and unsupported versions produce loader warnings.

- `tool` receives `GMM_TOOL_INVOKE` with null input and output. Core uses
  the game ID as the tool ID, or `tool` for an app-wide binding.
  For the same V3 binding within one loader, the highest priority wins.
  Equal priorities retain the first provider.
- `detection.validator` follows [V3 directory validation](#v3-directory-validation).
  Hosts with the extended SDK negotiate the UTF-8 method first. Only the
  legacy method requires a compatible C++ runtime. All applicable validators
  must accept or abstain.

The legacy game record exposes the first Steam ID. `PluginLoader::game_lists`
copies all Steam IDs, aliases and executable names from the owning descriptor.
The wizard checks all declared Steam IDs. Exact game IDs precede aliases
during resolution. Executable names carry no platform mapping and do not
automatically configure a launcher.
