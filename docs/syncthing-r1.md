# Syncthing on the HiBy R1

The optional package lives in internal storage. Its index and received files
live on the microSD card. Sonix starts Syncthing while Wi-Fi and the writable
card are available, and stops it for USB card export and suspend.

## Set up the R1 as a receiver

1. In Syncthing on the NAS, copy the NAS Device ID and choose a folder ID for
   the music share. Use a send-only folder on the NAS if the R1 should never
   publish changes back to it. Deletions on the NAS also propagate to the R1.
2. Obtain the official [Syncthing v2.2.0 MIPS little-endian archive](https://github.com/syncthing/syncthing/releases/tag/v2.2.0)
   or build the smaller R1 package with `scripts/syncthing/build-r1.sh`.
   Prepare a fresh local directory using the NAS Device ID, its TCP address,
   and the shared folder ID. The script checks the official archive checksum
   and generates a private receiver configuration.

   ```sh
   python3 scripts/syncthing/prepare-r1.py --archive syncthing-linux-mipsle-v2.2.0.tar.gz \
     --nas-id "$nas_id" --nas-address "$nas_address" --folder-id music ./r1-sync
   ```

   For a binary built from source, use `--binary` in place of `--archive`.
   Set the address to `tcp://HOST:22000` with the NAS's LAN address or
   full tailnet hostname. The R1 initiates the connection. Permit TCP 22000
   from the R1 at the NAS, or the specific port entered above.
3. With USB debugging enabled and the card mounted by Sonix, install the two
   files. The first command checks for a fresh installation. When replacing
   just the binary later, turn Syncthing off and preserve the configuration
   and identity files.

   ```sh
   adb shell 'test ! -e /usr/data/sonix-syncthing && mkdir -m 700 /usr/data/sonix-syncthing &&
              mkdir -p "/mnt/sd_0/Syncthing Music"'
   adb push ./r1-sync/syncthing /usr/data/sonix-syncthing/syncthing
   adb push ./r1-sync/config.xml /usr/data/sonix-syncthing/config.xml
   adb shell 'chmod 700 /usr/data/sonix-syncthing/syncthing &&
              chmod 600 /usr/data/sonix-syncthing/config.xml'
   ```

4. Open **Wireless → Syncthing** and turn on **Use Syncthing**. For a NAS
   tailnet address, turn on **Connect over Tailscale** and connect under
   **Wireless → Tailscale**. This mode uses the loopback SOCKS5 listener with
   TCP over the tailnet and disables direct fallback. In LAN mode, the
   receiver dials the configured NAS directly.
5. To see the R1's device ID and transfer status, run
   `adb forward tcp:8384 tcp:8384` and open
   [localhost:8384](http://127.0.0.1:8384). Add the R1's device ID at the NAS
   and share the same folder ID with it. When finished, run
   `adb forward --remove tcp:8384`.

The generated configuration uses one receive-only folder, one peer, one
copy worker, and one hash worker. Discovery, relays, WAN port mapping,
telemetry, and auto-updates are disabled. The R1 runs the daemon at reduced
CPU priority and uses a soft Go memory target of 10 MiB.
The R1's administration page binds to loopback. Keep the configured sync
listener on loopback and pair via the known NAS address. Rescan the Sonix
library after the first sync. Keep the player awake and on Wi-Fi for large
initial transfers.

The official build is the performance default. The optional source build
keeps native SQLite and the local web UI, and drops QUIC and self-updates.
It is smaller and transferred the disposable benchmark more slowly.
