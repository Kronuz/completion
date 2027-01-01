> Status: CURRENT (2027-01-01) how `PosixIO` opens a file by name and which inodes it refuses.

# Opening a file: a moved name reopens, a breach refuses

`PosixIO::open_file` (`posix.h`) is the one path from a name to a descriptor: `open_existing`, `open_existing_read_only`, `create_exclusive`, their `_into` forms, the reclaim opens and the owner file all go through it. It opens the name under the backend's directory descriptor with `O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC` (`O_CREAT | O_EXCL` for a create; a create then sets its mode with `fchmod`), `fstat`s the descriptor, and accepts it only if the inode is the caller's to own.

## The rule

An inode is accepted when it is a regular file, owned by the effective uid, has exactly one link, is neither group- nor other-writable, and is on the directory's device. Anything else is a breach and throws `std::runtime_error`:

| What `fstat` shows | Create | Existing name |
|---|---|---|
| Not a regular file (a FIFO, a device) | breach | breach |
| Another uid | breach | breach |
| Mode with `0022` bits (`0622`, `0666`) | breach | breach |
| `st_nlink > 1` (a hard link) | breach | breach |
| Another device | breach (`journal file must share its directory's device`) | breach (same) |
| `st_nlink == 0` | breach | moved name: reopen |
| All of the above pass | accepted | accepted |

Every breach but the device's reads `journal file requires exclusive ownership and a singly linked regular inode`.

## A moved name

An existing-name open whose descriptor's inode has `st_nlink == 0` lost its only name between `openat` and `fstat`: a rename took the name for another inode (strata's install activation, a manifest `replace`), or an unlink removed it. The descriptor is closed without being used, and the name is opened again; the new descriptor faces every check above from the start. So the reopen accepts only an inode that passes them all, which is what the name holds now; it accepts nothing the single open refused except the descriptor it drops.

- **The pause.** Each reopen waits first: 1 µs before the first, doubling to 32.8 ms before the sixteenth, 65.5 ms in all (`detail::moved_name_pause`). On Linux the name keeps resolving to the unlinked inode for the rest of the rename: `vfs_rename` moves the name's dentry to the new inode only after the filesystem's `rename` has dropped the old inode's link, and a lookup does not wait for the rename. Back-to-back reopens can all land inside that window. Measured under ThreadSanitizer on Linux (`unpaused_window` in the test, CI job 164415335287): beside 5001 renames, 2137 of 1223318 back-to-back opens found the name still on an unlinked inode, and the longest run was 115 opens over 248 µs on one inode, 114 of them with the name still resolving to it. Without the pause, 16 of 90366 opens there spent all 17 opens inside one window (CI run 53090760962); macOS shows no such window (longest run 2 opens, 2 distinct inodes, none with the name still on them).
- **The bound.** At most `detail::moved_name_reopens` (16) reopens, 17 opens in all. If the name still moved under the last one, the open throws `std::system_error(ESTALE, std::generic_category())`, "open existing journal file: the name kept moving": the inode it opened went stale under its name, and no other path of `open_file` raises `ESTALE`. A name that is absent, or that an unlink removed (its reopen's `openat` finds nothing), throws `ENOENT`, as a missing name always has. A caller tells a name that kept moving (`ESTALE`: retry) from an absent one (`ENOENT`), and both from a breach (`runtime_error` that is not a `system_error`).
- **Read-only and read-write alike.** The loop does not depend on the access mode.
- **A create never reopens.** `O_CREAT | O_EXCL` made the inode; if it has no link by the `fstat`, someone removed the name the create just made, and the create refuses it as a breach.

Under Xapiand's race (reads by name beside an activation that renames a staged volume over the name), 1287 of 20000 single opens met a moved name; exhausting the bound needs the name to move, or to stay on an unlinked inode, for 65.5 ms of reopens.

## A reclaim candidate

The reclaim opens (`open_reclaim_candidate`, `open_reclaim_candidate_read_only` and their `_into` forms) keep a file only if it passes `detail::reclaimable_file`: the rule above, plus mode `0600` and the directory's device. They check it twice, the name first and then the opened descriptor:

1. **The name.** `fstatat` (no symlink follow) of the name; a name that fails, or is absent, returns empty without opening it.
2. **The descriptor.** `open_file` opens the name, `fstat`s the descriptor and applies the same check. A failed descriptor is closed and the reclaim returns empty (`false` for `_into`, null otherwise). A failed `openat` returns empty too when the name no longer passes, and throws its errno when it does.

A candidate whose name moved reopens like any existing-name open, and gives up with `ESTALE` after the bound. An `_into` reclaim that returns `false` leaves its destination closed and reusable: the same destination takes the next open or reclaim.

## Evidence

`test/open_replaced_test.cc` (CTest `completion_open_replaced`):

- `open_beside_replace`: at least 20000 opens, alternating read-write and read-only, beside at least 5000 renames of a new version over the name; every open succeeds and reads one whole version the writer wrote.
- `bound`: the `replace_opened` seam (called after each `openat`, before the checks) renames a new version over the name at every open; the open throws `system_error(ESTALE)` after exactly 17 opens, read-only and read-write. Moved at each of the first 16 opens only, it opens and reads the last version.
- `absent`: an existing-name open of an absent name, and of a name the seam unlinks at its first open, throws `system_error(ENOENT)`, read-write and read-only; never `ESTALE`.
- `refusals`: a hard link (both names), mode `0622`, a FIFO, and `st_nlink == 0` on a create (the seam unlinks the new name; one open, no reopen) are refused as breaches; another uid's file is refused too (`chown` as root; otherwise `/etc/passwd` through a `PosixIO` that admits a shared directory).

`test/reclaim_descriptor_test.cc` (CTest `completion_reclaim_descriptor`): each reclaim form refuses a candidate that fails on its descriptor (mode, hard link, unlink, symlink, FIFO swapped in after the name check) and an absent name, by value and without a descriptor left open; a valid candidate, a renamed-over one included, is reclaimed with its content; a refused `_into` leaves its destination closed and reusable.
