# Finder, Spotlight and account helpers

The Mac UI uses Apple's Spotlight panel and Finder. These guest components work with the host's filtered Linux volume, file action service and search feed. They target the Intel guest's standard `darwin` user, UID 501.

| Component | Purpose |
| --- | --- |
| `LinuxFiles.app` | Adds Finder Services for opening a terminal, copying a Linux path and inspecting files. Checks that targets belong to `/Volumes/Linux`. Shows the Linux indexing switch beside Spotlight. |
| `LinuxFinder.appex` | Bundled Finder Sync extension. Its direct menu may require approval or fail to appear. Use Finder's Services submenu when available. |
| `TuxIndex.app` | Maintains separate Mac and Linux Core Spotlight records. Handles opening and revealing eligible results. |
| `AccountEvents` | Registers the native account and catalog services for a GUI login and retries on relevant app activations. |
| `TuxMetadata` | Answers a subset of metadata queries for Spotlight, Finder and `mdfind` through the agent. Uses the guest's MetadataUtilities framework. |
| Disk image helpers | The optional [disk opener](../../guest/disk-opener/) supplies the Finder app and read-only command-line client. The installer expects both in the driver directory when enabled. |

## Build and registration

Run from the repository root. Use an Apple SDK with Intel support, its SDK settings and framework stubs, Clang and an LLVM Mach-O linker. Set `LD64` to the linker if it isn't in `$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin` or on PATH. Use a dedicated build directory.

```sh
export MACSDK=/path/to/MacOSX.sdk
desktop/guest/build "$PWD/build/metal/driver"
```

To install or repair these components independently, stop the desktop first. Back up the guest before upgrading it. The guest must already have been prepared by `fwprep`.

```sh
desktop/guest/install.py --root "$HOME/.local/share/Apfelkern/root" \
    --driver "$PWD/build/metal/driver"
```

The installer derives a job cache from the active guest cache and leaves the firmware backup untouched. It refuses to replace an existing metadata service or unknown files in a target bundle. Updates go through staged copies with rollback on errors. Re-running against an unchanged installation leaves the files in place. If a later firmware preparation regenerates the job cache, repeat registration after preparation.

The Linux application manager generates the login script that registers the Finder components and starts TuxIndex. This installer does not manage login preferences or Finder favorites. To pin Linux, open `/Volumes` in Finder and drag Linux to Favorites.

## Apple Account support

The guest installer compares the Intel launch cache with Apple’s preserved job definitions. It derives on-demand copies for Identity Services, IMCore and Apple Media Services under `/Library/Application Support/Apfelkern/AccountJobs`. These jobs stay out of the global launch cache. The desktop helper registers the services for the current GUI login. It also registers Commerce and Apple Media engagement when the two original job files match the reviewed Tahoe definitions. All five remain under launchd’s control. The helper retries when an account client opens and asks launchd to start both catalog components when the App Store activates. Existing services keep running.

For the reviewed Intel Tahoe 26.7.3 desktop, the launcher restores seven native event subscriptions across six agents for account changes, notifications and Drive. It checks the original and active files before the Mac boots and restores the previous versions after shutdown. It skips the change if the firmware differs. If a file changed during the session, it preserves both versions for review. See [cloud_start.py](../cloud_start.py) and [cloud_events.py](../cloud_events.py). No replacement account identity, password or account token is supplied.

The file-event bridge watches the Mac user's CloudStorage and Mobile Documents subtrees with a limited watch budget. It ignores unrelated Library subfolders. A signed-out machine can test local changes. Sign-in, sync between devices and App Store downloads require separate verification.

To test against the matching prepared firmware, run these from the repository root. The checks read the system job definitions. They use memory and temporary copies for edits and recovery tests.

```sh
library="$HOME/.local/share/Apfelkern/root/System/Library"
python3 -IB desktop/tests/test_cloud_events.py "$library"
python3 -IB desktop/tests/test_cloud_start.py "$library"
```

Older firmware preparation removes five additional jobs used by Apple Account, iCloud Drive, CloudKit and push notifications. To restore these jobs from your own Intel firmware, finish all other guest installation steps first. Keep the desktop closed and use the firmware tool built by the base build.

```sh
root="$HOME/.local/share/Apfelkern/root"
build/host/fwprep intel-cloud-jobs -root "$root" -apply
```

Keep the sibling directory `root.icloud-backup` with that guest. To undo only this five-job update, run `build/host/fwprep intel-cloud-jobs -root "$root" -rollback` before making further launch-cache changes. The command checks the backup and refuses to overwrite later edits. It can also take an explicit `-backup DIR` outside the guest on the same filesystem. Use the same location for both operations.

## Brave startup

On some Intel Tahoe 26.7.3 installations, the per-user CryptoTokenKit agent (`ctkd`) repeatedly exits. Brave can then wait for a reply while starting its token watcher. If the Dock icon keeps bouncing, close the Mac desktop and try one boot from the repository root with the [desktop components](../../README.md#build-and-install) installed.

```sh
TUX_CTK_MODE=system ./scripts/tuxintosh-launch
```

The launcher checks the agent, system daemon and launch cache against the tested definitions. On a match it temporarily disables the per-user agent so the system service handles token requests. It restores the agent after shutdown and checks for an interrupted restore at the next boot. It leaves the system daemon, keychains and browser profile alone.

To keep this setting for both the app and login session, run `printf 'system\n' > build/metal/bin/ctkd-mode` in your own build. Remove that file to return to the default, or set `TUX_CTK_MODE=normal` for one boot. Leave the default in place if you depend on per-user smart-card extensions. Those extensions have not been tested in this mode.

The startup check covered opening a local page with a clean profile. A tab that hangs after the browser opens may have a separate cause.

## Search scope

The Mac scan covers Applications, System Applications and the current user's Applications, Desktop, Documents and Downloads. It limits a pass to 40,000 entries, 2,048 directories and 14 levels. The host sends eligible Linux records in batches with up to 4,096 UTF-8 bytes of text per document. Turning Linux indexing off removes its donated items. Registered Linux apps are separate LaunchServices applications.

Queries support a subset of filename, text and scope predicates. Changes can require a new query. To recover from stale result selection after a handoff, the agent can request a restart of the hidden Spotlight UI. It checks process identity and window visibility first.

## Offline checks

```sh
python3 -B desktop/guest/test_install.py
mkdir -p build/tests
clang -std=c11 -Wall -Wextra -Werror desktop/guest/spotlight/RulesTest.c -o build/tests/feed-rules
build/tests/feed-rules
```

The installer tests use synthetic files in temporary directories. They check registration, conflict handling, repeat installation, upgrades and rollback. The C checks cover projected paths, search preferences and feed cursors. These tests do not start macOS or establish end-to-end search behavior.
