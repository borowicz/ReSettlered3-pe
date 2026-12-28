# Privacy

ReSettlered III does not ship analytics, a crash reporter, or an install identifier.
Nothing in this repository phones home on startup.

## What stays on this machine

Saved games, `settings.ini`, `registry.dat`, and `resettlered3.log` live in the per-user
data folder (`~/Library/Application Support/ReSettlered3` on macOS,
`~/.local/share/ReSettlered3` on Linux, or `--user-dir`). The log is rotated locally to
`resettlered3-previous.log`. It records the OS, CPU, memory, GPU, and display name.
Player addresses and Direct-IP resolutions are written only with `-v`.

`--profile` writes a sample report to the path you pass. Screenshots and `--wav` captures
are files you name. None of these are uploaded.

## Network

The game's own Winsock `gethostbyname` does not query DNS. A name that is not this
machine, `localhost`, or a dotted IPv4 address fails closed. Direct-IP resolves only the
host you type.

LAN browse sends a UDP discovery probe on the local network (port `47624` by default).
Hosting listens on that port. Session passwords are checked when someone joins. They are
not included in discovery replies, join replies, or session-description broadcasts.
A passworded game is advertised with DirectPlay's `DPSESSION_PASSWORDREQUIRED` bit
(`0x400`) and an empty password field. Multiplayer traffic is not encrypted.

## Community maps

Opening Options → Maps, or running `tools/install_maps.py`, downloads a catalog and
`.map` files from `https://github.com/settlers-united/s3-maps`. There is no Personal
Edition fork of that map library. The request uses a fixed User-Agent
(`ReSettlered3-MapBrowser/1.0` or `ReSettlered3-MapInstaller/1.0`) and no machine id.
GitHub sees the IP address of the machine that asked.

Downloads are HTTPS only, ignore `~/.curlrc` in the game (`curl -q`), refuse redirects
off `api.github.com` and `raw.githubusercontent.com` in the installer, and stop at 8 MiB.
Branch names and map filenames are checked before anything is written under `Map/User`.
Map bytes are not signed. A compromised catalog can still supply a hostile `.map`, which
the original game parser will load.

## Personal Edition forks

Runtime lineage credited upstream is `fthomys/ReSettlered4` (GPL-3.0-or-later). The
Personal Edition repository we track for that line is
`https://github.com/borowicz/ReSettlered4-pe`. This tree vendors the runtime. It is not
a submodule of that fork.
