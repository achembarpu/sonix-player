# Wi-Fi library sync

**Wireless → Library Sync** copies music from a compatible server to the microSD card's `Music` folder. It stores each track once and writes portable playlists under `Music/_sonix_playlists`, so the R1 can play them with Wi-Fi off.

## Set up a source

The server needs to implement the `librarySync` extension described below. Aurral builds with Library Sync support provide dedicated personal API keys under **Settings → Profile → Security & access**. Use the server's HTTPS origin. The certificate must match the configured name or IP address.

Open **Wireless → Library Sync → Connect to server**. Enter the HTTPS origin and personal API key, then tap **Save**. Sonix stores both in a root-only file on internal storage. Under **Edit connection**, leaving the key blank keeps the current key when saving the same address. **Disconnect** clears the profile and leaves your music and playlists on the card.

If the server uses a private CA, install its public CA certificate in the R1's trusted CA bundle. Sonix also reads an administrator-provisioned bundle from the `[network]` setting `ca_bundle`. Existing source profiles with a private certificate retain it when you edit the key for the same address.

## Use and verify

Connect to a Wi-Fi network that reaches the server, then tap **Sync now**. **Full library** is selected by default. Choose **Playlists** if you only want tracks used by your accessible playlists and flows. The first catalog may take time to prepare. Tap **Stop sync** to pause. The player can resume a partial download later and verifies each file before saving it. Music already on the card is reused when its path and contents match. Files removed from a source playlist stay on the card.

## Sync protocol

Library Sync is advertised as `librarySync` version 1 via [OpenSubsonic extension discovery](https://opensubsonic.github.io/docs/endpoints/getopensubsonicextensions/). It adds two endpoints beyond the standard API.

The player sends the personal key as a bearer credential on HTTPS requests to the configured origin. `GET /rest/getLibrarySync.view` returns the catalog, with `scope=playlists` for playlist-only sync. Each newline-terminated UTF-8 TSV row has a type (`A` for audio or `P` for a playlist), a card-relative path, a lowercase SHA-256 digest, and a decimal byte length. Rows are sorted by type then path in UTF-8 byte order. The quoted SHA-256 of the complete catalog is its ETag. The R1 accepts catalogs up to 16 MiB, respects `304` when its applied receipt matches, and retries a `202` while the server prepares the catalog.

`GET /rest/getLibrarySyncFile.view?sha256=<digest>` serves an original audio file or rendered M3U with the quoted file hash as its ETag. The R1 resumes with a single byte range and `If-Range`. It verifies the certificate and hostname, validates the response length and digest, and expects a direct response from the configured origin.
