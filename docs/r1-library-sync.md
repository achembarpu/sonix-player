# Wi-Fi library sync

**Wireless → Library Sync** copies audio and playlists to the microSD card's `Music` folder. Portable playlists live in `Music/_sonix_playlists` and refer to the audio by relative path. The R1 plays them offline. The publisher leaves files that disappeared from the source on the card.

## Set up a source

Run the `sonix-playlists serve-library` publisher on a computer that can read the music. Set `--music-root`, `--playlists-root`, `--catalog-dir`, `--token-file`, `--cert`, `--key`, and `--listen`. Keep the catalog directory on private SSD storage across runs. For Aurral's current source playlists, point `--playlists-root` at their source directory and pass Aurral's absolute music path with `--aurral-root`. The publisher builds playable M3Us from those files without modifying them. A regular directory and portable M3Us also work.

Use a private LAN listener and a dedicated random bearer token. A 32-byte random value encoded as hex works. The TLS certificate must match the configured name or IPv4 address. The optional `--allow-from` CIDR limits which clients can reach the publisher over that listener.

Put `sonix-library-source.txt` at the root of the microSD card. The first line is the HTTPS origin with its port and without a trailing slash. The second line is the bearer token. If the server uses a private CA or a self-signed certificate, append the PEM trust certificate below the token. Never copy a private key to the card. This certificate applies only to library sync.

Open **Wireless → Library Sync → Edit connection**. Enter the HTTPS address and token for a server with a publicly trusted certificate, or use **Import setup file** for the microSD profile. Sonix stores the profile privately in internal storage and removes the setup file from the card when it can write to it. Remove any remaining copies of the setup file after importing.

Enter a new token to rotate it. Leaving the token field blank keeps the current token when saving the same address. Use **Import setup file** to update a private trust certificate. **Forget source** removes the internal profile. The audio and playlists stay on the card.

## Use and verify

Connect to the publisher's Wi-Fi network, turn on **Use Library Sync**, and tap **Sync now**. The page shows progress and the result. Tap **Stop sync** to pause a run. Turning off **Use Library Sync** also stops the run and retains the connection details. An interrupted file resumes from the saved byte after reconnecting when possible. The player verifies each file before publishing it, then applies the corresponding playlists. After the first publication the server only rehashes files with changed fingerprints. It checks the source on an authenticated catalog request.

`serve-library --check-paths` checks names and playlist references without reading audio. `--catalog-only` writes a verified catalog without opening a listener. The publisher maps playlist entries to the actual catalog spelling, reports unavailable tracks, and leaves an old playlist on the card if every entry in its replacement is unavailable. Filenames that collide on the card stop publication.

## Publisher protocol

The player sends `Authorization: Bearer …` on HTTPS requests to the configured origin. `GET /manifest` serves a newline-delimited UTF-8 TSV of type (`A` for media or `P` for a playlist), relative path, lowercase SHA-256, and decimal byte length. Sort rows by type and path. The quoted SHA-256 of the entire manifest is its ETag. Return `304` for a matching conditional request. The manifest is limited to 4 MiB.

`GET /file/<sha256>` serves the corresponding bytes with the quoted file hash as its ETag. Honor a single byte range with `If-Range` and include accurate `Content-Length` and `Content-Range` headers. The player verifies the certificate and name, expects a direct response from this origin, and checks the length and digest. A server adapter can translate another media API to this protocol while keeping that API's credentials on the publisher.
