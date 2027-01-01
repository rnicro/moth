# moth

Moth is a lightweight dynamic menu for Wayland, based on dmenu and forked from the original [sewn/mew](https://codeberg.org/sewn/mew) project.

When launched interactively or without input, `moth` lists executable programs in `$PATH` and runs the selected program. When newline-separated input is piped into `moth`, it behaves as a general menu and prints the selected item to standard output.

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
