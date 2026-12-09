# Syncthing on the HiBy R1

## Install and pair

1. Download the Linux `mipsle` archive from the
   [official Syncthing releases](https://github.com/syncthing/syncthing/releases).
   Verify the release's signed checksum list. With the card mounted on your
   computer, put the package on it using the matching archive digest.

   ```sh
   python3 scripts/syncthing/stage-r1.py "$archive" "$archive_sha256" "$card_mount"
   ```

2. On the R1, open **Wireless → Syncthing → Install from microSD**. Approve
   the install if you trust the card package. Sonix checks the copied
   executable against its SHA-256 file before installing it.
3. Open **Pair device** and expand **This player’s Device ID**. Scan the
   QR code or copy the ID into Syncthing on the other device. Share its
   music folder with the player and copy that device's ID and the shared
   folder ID.
4. On the same page, enter the other device's ID, hostname or IP address,
   and shared folder ID. A bare address uses TCP port 22000. For a different
   port, enter `host:port` or `[IPv6-address]:port`. Select **Pair**. The
   **Use Syncthing** switch controls when the player syncs. Open **Edit
   connection** to update the source later.
5. The R1 receives music into **Syncthing Music** on the card. Keep the
   player awake and on Wi-Fi for large initial transfers.

To avoid typing the IDs, put a UTF-8 `pairing.txt` in the
`Syncthing Setup` folder on the card. Use three lines in order: the other
device's ID, its address, and the shared folder ID. Select **Import from
microSD** and review the fields before saving. Remove the file from
the card after pairing if you want to keep those details private.

## Sync music and playlists

Turn on **Use Syncthing** to receive updates. **Sync now** reconnects the
peer so a source running the Sonix playlist exporter can publish a fresh
update immediately.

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
bind to loopback. Sync stops for suspend and USB card export.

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
