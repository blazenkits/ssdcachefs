# ssdcachefs

## What
A FUSE filesystem that allows you to store deep learning models (or really any file) on your HDD and use your SSD as a LRU cache. 

It allows high throughput via FUSE passthrough.

This is very rudimentary and intended for people running local LLMs and NOT large scale compute.

Requires Linux 6.9+

## Why

- Having an HDD for auxiliary model storage on my PC, it always pained me how much time I waste reloading models when benchmarking them. 
- `rclone` works but is slow (~500MB/s) due to FUSE overhead. This repo approaches native SSD speed due to passthrough.
- Maybe useful for ComfyUI users? idk

## How

- **You get one mount point** (e.g. `/models`) that shows the full source tree on the HDD
- **Opening a file decides hit or miss:**
  - **Cached and still valid:** the SSD copy is used
  - **Not cached:** the whole file is copied HDD → SSD first, then the copy is used
- **Reads and mmap after open:** the kernel serves them straight from the SSD copy (FUSE passthrough); the daemon isn't involved
- **Unit of caching:** whole files
  - Suited to files read start to end (model weights, datasets)
- **Cache layout:** `<cache-dir>/data/<hex inode number>`
  - Renaming a file in the source keeps its cached copy
- **Validity check:** each copy stores the source's size and modification time (ns) in xattrs
  - Checked on every open; a mismatch means the copy is replaced
- **Eviction:** least recently used first, when the size limit or the free-space floor is reached
  - LRU order is kept in each copy's atime, so it survives restarts
- **Files bigger than the cache limit:** never cached; read from the source
- **Writes:** go to the source only, and drop any cached copy
  - The source is always the real copy: the cache can be deleted at any time without losing data

### Example measurement

- **Hardware:** NVMe SSD (Samsung 990 EVO Plus) and SATA HDD (Toshiba HDWD120), Linux 7.0
- **Test:** sequential read of a 4.9 GiB safetensors file, page cache dropped first

| Read | Speed |
|---|---|
| ssdcachefs, cached | 3.3 GB/s (same as reading the SSD file directly) |
| rclone `--vfs-cache-mode full`, cached | 551 MB/s |
| ssdcachefs, first read (copy from HDD) | ~180 MiB/s (HDD-bound) |

## Requirements

- **Linux 6.9 or newer** with `CONFIG_FUSE_PASSTHROUGH=y`
  - Check: `grep FUSE_PASSTHROUGH /boot/config-$(uname -r)`
- **libfuse 3.16 or newer** (`fuse3` package and its development headers)
- **A C++20 compiler, `make`, `pkg-config`**
- **`CAP_SYS_ADMIN`** for the daemon, needed for passthrough
  - Without it, everything still works, but every read goes through the daemon (much slower)
- **Source:** a local filesystem with stable inode numbers (ext4, xfs, btrfs, …)
- **Cache directory:** a filesystem that supports `O_TMPFILE` and user xattrs (ext4, xfs, btrfs)

| Distribution | Packages |
|---|---|
| Debian / Ubuntu | `sudo apt install build-essential pkg-config fuse3 libfuse3-dev` |
| Fedora | `sudo dnf install gcc-c++ make pkgconf fuse3 fuse3-devel` |
| Arch | `sudo pacman -S base-devel fuse3` |

## Build

```
git clone <this repository> ssdcachefs
cd ssdcachefs
make                      # builds build/ssdcachefs
sudo make install         # installs /usr/local/bin/ssdcachefs (PREFIX=... to change)
```

## Test

```
make test                                        # without passthrough
sudo setcap cap_sys_admin+ep build/ssdcachefs    # enable passthrough (lost on rebuild)
make test                                        # again, with passthrough
```

- **Runs in `.testwork/`** inside the repository (under 1 GB of scratch files, about a minute)
- **The first lines of the output say whether passthrough was on**

## Usage

```
ssdcachefs [options] <source> <mountpoint>
```

- **Example:**
  ```
  ssdcachefs --cache-dir /mnt/ssd/ssdcachefs --cache-max-size 200G -o allow_other /mnt/hdd/models /models
  ```
- **Runs in the foreground** and logs to stderr; stop it with `fusermount3 -u <mountpoint>` or Ctrl-C
- **The cache directory** is created if missing; it must be empty or one ssdcachefs created before

| Option | Meaning |
|---|---|
| `--cache-dir DIR` | SSD cache directory (required) |
| `--cache-max-size SIZE` | cache size limit, e.g. `200G` (required) |
| `--min-free SIZE` | keep this much free on the cache filesystem (default `1G`) |
| `--timeout SECONDS` | kernel attribute/entry cache time (default `10`) |
| `--threads N` | max worker threads (default `64`) |
| `--no-passthrough` | never use FUSE passthrough |
| `-o OPTS` | extra FUSE mount options, e.g. `allow_other` |
| `-v`, `--verbose` | log cache misses and evictions; `-vv` also logs every hit |
| `-d`, `--debug` | FUSE debug output |

- **Sizes** accept `K`, `M`, `G`, `T` (powers of 1024)
- **Granting passthrough without `sudo` each run:** `sudo setcap cap_sys_admin+ep /usr/local/bin/ssdcachefs`
  - Needs repeating after every reinstall; the systemd unit below avoids this
- **`-o allow_other`** (other users can see the mount) needs `user_allow_other` in `/etc/fuse.conf` unless run as root

## Run as a systemd service

1. **Copy the example unit:**
   ```
   sudo cp deploy/ssdcachefs.service /etc/systemd/system/ssdcachefs.service
   ```
2. **Edit `/etc/systemd/system/ssdcachefs.service`:**
   - `User=`: the account that owns the source files
   - `ExecStart=`: your cache directory, size limit, source and mountpoint
   - `RequiresMountsFor=`: the filesystems holding the source and the cache
   - The mountpoint in `ExecStartPre=` and `ExecStop=`
3. **Start it and enable it at boot:**
   ```
   sudo systemctl daemon-reload
   sudo systemctl enable --now ssdcachefs.service
   ```
4. **Check:**
   ```
   systemctl status ssdcachefs
   findmnt <mountpoint>                                # type fuse.ssdcachefs
   journalctl -u ssdcachefs -b | grep passthrough      # "passthrough: on"
   ```

- **The unit grants `CAP_SYS_ADMIN`** (`AmbientCapabilities`), so no `setcap` is needed
- **Several mounts:** copy the unit under different names, one per source/cache pair
- **Replacing an existing rclone (or other) mount on the same path:** stop and disable that service first, or add `Conflicts=<its unit>` to this one

### AppArmor (Ubuntu and similar)

- **Usually not needed:** with `CAP_SYS_ADMIN`, the daemon mounts directly
- **If the mount is denied** and the journal shows AppArmor messages for `fusermount3`:
  ```
  # edit the mountpoint in the rule first
  sudo sh -c 'cat deploy/apparmor-fusermount3.local >> /etc/apparmor.d/local/fusermount3'
  sudo apparmor_parser -r /etc/apparmor.d/fusermount3
  ```

## Behaviour and limitations

- **The first open of an uncached file waits for the whole copy**
  - At 180 MiB/s, a 10 GB file takes about a minute
  - Programs with short open timeouts may give up
- **With passthrough, while a file is open from its SSD copy:**
  - **Opening it for writing fails with `ETXTBSY`** ("Text file busy")
  - **If the source changed, new opens fail with `EBUSY`**, never serving stale data
  - Both clear once the earlier handles are closed
  - Reason: the kernel requires every open of a file to share one backing file
- **Changes made directly on the source** (not through the mount) are detected at the next open
  - `stat` and directory listings may lag by up to `--timeout` seconds
- **Permissions:** the source's real ownership and modes are enforced (`default_permissions`)
  - Files created through the mount are owned by the daemon's user
- **Symlinks are shown as symlinks**
  - Relative links inside the source tree are served from the cache
  - Absolute links point outside the mount and bypass it
- **Only files on the source's own filesystem are cached**
  - Files on filesystems mounted inside the source are served directly
- **Not supported through the mount:** extended attributes, `ioctl`
  - File locks work, but only on the local machine
- **Change detection uses size and mtime**
  - A change that keeps both (e.g. `touch -r`) is not detected; delete the cache entry or the whole cache to force a refresh

## Crash safety

- **The source is never modified by the cache:** only real writes through the mount touch it
- **New copies stay invisible until complete:**
  - Written as unnamed files (`O_TMPFILE`), flushed with `fdatasync`
  - Only then given their name (`linkat`)
  - A crash or power loss mid-copy leaves nothing behind
- **At startup:**
  - Scans `data/` and rebuilds the index from the xattrs
  - Drops entries with missing or wrong labels
  - Never deletes files that can't be its own
- **Cache directory protection:** the daemon refuses to start if the directory
  - has files but not the `.ssdcachefs` marker
  - overlaps the source or the mountpoint
  - is in use by another ssdcachefs process (`flock`)
- **Clearing the cache:** stop the daemon, then `rm -rf <cache-dir>`

## Logs

- **Service:** `journalctl -u ssdcachefs -f`
- **Quiet by default:** startup, warnings, errors and refused opens only
- **More detail:** add `-v` or `-vv` to the command line (in the unit: `ExecStart=`)

| Line | Logged at | Meaning |
|---|---|---|
| `refused: ino …` | always | open refused under passthrough (see above) |
| `copy failed: …` | always | copy aborted; the file was read from the source instead |
| `warning: …`, `error: …` | always | something went wrong |
| `miss: ino … copied in …` | `-v` | copied from the source on this open |
| `evict: ino … (reason)` | `-v` | copy deleted: `lru`, `disk space`, `source changed`, `written`, … |
| `bypass: ino …` | `-v` | not cached (bigger than the cache, or no room) |
| `hit: ino …` | `-vv` | served from the SSD copy (one line per open) |

- **`ino`** is the source file's inode number in hex: `find <source> -inum $((16#<ino>))` gives its path

## Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `passthrough: OFF (needs CAP_SYS_ADMIN)` | grant the capability (`setcap`, or the systemd unit) |
| `passthrough: OFF (kernel does not support it)` | kernel older than 6.9 or built without `CONFIG_FUSE_PASSTHROUGH` |
| `refusing to use it` at startup | cache dir has foreign files; use a new or empty directory |
| `Transport endpoint is not connected` | the daemon died; `fusermount3 -uz <mountpoint>`, then start it again |
| `Text file busy` / `Device or resource busy` on open | see *Behaviour and limitations*; close the other handles |
| Every open is a `miss` (with `-v`) | the source's mtimes change (e.g. a sync tool); check with `stat` |

## Uninstall

```
sudo systemctl disable --now ssdcachefs.service
sudo rm /etc/systemd/system/ssdcachefs.service /usr/local/bin/ssdcachefs
rm -rf <cache-dir>
```

## Files

- `src/ssdcachefs.cc`: the filesystem
- `tests/run_tests.sh`: functional tests
- `deploy/ssdcachefs.service`: example systemd unit
- `deploy/apparmor-fusermount3.local`: example AppArmor rule
- `LICENSE`: MIT license

## License

- MIT: see `LICENSE`
