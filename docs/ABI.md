# ABI v1 host accessors

The frozen declarations live in [gmm_abi_v1.h](../external/abi/include/gmm_abi_v1.h).
These notes describe the Core host implementation.

Use handles only on the pipeline thread during the stage callback that supplied
them. Pass each handle only to accessors for its kind. All mutations, including
profile and conflict changes, must run on that thread before the callback
returns. Handles are opaque tokens. Unknown, expired, wrong-kind and
off-thread handles behave like null handles, including for the FOMOD wizard.
Nested callbacks temporarily suspend the enclosing callback’s handles.

The engine owns returned strings. `gmm_instance_root`,
`gmm_instance_path_for` and `gmm_conflict_winner` share one thread-local
buffer. Copy the result before the next call to **any** of these three functions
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

The Plugins tab calls Python diagnostics with a plugin name on a worker.
These providers must also avoid widget access and waits on the UI thread.
Native diagnostics run inline. Only the newest pending refresh is retained.
Each v2 problem owns its descriptions. A copied guided fix retains its Python
result batch until released. Invoking a retained fix after unload does nothing.
