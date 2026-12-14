# Wi-Fi library sync

**Wireless → Library Sync** copies music from Aurral to the microSD card's `Music` folder. It stores each track once and writes portable playlists under `Music/_sonix_playlists`, so the R1 can play them with Wi-Fi off.

## Set up a source

Use an Aurral build that supports the library sync endpoints. Create a dedicated personal API key in Aurral under **Settings → Profile → Security & access**. Use the same HTTPS origin you use for Aurral in your browser. The certificate must match the configured name or IP address.

Open **Wireless → Library Sync → Edit connection**. Enter the Aurral HTTPS origin and personal API key. Sonix stores them in a root-only file on internal storage. Leaving the key blank keeps the current key when saving the same address. **Forget source** clears the profile and leaves your music and playlists on the card.

You can use **Import setup file** instead of typing on the R1. Put `sonix-aurral-source.txt` at the root of the microSD card. The first line is the HTTPS origin with no trailing slash, and the second is the personal API key. For a private CA or self-signed certificate, append the public PEM trust certificate below the key. Sonix removes the setup file after storing it internally. Remove any remaining copies from the card and the computer used to prepare it.

## Use and verify

Connect to a Wi-Fi network that reaches Aurral, turn on **Use Library Sync**, and tap **Sync now**. The default **Full library** syncs the whole library. Choose **Playlists** to limit downloads to tracks used by your accessible playlists and flows. Aurral may need time to prepare the first catalog. Tap **Stop sync** to pause. The player can resume a partial download later and verifies each file before saving it. Music already on the card is reused when its path and contents match. Files removed from a source playlist stay on the card.

## Sync protocol

The player sends the personal key as a bearer credential on HTTPS requests to the configured origin. `GET /rest/getLibrarySync.view` returns the catalog, with `scope=playlists` for playlist-only sync. Each newline-terminated UTF-8 TSV row has a type (`A` for audio or `P` for a playlist), a card-relative path, a lowercase SHA-256 digest, and a decimal byte length. Rows are sorted by type then path in UTF-8 byte order. The quoted SHA-256 of the complete catalog is its ETag. The R1 accepts catalogs up to 16 MiB, respects `304` when its applied receipt matches, and retries a `202` while Aurral prepares the catalog.

`GET /rest/getLibrarySyncFile.view?sha256=<digest>` serves an original audio file or rendered M3U with the quoted file hash as its ETag. The R1 resumes with a single byte range and `If-Range`. It verifies the certificate and hostname, validates the response length and digest, and expects a direct response from the configured origin.
