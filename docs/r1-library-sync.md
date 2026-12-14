# Manual library sync on the R1

The Mac mini publishes a one-way audio and playlist catalog. The R1's **Music → Sync library** tile checks it once and copies changes over HTTPS. Files under the existing `Syncthing Music` card directory remain available in Sonix, including its `_sonix_playlists` lists. Tracks point to the existing music files. This manual version leaves files removed from the source on the card.

## Prepare a test

Use a disposable source and card directory first. Build the Homelab `sonix-playlists` helper and export relative M3Us as usual. For manual verification, start `serve-library` with `--music-root`, `--playlists-root`, `--catalog-dir`, `--token-file`, `--cert`, `--key`, and the intended private LAN `--listen` address. The helper publishes a snapshot at startup, and only the published files are available through that session. Use a unique random token in a private file and a certificate trusted by Sonix for the configured hostname.

Use `serve-library --check-paths` with `--music-root` and `--playlists-root` to check playlist paths without reading audio. Use `--catalog-only` with the three directory flags to build a verified catalog without starting a listener. To use the latest Aurral lists, pass their source directory as `--playlists-root` and Aurral's absolute music path as `--aurral-root`. The publisher builds portable M3Us without modifying those source lists. It maps entries to the actual catalog spelling, reports unavailable tracks, and leaves an old playlist on the card if every entry in its replacement is unavailable. Filenames that collide on the card stop publication.

Reuse the same private SSD `--catalog-dir` across publications. The first publication hashes the audio. Later publications reuse hashes for files whose identity, size, modification time and change time match the saved fingerprints. The R1 still verifies the bytes it downloads.

For a card that already holds the library, use `sonix-playlists seed-library --catalog /absolute/path/library-v1.tsv --card-music '/Volumes/Card/Syncthing Music'` on the Mac. It reads the card and writes the verified-file ledger after comparing file digests. It makes no copies of the music. Safely eject the card when it finishes.

Use a private `SONIX_CONFIG` profile or the player's internal settings for the manually provisioned `[library_sync]` section. Set `url` to the HTTPS origin without a trailing slash and `token` to the corresponding bearer token. A test CA may be set as `[network] ca_bundle` in the temporary profile. Keep test credentials and trust material outside source control. The player validates the source hostname.

If the catalog connection drops while Wi-Fi remains connected, Sonix tries once more. A file can resume up to three times within the same tap, and it stops after two consecutive attempts without data. If Wi-Fi disconnects, reconnect and tap **Sync library** again. Sonix checks the source revision, verifies the resumed file and publishes the playlist after its files. The partial stays separate from playable files. The worker exits when the session ends. No timer starts a sync.
