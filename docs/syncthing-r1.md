# Syncthing on the HiBy R1

## Install and pair

1. Stage the signed Syncthing package with the [R1 release tool](r1-card-release.md).
2. On the R1, open **Wireless → Syncthing → Install from microSD**.
   For an existing installation, use **Update from microSD**. The update
   pauses sync, replaces the executable, and retains the current pairing.
3. Open **Pair device** and expand **This player’s Device ID**. Scan the
   QR code or copy the ID into Syncthing on the other device. Share its
   music folder with the player and copy that device's ID and the shared
   folder ID.
4. On the same page, enter the other device's ID, hostname or IP address,
   and shared folder ID. A bare address uses TCP port 22000. For a different
   port, enter `host:port` or `[IPv6-address]:port`. Select **Pair**. The
   **Use Syncthing** switch controls when the player syncs. Open **Edit
   connection** to update the source later.
5. The R1 receives music into **Syncthing Music** on the card. The
   screen can turn off during a transfer. The player stays awake while
   files are moving or a scan is making progress.

To avoid typing the IDs, put a UTF-8 `pairing.txt` in the
`Syncthing Setup` folder on the card. Use three lines in order: the other
device's ID, its address, and the shared folder ID. Select **Import from
microSD** and review the fields before saving. Remove the file from
the card after pairing if you want to keep those details private.

## Sync music and playlists

Turn on **Use Syncthing** to receive updates when the player is awake.
**Sync now** requests a session immediately, subject to network and
memory availability. An active transfer continues. A new session lets a
source running the Sonix playlist exporter publish a fresh update.

On that source, the exporter publishes relative M3Us and a sync receipt
in `_sonix_playlists`. Sonix reads the lists under **Music → Playlists**
and refreshes the music index after audio changes. **Up to date** means
the receipt arrived, the folder has no pending files, and the index
refresh finished. You can turn Wi-Fi off and keep playing. The screen
shows the last completed update for the current card session.

The player watches local Syncthing events and periodically reconciles status.
When the event history is complete, the library refresh can start in the
common parent of the changed music files. After a restart or missed events,
the normal library refresh checks the whole card or the selected scan folders.

With an ordinary Syncthing share, **Connected** means the peer is online.
Use Sonix's library scan to add music from that share to the music index.

## Network and storage

Use a LAN address to connect directly over Wi-Fi. A full `.ts.net`
hostname or Tailscale IP uses the R1's loopback SOCKS5 transport. For that
address, enable and sign in to Tailscale under **Wireless → Tailscale**.
The R1 initiates a TCP connection to the configured port on the source device. Make
sure the source accepts traffic from the R1 there, including its tailnet policy
when applicable. Syncthing verifies the source device certificate against the
Device ID you entered.

The R1 uses one receive-only folder and one known peer. Discovery, relays,
WAN port mapping, telemetry, and auto-updates are disabled. The daemon runs
at reduced CPU priority and uses one copy worker, one hash worker, and a
soft Go memory target of 10 MiB. The administration API and peer listener
bind to loopback. The player checks the peer's TCP route before starting
Syncthing and gives foreground streaming priority. The receiver gets up
to two minutes to open its index and start syncing. Once it is working,
30 seconds without progress lets the player release its memory and retry
with a delay.
After a completed sync it checks again on wake or after five minutes
while the player is already awake. Sync also stops for suspend and USB
card export.

The binary, Syncthing configuration, GUI API key, and device identity stay
in root-only internal storage. The received music and sync index live on
the card. The card package can be removed after installation. Deletions
on the source device also propagate to the R1.

## Browser asset trials

The player uses the Syncthing REST API on loopback. To compare package sizes
from the same verified upstream source, supply a vendored source tree, Go,
Zig, a MIPS strip tool and the SquashFS tools.

```sh
MIPS_STRIP=/path/to/mipsel-linux-gnu-strip \
    scripts/r1/build-syncthing-variants /path/to/syncthing v2.2.0 ./variants
```

The `full` profile retains the upstream browser UI. The `lean` profile
retains the UI and uses only WOFF2 for its icon font. The `api` profile
uses the upstream `noassets` build and provides the REST API for the Sonix
wizard. All use the same sync engine and the normal 64 KiB LZO add-on
format. See the [release tool](r1-card-release.md) to sign a selected package.
