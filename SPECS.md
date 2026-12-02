# SPECS.md

## Product

PS5 Download Manager runs as a payload on a jailbroken PS5. It downloads files from a pasted link straight to the console's storage, faster than a plain download by using several connections at once, and has a small file manager to put the files where they belong.

In scope:
- Direct HTTP and HTTPS links, with several connections per file when the server allows it. This includes file hosts whose direct link is made in the browser and carries a token: the user solves the captcha on a PC or phone and pastes the direct link.
- Page links of Pixeldrain, MediaFire, Google Drive, Dropbox and GitHub (blob pages). See "Page links".
- A queue: pause, resume, cancel, retry, and replace the link of a paused or failed download (host tokens expire). Downloads survive a payload restart and rest mode.
- A file manager inside the allowed roots: browse, new folder, rename, copy, move, paste, delete.
- A cookie, Authorization, Referer and User-Agent for a link, typed or taken from a pasted "Copy as cURL" command.
- A speed limit for all downloads together, and favourite folders.
- Keeping the console awake while a download or a file job runs.
- Extraction of zip, rar (4 and 5), 7z, tar, tar.gz and tar.xz archives, with a password and in parts. It is always started by the user, never on its own.
- A page on port 8130, also reachable from a Media tab tile, usable from a phone, a PC or the PS5 browser.
- Page and notifications in English and Portuguese.

Out of scope:
- Torrents, Mega, and signing in to sites. A link that needs the browser's cookies is taken with them, pasted by the user.
- Installing PKGs, saves, payload loading, or anything else ProsperoMgr does beyond files.
- Uploading files from the PC to the console.

## Why it is faster

Many servers limit the speed of each connection. A download manager opens several connections to the same file, and each asks for its own part with `Range: bytes=start-end`. The engine works like this:

1. Probe: a `GET` with `Range: bytes=0-0`. A `206` with `Content-Range` gives the size and says ranges work. A `200` means no ranges, and the file comes over one connection.
   A web page (HTML, or a body that starts like one) is refused here, before anything on disk is touched: people paste the page's link instead of the file's. HTML sent as a file with another kind of name is taken.
2. Split the file into N segments, one per connection (default 32, set per download, max 64).
3. Each worker downloads its segment and writes it at its offset with `pwrite`.
4. When a worker finishes, it takes the second half of the largest segment still running, if that half is above a minimum size (1 MiB). Fast connections end up doing more of the file, and the end of the download is not stuck on one slow connection.
5. A failed connection retries its segment from where it stopped, with backoff. Too many failures in a row mark the download as failed.
6. Servers that limit connections per client (file hosts do) answer the extra ones with `403`, `429` or `503`, or cut them. Then the download goes on with the connections that work, their segments taken over by the split rule, and the page and log show how many the server accepted. The download only fails when no connection works.
7. Before starting, the free space of the target drive must hold the whole file. Files above 4 GB are normal (the test file is 25.69 GB).

HTTP/2 multiplexes requests over one TCP connection, which brings back the per-connection limit. Every worker uses its own HTTP/1.1 connection.

## Architecture

One process, with these threads:

| Thread | Code | Does |
|---|---|---|
| main | `main.c` | Start-up, stop flag, rest-mode detection |
| web | `web.c` | Page and API |
| download scheduler | `dl.c` | Runs the queue, starts and stops workers, saves state every second |
| download workers | `dl.c`, `http.c` | One per connection of a running download |
| file jobs | `fs.c` | One job at a time: copy, move across filesystems, recursive delete |

Shared state goes through small mutex-guarded structs. No thread holds a lock while doing network or disk I/O.

### HTTP client

`http.c` hides which library does the work behind a small interface: open a request with a URL and headers, read the status and headers, read the body, close. The PS5 build uses the system's `libSceHttp` with `libSceSsl` for HTTPS, so no TLS library is vendored. The host build uses plain sockets and only speaks HTTP, which is enough for tests against a local server.

What the step 0 spike found on the console (13.60, 1 Dec):

- The payload sees no CA store. `sceHttpsGetCaList` answers "not found", also after raising the process's rights and leaving its jail, and every HTTPS host fails as "unknown CA" (ssl error `0x8095f00a`, detail `0x20`).
- So the payload carries its own roots: the Mozilla root CA bundle, embedded at build time and loaded with `sceHttpsLoadCert` at start, as PEM, then as DER if PEM is refused or a certificate fails with PEM loaded. The log says how many roots were loaded and in which form. The page warns when none loaded.
- If loading the roots fails, or a host still fails verification, downloads skip verification. The page has no option for it (maintainer's choice, 1 Dec); the API keeps `insecure`, which defaults to true. Skipping is an SSL callback (`sceHttpsSetSslCallback`) that returns 0: the spike saw it get past verification with github.com.
- Never call `sceHttpsDisableOption`: on the console it never returns, with any flags, and takes the process with it.
- GitHub's responses failed with `0x80431073`, most likely "response header too large". Raise the limit with `sceHttpSetResponseHeaderMaxSize` (64 KB) on every template.
- First test build (13.60, 1 Dec): `sceHttpsLoadCert` takes the 121 PEM roots (returns 0) and refuses DER (`0x8095f005`), yet an OVH host whose chain ends at ISRG Root X1 still failed as "unknown CA". The loaded roots are not used for verification. The shadPS4 emulator's `sceHttpsLoadCert` does not use them either. Open: `sceSslLoadRootCACert` exists in libSceSsl, signature unknown. Until then HTTPS works with "skip verification", which the page remembers.
- Same test, a file host (OVH, 25.7 GB): 8 connections 6.1 MB/s, 16 connections 13.3 MB/s, the PC's browser about 33 MB/s. Speed grew with the number of connections, so each one was held near 0.9 MB/s: the PS5's 64 KB receive buffer. The payload now raises the receive buffer of its connected sockets to 512 KB (the most the PS5 grants, per ps5-patchdl on 13.60) and writes to disk in 1 MiB blocks; up to 32 connections. HTTP pool used 150 KB and SSL pool 1.2 MB at 16 connections.
- Not measured, because the spike never got past the first URL: whether `Range` survives redirects, how many connections the library holds, the pool sizes, and the speed. Step 3 measures them with the real engine and logs pool usage; there is no second spike.

### Page links

`resolve.c` turns a site's page link into its file's link, at every start of the download, as some expire:

| Link | File |
|---|---|
| `pixeldrain.com/u/<id>` | `pixeldrain.com/api/file/<id>?download` |
| `drive.google.com/file/d/<id>`, `open?id=`, `uc?id=` | `drive.usercontent.google.com/download?id=<id>&export=download&confirm=t` |
| `dropbox.com/s/`, `/scl/`, `/sh/` | the same link with `dl=1` |
| `github.com/<o>/<r>/blob/...` | the same link with `/raw/` |
| `mediafire.com/file/...` | the link of the download button, read from the page; only a `*.mediafire.com` link is taken |

Only the site the user pasted is asked. Google sends its files from another of its own hosts. When nothing is found, the download goes on with the pasted link, and the page check explains what is wrong. Buzzheavier is left out: it refuses the payload (2 Dec).

### Headers of a link

- The cookie and Authorization go only to the pasted link's own host and port, never from HTTPS to plain HTTP. A redirect to another host gets the User-Agent and, as in a browser, only the site of the Referer.
- They are in `queue.json`, as resuming needs them. They are never in the log or in `/api/state`, and are erased when the file is complete. A new link on another host drops them.
- The page reads cURL commands itself (cmd and bash forms). A form (POST) is refused.

### Speed limit and staying awake

- All connections take turns on one clock, so the limit holds for their sum. It can change while a download runs.
- While there is work, every 25 s the payload calls `sceSystemServicePowerTick` and `sceShellCoreUtilResetAutoPowerDownTimer`. What they return is in the log once. Both exist and returned 0 on the console (13.60, 2 Dec); whether they hold rest mode off was not seen yet.

### Files on disk

- A download writes to `<name>.part` in the chosen folder, next to `<name>.part.json`, its state: URL, size, ETag or Last-Modified, and the done ranges. On success the part file is renamed to `<name>` and the state is removed.
- Cancelling a download undoes it: the workers stop, `<name>.part` and `<name>.part.json` are deleted, and the download leaves the queue. Nothing of it is left on disk. Pause is the way to stop and keep what was downloaded.
- On resume, the server must answer with the same size and validator. If it changed, the download restarts from zero and the log says why.
- A name that exists gets ` (1)`, ` (2)` before the extension.
- The file name comes from `Content-Disposition`, then the last path segment of the final URL, then `download`. Characters exFAT refuses are replaced.

### File manager

- Allowed roots: `/data`, `/mnt/usb0` to `/mnt/usb7`, `/mnt/ext0`, `/mnt/ext1`. Only roots that are mounted show up, with free space.
- Every path from the page goes through `realpath` and must stay inside a root. `..`, symlinks out of a root and the roots themselves as a target of delete or move are refused.
- Rename and move on the same filesystem use `rename`. Move across filesystems is copy then delete, as a job with progress and cancel. A cancelled copy removes what it wrote.
- Move and copy: the page asks for the target folder and sends one job to the payload.
- Delete is recursive and runs as a job. The page asks for confirmation every time, naming what will be deleted.
- A folder with a download in progress cannot be moved or deleted.

### Extraction

- `arc_*.c` reads an archive's headers over all its parts and presents one plain file: parts joined, headers and data decrypted, 7z steps and zip split places rewritten. libarchive then reads it like any whole archive without a password. Nothing is joined or decrypted on disk.
- Before it starts: every part present and not being downloaded, the unpacked size plus 256 MB free, no file over 4 GB on FAT32. The free space is checked again every 256 MB.
- It writes into `<name>.extracting` and renames it to `<name>` at the end. Without the subfolder, what is in it is moved into the target instead, all or nothing: if one of its names is taken there, nothing is extracted. A failure or a cancel deletes only `<name>.extracting`. The archive is deleted only when asked, after everything was extracted and its checksums matched.
- A packed tar tells its size only while it is read: progress follows the packed file, and the space is checked as it goes. gzip and xz are unpacked by us and not by libarchive, whose readers do not check the checksum at the end.
- Names that leave the folder are refused, and links inside archives are left out. Passwords are never logged or saved.
- Not supported: solid RAR4, RAR before 2.9 encryption, RAR5 dictionaries above 1 GB, file references (`-oi`), bzip2 and Deflate64 entries.

## Data on the console

| Path on the PS5 | What |
|---|---|
| `/data/ps5dm/ps5dm.txt` | Log, appended across runs. A `.txt` so it opens anywhere (asked by the maintainer). |
| `/data/ps5dm/ps5dm.pid`, `/data/ps5dm/stop` | Single-instance control |
| `/data/ps5dm/queue.json` | The queue: every download and where its state file is |
| `/data/ps5dm/history.json` | Finished and cancelled downloads |
| `/data/ps5dm/settings.json` | Speed limit and favourite folders |
| `/user/app/PSDM00001/sce_sys/` | Media tab tile: `param.json` (`deeplinkUri` `http://127.0.0.1:8130/`) and `icon0.png` |

## Contracts

HTTP on port 8130 (`web.c`). Bodies are JSON. `/api/` answers only the page itself: a request with another site's `Origin`, or with a `Host` that is not an IP address or `localhost`, gets `403`.

| Route | Does |
|---|---|
| `GET /` | The page |
| `GET /ping` | `ps5dm-ok`, with `Access-Control-Allow-Origin: *` |
| `GET /api/state` | Version, console language, uptime, downloads (id, name, folder, size, done, speed, connections, state, error), settings, running file job |
| `POST /api/downloads` | `{url, dir, name?, connections?, insecure?, cookie?, auth?, referer?, agent?}` (`insecure` defaults to true). Returns the new id. `400` when the URL is not http/https or the folder is outside the roots. |
| `POST /api/downloads/<id>/pause`, `/resume`, `/retry` | Change a download's state |
| `POST /api/downloads/<id>/url` | `{url, cookie?, auth?, referer?, agent?}`: a new link for a paused or failed download. It resumes only if the size (and ETag or Last-Modified, when sent) match the part file. |
| `DELETE /api/downloads/<id>` | Cancel: stops it if running, deletes its part file and state, and removes it from the list. A finished download only leaves the list; its file stays. |
| `GET /api/history` | The last 100 finished and cancelled downloads: name, path, size, time, state (`done`, `missing`, `deleted`, `cancelled`). Moves, renames and deletes made in the file manager are followed. |
| `DELETE /api/history/<id>` | Drop a record; the file stays |
| `GET /api/fs/roots` | Mounted roots with free and total space |
| `GET /api/fs/list?path=` | Entries: name, type, size, modified time |
| `POST /api/fs/mkdir` | `{path}` |
| `POST /api/fs/rename` | `{path, name}` |
| `POST /api/fs/paste` | `{op: "copy"|"move", from: [paths], to}`. Starts a job. |
| `POST /api/fs/delete` | `{paths}`. Starts a job. |
| `POST /api/fs/extract` | `{path, to, password?, subfolder?, delete?}` (`subfolder` defaults to true). Starts a job; `path` may be any part. The job's `code` says why it failed: `need_password`, `wrong_password`, `missing` (a part), `space`, `damaged`, `unsupported`, `unsafe`, `busy`, `write`, `exists` (without `subfolder`: a name is taken, and `error` is that name). |
| `POST /api/fs/job/cancel` | Cancel the running job |
| `POST /api/settings` | `{limit}` in bytes a second, 0 for none. `/api/state` has it in `settings`. |
| `POST /api/favorites` | `{path, on}`. `/api/state` lists them in `settings`. |
| `GET /api/log[?since=N]` | Up to 32 KB of the log. `X-Log-Offset` says where the next read starts. |
| `POST /api/exit` | Stop the payload. Running downloads are saved and resume on the next start. |

Notifications: started (with the address), download started (also on resume), download finished, download failed, extraction finished, extraction failed (not when it only needs the password).

The page shows a QR code of `http://<PS5_IP>:8130` (`address` in `/api/state`) on screens wider than a phone, so the user can open it on the phone and paste links there. Every open page asks `/api/state` each second, visible or not, so the PS5 and the phone show the same progress.

## Tests

The policy is to test the main path only.

- Host tests (`make test`) cover what runs without a PS5: the segment planner and the split rule, `Content-Range` and `Content-Disposition` parsing, file name cleaning, the state file round trip, and the path checks of the file manager.
- `tests/test_dl_local.c` runs the real engine over the host HTTP client against a local server written in the test. The server can refuse ranges, cut connections, answer slowly per connection, and change the file between runs. It checks that the file comes out byte for byte, that resume keeps what was done, and that a changed file restarts.
- File manager operations are tested on a temporary folder on the host.
- `tests/test_resolve.c` covers the page links, `tests/test_settings.c` the settings, and `tests/test_curl.js` the cURL reader (run where node is installed).
- Speed, HTTPS, and behaviour on exFAT and in rest mode are validated by the maintainer on a PS5. Commit messages and release notes say which parts were validated where.

Reference for speed on the PS5, measured from `/api/state` on the same file and network:

| File and host | Link | Connections | MB/s | Measured |
|---|---|---|---|---|
| 25.7 GB file, a file host (OVH S3) | maintainer's, PS5 13.60 | 8 / 16 | 6.1 / 13.3 | b3, 64 KB receive buffer, 1 Dec |
| same | same | 8 / 32 | 27.9 / 61.7 | b4, 512 KB receive buffer, 1 MiB writes, 1 Dec |
| same, the PC's browser (Brave) | same | browser | about 33 | 1 Dec |

Add a row for each measurement. Compare 1 connection against the default.

## Releases

GitHub releases on `jpemendonca/PS5-Download-Manager`. Asset: `PS5-Download-Manager.elf`. A release is published only on the maintainer's explicit request. The steps are in `AGENTS.md`.

## Build order

Every test ELF costs the maintainer a trip to the console, so a build covers the whole main path, not one piece of it. Remove this section once step 3 is released.

0. Spike. A throwaway ELF that, from a URL list in `/data/ps5dm/spike.txt`, tests `libSceHttp` on the console: HTTPS to GitHub, Cloudflare and a Let's Encrypt site, a `Range` request returning `206`, redirects, and the speed of 1, 4, 8 and 16 parallel connections to the same file, writing to `/data` and to a USB drive. Results go to the log. This settles the open points of "HTTP client" before the engine is written. It is not merged into `main`. Done on 1 Dec, results in "HTTP client"; the code stays on the local `feat/spike` branch.
1. First test build: the whole main path in one ELF.
   - Shell: start-up, single instance, log, start notification with the address, page on 8130, Media tab tile, `/api/log`, `/api/exit`.
   - HTTP client as "HTTP client" says: embedded roots, "skip verification" per download, 64 KB header limit, redirects followed and the final URL kept for the workers.
   - Engine: probe, up to 64 connections (default 32), split rule, retries, connections the server refuses, resume from the state file, free space check, name from `Content-Disposition`. Pool usage and accepted connections in the log.
   - Queue: pause, resume, cancel (deletes the temporary files), retry, replace link.
   - Page: paste a link, pick a folder, choose connections; each download shows progress, current and average speed, time left, active connections and the error with its HTTP status. English and Portuguese, phone width, PS5 browser.
   - File manager: roots with free space, browse, new folder, rename, copy, cut, paste, delete with confirmation, jobs with progress and cancel.
   - Notifications: started, download finished, download failed.
   - Before handing it over: the gate, the engine against the local test server (no ranges, cut connections, refused extra connections, slow connections, a changed file), and the page in the browser pane with the mock server.
   - The maintainer's test: a direct file host link (25.69 GB) and a GitHub release asset, both to `/data`; speed with 1 connection against the default; then move the file and delete something in the file manager.
   - Built on 1 Dec as `PS5-Download-Manager-b3-test-main-path.elf` (branch `feat/main-path`). Checked on the PC: the gate, and the real host build serving the page with a 300 MB download over 8 connections, pause, new link, cancel, cut, paste and delete. Waiting for the PS5.
2. Fixes from that test, in as few builds as possible. Fill the speed table in "Tests".
3. Polish and release: settings, README with screenshots, first release.

## Decisions

- **2026-12-02: no checksums on the page** (maintainer). The button only got in the way.
- **2026-12-02: the file manager shows actions only for what is selected** (maintainer found the row of buttons confusing). Move and copy ask for the folder at once, instead of cut, copy and paste.

- **2026-12-02: libarchive, mbedTLS, zlib, liblzma and zstd for extraction** (maintainer). libarchive does not open rar and 7z with a password, so that part is ours, with no UnRAR code: its licence does not combine with the GPL.

- **2026-12-01: reuse the OmniPad and BlueBird shell, licence GPL-3.0.** Log, notifications, page server, tile and build come from those projects, which are GPL-3.0, so this project is too.
- **2026-12-01: ProsperoMgr is a reference only.** Its behaviour guides the file manager; none of its code is copied.
- **2026-12-01: HTTPS through the system libraries.** The PS5 already ships `libSceHttp` and `libSceSsl`, and the payload SDK has a sample that uses them, so no TLS library is vendored. Confirmed for TLS itself by the step 0 spike; the certificates are not (next decision).
- **2026-12-01: embed the Mozilla root CA bundle** (maintainer's choice over accepting any certificate). The payload sees no CA store, so it loads its own roots with `sceHttpsLoadCert`. The bundle is MPL-2.0 data, listed in `docs/THIRD_PARTY.md` when it lands, and refreshed with each release.
- **2026-12-01: 32 connections by default, and no certificate check** (maintainer). 32 connections reached 61.7 MB/s against 27.9 with 8; 64 added nothing. HTTPS does not work with verification on, so the page has no option for it and every download skips it.
- **2026-12-01: one HTTP/1.1 connection per worker,** never HTTP/2, so each segment gets its own TCP connection.
- **2026-12-01: cancel always deletes the temporary files** (asked by the maintainer). A cancelled download leaves nothing behind; there is no "cancel but keep the part file" option.
