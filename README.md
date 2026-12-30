# tw

**Your torrents in one C file.** tw is a terminal front end for
transmission-daemon: a live list, single keys for everything, and no library
beyond libc. No curses, no RPC code, no config file to parse.

![tw with eight torrents: seeding, downloading, one marked, one with an error](tw.png)

## Why another one

- **It is small.** One file of C99, about 1,400 lines. It builds in well under a second.
- **A magnet link cannot run a command.** tw talks to the daemon through
  `transmission-remote`, always with `fork` and `execvp`. No shell sees the link,
  and the tests check that.
- **Starting and stopping the daemon does not freeze it.** Both run in the background.
  The status line counts the seconds, and `q` still quits at once.
- **Names stay in line.** Wide characters are measured, and control bytes in a
  torrent's name show as `?`.

## Keys

| Key | Does |
|---|---|
| `j` `k` `g` `G` `^D` `^U` | move |
| `Space`, `v`, `Esc` | mark, mark all, clear the marks |
| `p` | pause, or start again |
| `d` | remove, keep the data |
| `D` | remove and delete the data, after a `y` |
| `a` | add a magnet, a URL or a file; the clipboard is filled in for you |
| `l` | the files: `Space` skips or fetches, `+` `-` set the priority |
| `S` `X` | start or stop the daemon |
| `?` | all of them |

`p`, `d` and `D` act on the marked torrents, or on the row under the cursor.

## Install

It needs `transmission-remote` in your path. `xclip` fills in the clipboard and
`notify-send` shows a note when the daemon starts or stops; tw works without both.

    make
    make install        # as root, to /usr/local

`S` and `X` call `torrent start` and `torrent stop`. A script that does this is in
`contrib/torrent`: it runs the daemon as your user, only while you want it, and the
RPC port listens on localhost only. Copy it into your path, or put your own commands
in `config.h`.

Options are in `config.h`, which the first `make` copies from `config.def.h`.
Tested on Linux with Transmission 4.

## Tests

    make test

The tests put a script in the place of `transmission-remote`. They compare what tw
prints and every argument it passes, with real key presses through a pty. They need
`script` from util-linux, and no daemon.

## License

MIT/X. See `LICENSE`.
