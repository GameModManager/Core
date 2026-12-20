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
