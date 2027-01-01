> Status: CURRENT (2026-12-31) how `PosixIO` opens a file by name and which inodes it refuses.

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
- **The bound.** At most `detail::moved_name_reopens` (16) reopens, 17 opens in all. If the name still moved under the last one, the open throws `std::system_error(ENOENT, std::generic_category())`, "open existing journal file: the name kept moving". A name an unlink removed fails its reopen's `openat` with `ENOENT` too, as a missing name always has. A caller tells a moving or missing name (`system_error`, `ENOENT`) from a breach (`runtime_error` that is not a `system_error`).
- **Read-only and read-write alike.** The loop does not depend on the access mode.
- **A create never reopens.** `O_CREAT | O_EXCL` made the inode; if it has no link by the `fstat`, someone removed the name the create just made, and the create refuses it as a breach.

Under Xapiand's race (reads by name beside an activation that renames a staged volume over the name), 1287 of 20000 single opens met a moved name; exhausting the bound needs the name to move, or to stay on an unlinked inode, for 65.5 ms of reopens.

## Evidence

`test/open_replaced_test.cc` (CTest `completion_open_replaced`):

- `open_beside_replace`: at least 20000 opens, alternating read-write and read-only, beside at least 5000 renames of a new version over the name; every open succeeds and reads one whole version the writer wrote.
- `bound`: the `replace_opened` seam (called after each `openat`, before the checks) renames a new version over the name at every open; the open throws `system_error(ENOENT)` after exactly 17 opens, read-only and read-write. Moved at each of the first 16 opens only, it opens and reads the last version.
- `refusals`: a hard link (both names), mode `0622`, a FIFO, and `st_nlink == 0` on a create (the seam unlinks the new name; one open, no reopen) are refused as breaches; another uid's file is refused too (`chown` as root; otherwise `/etc/passwd` through a `PosixIO` that admits a shared directory).
