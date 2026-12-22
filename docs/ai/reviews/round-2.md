> Frozen history. Open items moved to Jira project KAN (see `../README.md`).

# Core review, round 2

Living document. Round 1 is resolved and no longer tracked. Each item: Problem /
Solution / Why this is the best option. Status is updated as work lands.

Scope: new issues found on `main` after the round-1 reconciliation (PR #470).
cppcheck (warning + performance) on engine, platform, runtime, app and cli found
nothing real.

## Status

| # | Item | Severity | Status |
|---|------|----------|--------|
| N1 | App updater installed unauthenticated code | high | **Fixed** (see below) |
| N3 | Statistics tab freezes the UI on large instances | medium | Open |
| N6 | No cross-process lock per instance: headless launch and the GUI can deploy at once | medium-high | **Fixed** |
| N7 | LoversLab URL check disagreed with the HTTP client: session cookie could go to another host | medium | **Fixed** |
| N8 | Dead install-time deploy plumbing (`DeployStage`, strategy object, `.gmm_staging` root) | low | Open |
| N9 | A running game is forgotten if GMM quits or crashes: no session record, no adoption, leaked staging | medium-high | Open |
| N4 | `modl://` provider fetches any https host | low | Open |
| N5 | Platform ratchet drift from `icon_manager.cpp` OS branches | low | **Fixed** (SF Symbols mapping moved behind `Platform::native_icon_names`) |

Dropped: "CI never runs the tests" - intentional, builds are manual.

## N1. App updater installed unauthenticated code (fixed)

**Problem.** The macOS updater downloaded a `.dmg`, mounted it at a fixed
`/Volumes/...` path through `std::system` with concatenated shell strings and
copied it into `/Applications` with no authenticity check. Windows and AppImage
were disabled for exactly this reason.

**Solution (as built).**
- `engine/update/update_signature.*`: Ed25519 verification (OpenSSL). The public
  key is compiled in via `-DGMM_UPDATE_PUBLIC_KEY=<64 hex>`; an empty key
  verifies nothing, so installs stay off until a key is provisioned.
- `engine/update/update_download.*`: the only place an update is fetched.
  Signature first, then the asset into a private `0700` directory, verified
  before it is returned; any failure deletes the staging directory.
- Release workflow signs every asset to `<asset>.sig` with
  `secrets.UPDATE_SIGNING_KEY`; the Linux build reads `vars.UPDATE_PUBLIC_KEY`.
- macOS: `QProcess` argument lists, read-only mount inside the staging dir,
  `ditto` beside the target, swap by rename with rollback. No `system()` left.
- AppImage: copy beside `$APPIMAGE`, rename over it, relaunch.
- Windows: stays off until the packaging repo ships an installer with a defined
  silent-install command; the UI offers the release page.
- `engine/update/update_offer.h`: skip-this-version and 24h cadence policy
  (tested). `Settings::skipped_update_version`.
- `ui/update/`: `UpdateController` (scheduled check, off the UI thread) and
  `UpdateDialog`: **Download and Restart** / **Skip This Version** / **Cancel**.
  Builds that cannot install show **Open Release Page** instead. Settings has a
  "Check for updates now" button.

**Why this is the best option.** One verified-download path for every platform,
no shell, nothing unauthenticated is ever installed, and the prompt behaves like
Sparkle/WinSparkle.

**To switch auto-install on (one-time, outside the code).**
1. `openssl genpkey -algorithm ed25519 -out update.pem`
2. Repo secret `UPDATE_SIGNING_KEY` = contents of `update.pem`.
3. Repo variable `UPDATE_PUBLIC_KEY` =
   `openssl pkey -in update.pem -pubout -outform DER | tail -c 32 | od -An -v -tx1 | tr -d ' \n'`
4. Cut a release; the next build verifies against that key.

Not yet exercised end to end: no release exists, so the install paths were only
syntax-checked and the signature/policy code unit-tested.

## N6. Nothing stopped two processes from changing one instance at once (fixed)

**Problem.** The single-instance guard (`MultiProcess`, `QLockFile` in the config
dir) is app-wide and only applies to GUI launches. Headless launches
(`--headless`, the Steam-shortcut path) skip it entirely, and `--multiple`
skips it on purpose. No code takes a lock on the instance itself (a search for
file locks finds only the app guard). So a headless launch can run its
deploy/undeploy while the open GUI deploys, undeploys, installs or reorders the
same instance. The ledger, the `Original_Files` backups and the staging tree are
read-modify-write on disk, so interleaving can lose ledger entries, park the
wrong "original", or leave a half-undeployed game folder. Two headless launches
race the same way. In-process mutexes do not help across processes.

**Solution.** One `InstanceLock` in `engine/instance/`: an exclusive lock on
`<instance_root>/.gmm.lock` (`QLockFile`, which is already a dependency, with a
live-holder check so a crash never leaves it stuck). Take it around every
operation that mutates deploy state: deploy, undeploy, install/remove of mods,
restore. Hold it for the operation only, not for the game's runtime.
Headless waits a bounded time, then refuses with a clear reason ("this instance
is busy: GameModManager is deploying"), through the existing
`launch_blocked` + reason path. The GUI shows the same reason instead of
starting a second deploy.

**Why this is the best option.** A lock on the thing being protected (the
instance), rather than on the app, is correct for every entry point at once:
GUI, headless, `--multiple`, and any future CLI command. It is one small
class used at the few mutation choke points (the pipeline and `ModStore`
already funnel them), reuses `QLockFile`, and turns silent corruption into a
visible, recoverable "busy" message.

**As built.** `engine/instance/instance_lock.*` (`QLockFile` on
`<instance_root>/.gmm.lock`, live holder never stolen, dead owner cleaned up).
Taken by `prepare_launch_params` for the whole deploy/staging step (GUI and
headless), by the Deploy Management redeploy/remove task, and around the
headless profile reconcile. Wait up to 5 s, then refuse with "This instance is
busy: another GameModManager process (PID n) is deploying or changing it."
(through `launch_blocked` for launches, a warning box in the GUI). Not held for
the game's runtime. Tests: `tests/engine/instance_lock_test.cpp`. Not yet
covered: game-exit undeploy and mod install/remove do not take the lock.

## N7. LoversLab URL check could be fooled into sending the session cookie elsewhere (fixed)

**Problem.** `Provider::is_loverslab_url` found the host by slicing the string
at `/?#` and `:`. A pasted link such as
`https://a.loverslab.com:x@evil.com/files/file/1/?do=download` has the userinfo
`a.loverslab.com:x`, so the check saw `a.loverslab.com` and passed, while the
HTTP client connected to `evil.com` and sent the stored LoversLab session cookie
there. It also accepted plain `http://`. Reachable only by pasting a crafted
link into Downloads > From URL, so it needs social engineering, but the result
is a stolen login session.

**Solution (as built).** Parse with `QUrl` in strict mode and require https, no
userinfo, port 443 or none, host `loverslab.com` or a subdomain, and a
`/files/file/` path. `tests/engine/loverslab_url_test.cpp` covers the userinfo,
fragment, lookalike-domain, http and port cases.

**Why this is the best option.** The check now uses the same URL grammar as the
client instead of a hand-rolled slicer, so the two cannot disagree.

## N8. Dead install-time deploy plumbing

**Problem.** `DeployStage` is never added to any pipeline (the template is
Extract / FOMOD / Install) and its `execute()` always fails with "use the
instance deployment workflow". Yet `SettingsController` still builds a
`Deploy::Core` strategy for every pipeline, runs the OverlayFS support probe
(which forks `unshare`) to decide which one, stores `ctx.deploy_strategy`, which
nothing reads, and points `w_->staging_dir_` at the `.gmm_staging` parent, which
is not where launches stage (they use `.gmm_staging/session-<uuid>`). A stale
comment there also says FOMOD installs abort with a warning; they are supported.

**Solution.** Delete `deploy_stage.{h,cpp}` (and its assertion in
`tests/engine/pipeline_test.cpp`), the strategy construction and probe in
`SettingsController`, and `staging_dir_`/`ctx.deploy_strategy`. Keep
`ctx.staging_dir` and `gmm_stage_deploy_target`, which are part of the plugin
ABI. Fix the stale comment.

**Why this is the best option.** It removes a process fork per instance load,
a second (wrong) notion of "the staging directory", and a stage that can only
fail. The real deploy path (`prepare_launch_params` + ledger) stays the single
owner of deployment.

## N9. A game launched by one GMM run is invisible to the next

**What was checked first (and is sound).** Accounting for descendants is correct
by construction. The launch supervisor
(`platform/linux/linux_platform.cpp`, `supervise_launch`) is a subreaper in its
own process group; the game is set up in its child, which joins the launch
cgroup before starting anything; the supervisor exits only when `waitpid(-1)`
returns `ECHILD`, i.e. when no descendant is left. So the SKSE case is covered:
when the loader dies after starting Skyrim, Skyrim is re-parented to the
supervisor and keeps the session open. A standalone replica of the reap loop
(loader that double-forks a `setsid` grandchild and exits at once) confirmed the
supervisor only sees `ECHILD` after the grandchild ends. The stop path walks the
tree level by level (TERM, then KILL after 3 s, each new orphan becomes a direct
child), `cgroup.kill` is atomic, and an unverifiable state fails safe ("Cannot
verify game exit. Changes are on hold."). What can never be caught is a process
that leaves the tree by asking another daemon to start it (`systemd-run`, D-Bus
activation, the Flatpak portal, an already-running Steam client). Nothing in the
launch path does that today.

**Problem.** The accounting lives only in memory of the GMM process that
launched the game (`running_process_pid_`, `cgroup_path_`, the
`OverlayStaging` object). The supervisor deliberately outlives GMM, so if GMM is
closed (nothing warns or blocks: `MainWindow::closeEvent` never looks at a
running game) or crashes while the game runs:
- the next GMM start sees no game (`running_process_pid_ <= 0`), so everything
  guarded by it is allowed: removing mods (`ModStore`), toggling, reordering,
  redeploy and undeploy under the running game, and the queued-changes flush;
- `create_launch_cgroup` explicitly never adopts an old session, and nothing
  scans for populated `gmm-launch-*` cgroups, so the session is never closed;
- `OverlayStaging` logs "Game exit unconfirmed. Staging retained" and nothing
  ever removes `.gmm_staging/session-*` afterwards (the directory is the live
  lowerdir of the running game, so it must not be deleted blindly either), and
  the empty `gmm-launch-*` cgroup directories also stay behind.

**Solution.** Recover the session from live OS state, with no file of our own.
In-memory state cannot work (it dies with the process that has to remember it),
but the kernel already remembers every running process, so identify the session
there:
1. Give the supervisor an identity: pass `--instance=<hash of instance root>
   --session=<uuid>` in its argv (it is already a re-exec of the GMM binary), and
   use the same uuid in the cgroup name (`gmm-launch-<uuid>`) and the staging
   directory name (`session-<uuid>`).
2. On start and on instance switch, one `SessionRecovery` step (the `/proc` and
   cgroup reads behind the `Platform` interface) lists same-user processes whose
   cmdline is a GMM supervisor for this instance, and cross-checks populated
   `gmm-launch-*` cgroups. A match is a live session: adopt it. The watchdog then
   polls membership instead of `waitid` (the supervisor is no longer our child),
   and every existing running-game guard keeps working.
3. Staging directories and empty cgroup directories whose uuid has no live
   supervisor or populated cgroup are leftovers: verify the ownership marker,
   then remove them.
4. An adopted session ends through the normal path (cgroup removal, staging
   cleanup, queue flush), so there is one finish path, not two.

**Why this is the best option.** It reuses the supervisor/cgroup design that is
already correct and only fixes who remembers it. The kernel is the single source
of truth for "is a game running in this instance" and cannot go stale the way a
file can (a crash would otherwise leave a record that needs PID-reuse checks);
it also lets the instance lock (N6) and every `running_process_pid_ > 0` guard
rely on one answer. No new
kill logic and no polling of `/proc` snapshots. Without it, quitting or crashing
mid-game silently disables the safety rules that protect the deployed files.

## N3. Statistics tab freezes the UI on large instances

**Problem.** `StatsContentWidget::refresh()` runs from `showEvent` and walks five
directory trees on the UI thread (the instance root already contains mods and
downloads, so they are counted twice), then writes `statistics.ini`.

**Solution.** One pass over the instance root, files classified by top-level
directory, on the thread pool with a "Calculating..." state and a generation
counter to drop stale results.

**Why.** One walk instead of five, no double counting, UI thread never blocks.

## N4. `modl://` provider fetches any https host

**Problem.** `engine/uri/modl/provider.cpp` downloads from any https URL in a
link, including loopback and private ranges.

**Solution.** Reject loopback, link-local and private addresses after DNS
resolution and on every redirect, in the shared download validator.

**Why.** One check in one place covers every provider.

## Verified on `main`, nothing to do

Priority store, ModStore removal path, launch error reporting, argument
splitter, deploy ledger v2, framed NXM IPC, keyring (QtKeychain is live; the XOR
file keyring is read-only migration), archive extraction, download URL
validation and the network layer.

Also checked in the second pass: plugins load only from the app's own install
folder; credentials and cookies are redacted and not forwarded across hosts;
load-order and profile writers are atomic; mutable statics in the engine are
mutex-guarded; deploy refuses to degrade across volumes (EXDEV) and never
overwrites an unparked original; the long file walks in `ModActions` are behind
explicit user actions.

Overlay launch path (second pass): one `lowerdir` (a per-launch staging tree of
symlinks), so the 4 KiB mount-option limit and the 500-layer limit never apply;
the `clone()` child allocates nothing; overlay option values are escaped; each
session has an ownership marker and is cleaned only after confirmed exit.

Not yet audited: Windows platform layer, Nexus update check, LoversLab auth,
Python plugin host trust model, downloads-tab directory scans.
