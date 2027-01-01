# moth

Moth is a lightweight dynamic menu for Wayland, based on dmenu and forked from the original [sewn/mew](https://codeberg.org/sewn/mew) project.

When launched, `moth` searches the directories in `$PATH` for executable programs, displays them in its menu, and runs the selected program. It does not read menu items from standard input.

## Building

To build and install moth, ensure that the following dependencies are installed:

* fcft
* pixman
* tllist
* pkg-config
* wayland
* wayland-protocols
* xkbcommon

Then run:

```sh
make
sudo make install
```

The installation provides a single executable: `moth`.

## Performance

The event loop blocks while idle and redraws are coalesced through Wayland frame
callbacks. The launcher scans `$PATH` using directory-relative checks to avoid
building temporary full-path strings. On filesystems that report directory
entry types, regular files skip an extra metadata lookup. Case-insensitive
search precomputes lowercase command names once at startup.

The default build uses `-O2`; custom `CFLAGS` can override or extend it.
