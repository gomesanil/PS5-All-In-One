# PS5 All In One

A payload for jailbroken PS5 consoles, forked from [PS5 Download Manager](https://github.com/jpemendonca/PS5-Download-Manager) by `jpemendonca`. Paste a link on a web page served by the console, and the PS5 downloads the file straight to the folder you choose, using several connections at once to go faster. It also extracts archives, mounts SMB network shares, streams and installs PKGs, and includes a file manager on the same page.

Download: [latest release](https://github.com/gomesanil/PS5-All-In-One/releases/latest).

> Based on [jpemendonca/PS5-Download-Manager](https://github.com/jpemendonca/PS5-Download-Manager) (GPL-3.0). If the original project helps you, you can support its author on [Ko-fi](https://ko-fi.com/jpemendonca) or [LivePix](https://livepix.gg/jpemendonca).

## How to use it

1. Send `PS5-All-In-One.elf` to the PS5 with your payload loader and start it. A notification shows the address of the page.
2. Open the page from the tile in the Media tab, or go to `http://<PS5_IP>:8130` on a phone or PC on the same network. On the TV, the page shows a QR code and the address to open it on your phone, where you can paste the link instead of typing it with the controller. Both screens show the progress.
3. On the phone or PC, paste a link, pick a folder, press Download.
4. In the Files tab, or in the download history, extract the file if it is an archive, and move it where it belongs.
5. If it is a PKG, press Install.

![Step by step](docs/images/tutorial-en.png)

## What it does

Downloads:

- Up to 64 connections per file, 32 by default. If the server takes fewer, the download goes on with the ones it accepts.
- Pause, resume (also after a restart of the payload), retry, and a new link for a download whose link expired. Cancelling deletes what was downloaded.
- A queue: more links (or batches of links) can be added while one downloads, prioritized/reordered, and up to 3 downloads can run simultaneously.
- Optional auto-extract per download when finished, and bulk clearing of history entries.
- Saves to the console, straight to an external drive, or directly to configured SMB network shares (`smb://host/share`), with favourite folders and a speed limit.
- A history of finished and cancelled downloads, where each file can be extracted, moved or deleted.
- Asks the console to stay awake while it works.

Archives:

- Extracts zip, rar, 7z, tar, tar.gz and tar.xz on the console, also with a password or split in parts, and can queue multiple selected archives.
- Lists archive contents before extracting so you can inspect or extract only selected files.
- Extracts into a new subfolder or straight into the folder you pick. It checks first that everything fits and never replaces a file.
- A history of extractions, with the PKGs that came out of each archive.
- Solid archives in the old RAR4 format are not supported.

PKGs:

- Installs PKGs (one or several selected) from the Files tab, the histories, or the Install PKG tab, which scans the console/drives, a specific folder you pick, or SMB network shares (streamed directly over the local proxy without copying the PKG to console storage first). Before installing, it shows how much space the console will have left, and a package that does not fit is not installed. The PKG can be deleted there once installed, or optionally removed automatically after a confirmed install.
- A queue that puts the game first, then its update, then its DLC. It shows the progress, and the reason when the PS5 refuses one.
- Says "installed" only when the PS5 says so. The PKG file is never deleted unless you ask.

Files:

- Browse, filter, sort, create folders, rename, copy, move, download files to your phone/PC, and delete on `/data`, USB drives (`/mnt/usb0` to `/mnt/usb7`), `/mnt/ext0`, `/mnt/ext1`, and configured SMB network shares (`smb://host/share` with guest or username/password access).
- Deleting always asks first. The PS5 has no recycle bin.

The page (with manual light/dark theme toggle) and notifications are in English, Portuguese, Spanish, French, German, Russian and Japanese. They follow the console's language, and the page has a selector at the top.

## Which links work

- Direct HTTP and HTTPS links to a file.
- Page links of Pixeldrain, MediaFire, Google Drive, Dropbox, GitHub, GitLab and Hugging Face.
- Pages of other sites, with a captcha for example: the page opens by itself in the PS5's browser. Pass the check and press the site's download button on the TV. For 2 minutes the payload looks for the file's link and starts the download by itself. It does not work with every site. The other way is to do it on a phone or PC and paste the direct link.

To find that link, the payload reads the memory of the PS5's browser. It does so only after you give it a link that opens a page, only for those 2 minutes, changes nothing there and keeps nothing but the link. It asks the hosts of the likely links whether they are the file.

- Magnet links, if you have a [TorBox](https://torbox.app) account. Open the TorBox box under the link box and save your TorBox API key once, then paste magnet links like any other link. TorBox downloads the torrent on its servers, and the PS5 then downloads the files from TorBox, with the connections you picked. With several files, the page asks which ones you want. Any other link can go through TorBox too: tick "Use TorBox" under the link box. The key stays on the console and is sent only to TorBox.

Torrent files, torrents without TorBox, and Mega do not work.

## Good to know

- **HTTPS certificates are not checked.** The PS5 gives a payload no certificate store. Downloads over HTTPS are encrypted, but the payload cannot tell whether the server is the real one.
- **Anyone on your network can open the page.** It has no password. Use it on a network you trust.
- The log is behind the Log button at the bottom of the page, and on the console at `/data/ps5dm/ps5dm.txt`. Send it along when you report a problem. It holds the hosts and paths of your links, without their query strings.

## Building

Get the extraction libraries once with `bash tools/get-deps.sh`. Then, in WSL or Linux, with the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) in `/opt/ps5-payload-sdk`:

```bash
make test
```

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk && make
```

To work on the page without a PS5, run the mock server and open `http://localhost:8130`, or `http://127.0.0.1:8130` for what the TV shows. Its API is fake: downloads move by themselves and the files live in memory.

```bash
python tools/mock_server.py
```

## Licence

GPL-3.0. See `LICENSE`. Third-party parts are listed in `docs/THIRD_PARTY.md`.
